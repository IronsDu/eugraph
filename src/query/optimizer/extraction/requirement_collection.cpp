#include "query/optimizer/extraction/requirement_collection.hpp"
#include "common/config/env_vars.hpp"
#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/optimizer/analysis/plan_refs.hpp"
#include "query/optimizer/extraction/plan_walk.hpp"
#include "query/planner/bound_expression/bound_binary_op.hpp"
#include "query/planner/bound_expression/bound_expression_walk.hpp"
#include <algorithm>
#include <cstdlib>
#include <spdlog/spdlog.h>

namespace eugraph {
namespace optimizer {

using binder::forEachSubExpr;

namespace {

/// True when `expr` is a bare graph-entity reference (vertex or edge). This is
/// the "identity" form: it can be forwarded through WITH or used as a GROUP BY
/// key without constructing a VertexValue/EdgeValue. Property access, lists,
/// maps and function arguments are handled by collectExprReqs instead.
bool isDirectEntityRef(const binder::BoundExpression& expr, binder::BoundTypeKind& kind) {
    if (const auto* vr = std::get_if<binder::BoundVariableRef>(&expr))
        kind = vr->type.kind;
    else if (const auto* cr = std::get_if<binder::BoundColumnRef>(&expr))
        kind = cr->type.kind;
    else
        return false;
    return kind == binder::BoundTypeKind::VERTEX || kind == binder::BoundTypeKind::VERTEX_REF ||
           kind == binder::BoundTypeKind::EDGE || kind == binder::BoundTypeKind::EDGE_KEY;
}

/// Resolve a direct entity reference to its canonical slot.
binder::SlotId canonicalSlotOfRef(const binder::BoundExpression& expr, const SlotResolver& resolver) {
    if (const auto* cr = std::get_if<binder::BoundColumnRef>(&expr)) {
        // The bind-time slot is the variable's identity. Resolve through the
        // alias map only; a name lookup is needed solely for legacy refs that
        // carry no slot. Resolving by (scope, name) first is wrong for a
        // Project whose alias shadows its input (`WITH m.id AS m`): the
        // global/scoped map already points at the output binding, and the
        // inner ref would be keyed to the alias instead of the source.
        if (cr->slot_id != binder::INVALID_SLOT_ID)
            return resolver.canonicalOf(cr->slot_id);
        if (!cr->name.empty() && cr->scope_id != binder::INVALID_SCOPE_ID)
            return resolver.canonicalForRef(*cr);
        return binder::INVALID_SLOT_ID;
    }
    if (const auto* vr = std::get_if<binder::BoundVariableRef>(&expr))
        return resolver.canonicalForName(vr->name);
    return binder::INVALID_SLOT_ID;
}

/// Canonical slot of the binding an arbitrary object expression reads through
/// (ColumnRef / VariableRef, unwrapping LabelCast and startNode()/endNode()).
/// A BoundColumnRef carries the identity (`slot_id` + scope), so the global
/// name map is only a fallback. This is the demand keying counterpart of
/// SlotResolver::canonicalForRef: using a name here is what merged two
/// different bindings that happen to share a variable name.
binder::SlotId canonicalSlotOfObject(const binder::BoundExpression& obj, const SlotResolver& resolver) {
    if (const auto* cr = std::get_if<binder::BoundColumnRef>(&obj)) {
        if (cr->slot_id != binder::INVALID_SLOT_ID)
            return resolver.canonicalOf(cr->slot_id);
        if (!cr->name.empty() && cr->scope_id != binder::INVALID_SCOPE_ID)
            return resolver.canonicalForRef(*cr);
        return binder::INVALID_SLOT_ID;
    }
    if (const auto* vr = std::get_if<binder::BoundVariableRef>(&obj))
        return resolver.canonicalForName(vr->name);
    if (const auto* lc = std::get_if<std::unique_ptr<binder::BoundLabelCast>>(&obj); lc != nullptr && *lc)
        return canonicalSlotOfObject((*lc)->object, resolver);
    if (const auto* fc = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&obj);
        fc != nullptr && *fc && (*fc)->func_def &&
        ((*fc)->func_def->name == "startNode" || (*fc)->func_def->name == "endNode") && !(*fc)->args.empty())
        return canonicalSlotOfObject((*fc)->args[0], resolver);
    const std::string name = varNameFromObject(obj);
    return name.empty() ? binder::INVALID_SLOT_ID : resolver.canonicalForName(name);
}

/// Collect the entity slots that are part of the statement's output. The plan
/// may end with a Project, an Aggregate (RETURN a, count(*)), or a UNION of
/// either; row-shaping operators forward the same columns. These slots must be
/// constructed regardless of the identity-only rules used for intermediate
/// WITH / GROUP BY forwards.
void collectTerminalEntitySlots(const binder::BoundLogicalOperator& op, const SlotResolver& resolver,
                                std::unordered_map<binder::SlotId, binder::BoundTypeKind>& out) {
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                if (!v)
                    return;
                for (const auto& item : v->items) {
                    binder::BoundTypeKind kind = binder::BoundTypeKind::ANY;
                    if (!isDirectEntityRef(item.expr, kind))
                        continue;
                    const binder::SlotId canon = canonicalSlotOfRef(item.expr, resolver);
                    if (canon != binder::INVALID_SLOT_ID)
                        out[canon] = kind;
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>>) {
                if (!v)
                    return;
                for (const auto& key : v->group_keys) {
                    binder::BoundTypeKind kind = binder::BoundTypeKind::ANY;
                    if (!isDirectEntityRef(key, kind))
                        continue;
                    const binder::SlotId canon = canonicalSlotOfRef(key, resolver);
                    if (canon != binder::INVALID_SLOT_ID)
                        out[canon] = kind;
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLimitOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSkipOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundDistinctOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>>) {
                if (v)
                    collectTerminalEntitySlots(v->child, resolver, out);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnionOp>>) {
                if (v) {
                    collectTerminalEntitySlots(v->left, resolver, out);
                    collectTerminalEntitySlots(v->right, resolver, out);
                }
            }
        },
        op);
}

/// Walk a BoundExpression and collect requirements into `reqs` keyed by
/// canonical slot. Variable references are resolved + canonicalized via
/// `resolver`.
void collectExprReqs(const binder::BoundExpression& expr, PlanRequirements& reqs, const SlotResolver& resolver,
                     const std::string& loop_var_skip = "",
                     const std::unordered_map<LabelId, LabelDef>* label_defs = nullptr) {
    // Per-variant leaf work + scope-context updates. We carry
    // `current_skip` by reference so the list-comprehension family — which
    // introduces a fresh per-iteration variable — can update it before
    // forEachSubExpr recurses into the children below.
    std::string current_skip = loop_var_skip;
    // Sub-expression whose demand is recorded by the enclosing arm (the object
    // of labels()/n:Label needs the label set only, not the whole vertex).
    const binder::BoundExpression* deferred_child = nullptr;
    // Equality / inequality of two graph entities is identity equality, not an
    // object-consuming operation. The expression's runtime equality already
    // folds VertexRef/VertexValue (and EdgeKey/EdgeValue) to their ids; walking
    // the bare operands through the generic leaf rule would instead demand a
    // whole VertexValue for every row (SF30 c11's `NOT (person = friend)`).
    bool identity_comparison_handled = false;
    // A weak access to a key that exists in the weak-space registry may see an
    // __anon__ value on the row; the flat/coalesced column paths cannot count
    // homes, so force whole-vertex evaluation (home resolution) for those keys.
    LabelId anonLabelId = INVALID_LABEL_ID;
    if (label_defs) {
        for (const auto& [lid, ldef] : *label_defs) {
            if (ldef.name == kAnonLabelName) {
                anonLabelId = lid;
                break;
            }
        }
    }
    auto anonHasProp = [&](const std::string& name) -> bool {
        if (!label_defs)
            return false;
        for (const auto& [lid, ldef] : *label_defs) {
            if (ldef.name != kAnonLabelName)
                continue;
            for (const auto& pd : ldef.properties) {
                if (pd.name == name)
                    return true;
            }
            return false;
        }
        return false;
    };
    auto declaredAnywhere = [&](const std::string& name) -> bool {
        if (!label_defs)
            return false;
        for (const auto& [lid, ldef] : *label_defs) {
            if (ldef.name == kAnonLabelName)
                continue;
            for (const auto& pd : ldef.properties) {
                if (pd.name == name)
                    return true;
            }
        }
        return false;
    };
    // Whole-vertex home resolution is only required when BOTH a declaring label
    // and the weak space can hold the key (the only way to get 2+ homes). An
    // anon-only key has at most one home, so the regular flat/coalesced column
    // path stays valid (and preserves post-WITH scope carry).
    auto needsHomeCheck = [&](const std::string& name) -> bool { return anonHasProp(name) && declaredAnywhere(name); };
    std::visit(
        [&](const auto& ptr) {
            using T = std::decay_t<decltype(ptr)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryOp>>) {
                if (ptr && (ptr->op == cypher::BinaryOperator::EQ || ptr->op == cypher::BinaryOperator::NEQ)) {
                    auto collect_operand = [&](const binder::BoundExpression& operand) {
                        binder::BoundTypeKind kind = binder::BoundTypeKind::ANY;
                        if (isDirectEntityRef(operand, kind))
                            return;
                        collectExprReqs(operand, reqs, resolver, current_skip, label_defs);
                    };
                    collect_operand(ptr->left);
                    collect_operand(ptr->right);
                    identity_comparison_handled = true;
                }
                return;
            }
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                if (!ptr)
                    return;
                std::string var = varNameFromObject(ptr->object);
                if (var.empty() || var == current_skip)
                    return;
                binder::SlotId canon = canonicalSlotOfObject(ptr->object, resolver);
                // startNode(r).p / endNode(r).p read a property of the VERTEX at
                // one end of `r`, never a property of `r` itself. The flat
                // per-label property paths source from the object column, so
                // flattening this access would load the edge's own `p`. The
                // runtime evaluator computes the function + property access on
                // the constructed edge; require that object instead.
                if (const auto* endpoint_call = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&ptr->object);
                    endpoint_call != nullptr && *endpoint_call && (*endpoint_call)->func_def &&
                    ((*endpoint_call)->func_def->name == "startNode" ||
                     (*endpoint_call)->func_def->name == "endNode")) {
                    if (canon != binder::INVALID_SLOT_ID)
                        reqs[canon].need_whole_edge = true;
                    return;
                }
                if (canon == binder::INVALID_SLOT_ID)
                    return;
                bool is_edge = false;
                if (auto* vref = std::get_if<binder::BoundVariableRef>(&ptr->object))
                    is_edge = (vref->type.kind == binder::BoundTypeKind::EDGE);
                else if (auto* cref = std::get_if<binder::BoundColumnRef>(&ptr->object))
                    is_edge = (cref->type.kind == binder::BoundTypeKind::EDGE);
                auto& vr = reqs[canon];
                if (is_edge) {
                    // Multi-candidate edge property access (e.g. r.x where r's
                    // label is ambiguous across >1 edge labels): cannot resolve
                    // to a single flat column at plan time, since each row's
                    // edge may carry the property under a different label.
                    // Force whole-edge construction so the runtime evaluator
                    // does candidate iteration on EdgeValue.
                    if (ptr->candidates.size() > 1) {
                        vr.need_whole_edge = true;
                    }
                    for (const auto& cand : ptr->candidates)
                        vr.edge_props.emplace_back(EdgeLabelId{cand.label_id}, cand.prop_id);
                } else if (ptr->candidates.size() > 1) {
                    if (!ptr->strong_mode && needsHomeCheck(ptr->property_name)) {
                        vr.need_whole_vertex = true;
                        return;
                    }
                    // Multi-candidate vertex property access (e.g. n.name on
                    // an unlabeled n with name present on Person and City).
                    // Lower to one coalesced flat column that picks the value
                    // whose label is actually present on the row.
                    int declared = 0;
                    for (const auto& cand : ptr->candidates) {
                        if (cand.label_id != INVALID_LABEL_ID && cand.label_id != anonLabelId)
                            declared++;
                    }
                    auto mark = [&](LabelId lid, uint16_t pid) {
                        if (lid == INVALID_LABEL_ID || lid == anonLabelId)
                            return;
                        auto key = std::make_pair(lid, pid);
                        auto it = vr.prop_strong.find(key);
                        if (it == vr.prop_strong.end()) {
                            vr.prop_strong[key] = false;
                            vr.prop_declared_count[key] = declared;
                        } else {
                            it->second = false;
                            vr.prop_declared_count[key] = std::max(vr.prop_declared_count[key], declared);
                        }
                    };
                    for (const auto& cand : ptr->candidates) {
                        vr.coalesce_vertex_props[ptr->property_name].emplace_back(cand.label_id, cand.prop_id);
                        mark(cand.label_id, cand.prop_id);
                    }
                } else {
                    if (!ptr->strong_mode && needsHomeCheck(ptr->property_name)) {
                        vr.need_whole_vertex = true;
                        return;
                    }
                    int declared = 0;
                    for (const auto& cand : ptr->candidates) {
                        if (cand.label_id != INVALID_LABEL_ID && cand.label_id != anonLabelId)
                            declared++;
                    }
                    for (const auto& cand : ptr->candidates) {
                        vr.vertex_props.emplace_back(cand.label_id, cand.prop_id);
                        if (cand.label_id == INVALID_LABEL_ID || cand.label_id == anonLabelId)
                            continue;
                        auto key = std::make_pair(cand.label_id, cand.prop_id);
                        auto it = vr.prop_strong.find(key);
                        if (it == vr.prop_strong.end()) {
                            vr.prop_strong[key] = ptr->strong_mode;
                            vr.prop_declared_count[key] = declared;
                        } else {
                            it->second = it->second && ptr->strong_mode;
                            vr.prop_declared_count[key] = std::max(vr.prop_declared_count[key], declared);
                        }
                    }
                }
                // NB: do NOT recurse into ptr->object — that would set
                // need_whole_vertex/edge on the variable ref, which is
                // wrong for PropertyRef (the prop collection above is the
                // precise requirement).
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>>) {
                if (!ptr)
                    return;
                std::string var = varNameFromObject(ptr->object);
                if (!var.empty() && var != current_skip) {
                    binder::SlotId canon = canonicalSlotOfObject(ptr->object, resolver);
                    if (canon != binder::INVALID_SLOT_ID) {
                        // Discriminate by the OBJECT's static type, not the
                        // result type. BoundDynamicPropertyRef is also created
                        // for MAP/ANY objects (e.g. `prop.key` where prop came
                        // from UNWIND of an untyped parameter list); forcing
                        // whole-vertex materialisation on a non-graph variable
                        // allocates a bogus object_slot_id and the rewrite then
                        // overwrites the variable's slot_id to that internal
                        // slot, breaking downstream column resolution.
                        // The runtime evaluator (evalDynamicPropertyRef) handles
                        // VertexValue / EdgeValue / MapValue directly, so PE
                        // construction is only required when the object is
                        // actually a graph entity reference.
                        binder::BoundTypeKind obj_kind = binder::BoundTypeKind::ANY;
                        if (auto* vref = std::get_if<binder::BoundVariableRef>(&ptr->object))
                            obj_kind = vref->type.kind;
                        else if (auto* cref = std::get_if<binder::BoundColumnRef>(&ptr->object))
                            obj_kind = cref->type.kind;
                        if (obj_kind == binder::BoundTypeKind::EDGE || obj_kind == binder::BoundTypeKind::EDGE_KEY) {
                            reqs[canon].need_whole_edge = true;
                        } else if (obj_kind == binder::BoundTypeKind::VERTEX ||
                                   obj_kind == binder::BoundTypeKind::VERTEX_REF) {
                            if (needsHomeCheck(ptr->property)) {
                                reqs[canon].need_whole_vertex = true;
                                collectExprReqs(ptr->object, reqs, resolver, current_skip, label_defs);
                                return;
                            }
                            bool resolved = false;
                            if (label_defs) {
                                for (const auto& [lid, ldef] : *label_defs) {
                                    for (const auto& pd : ldef.properties) {
                                        if (pd.name == ptr->property) {
                                            reqs[canon].coalesce_vertex_props[ptr->property].emplace_back(lid, pd.id);
                                            resolved = true;
                                        }
                                    }
                                }
                            }
                            if (!resolved)
                                reqs[canon].need_whole_vertex = true;
                        }
                    }
                }
                collectExprReqs(ptr->object, reqs, resolver, current_skip, label_defs);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                if (!ptr)
                    return;
                std::string fname = ptr->func_def ? ptr->func_def->name : "";
                auto reqVarIfPlan = [&](const std::string& var) -> std::string {
                    return (!var.empty() && var != current_skip) ? var : std::string{};
                };
                if ((fname == "id" || fname == "elementId" || fname == "element_id") && ptr->args.size() == 1) {
                    // Identity-only consumer: id()/elementId() read the entity
                    // id, which a VERTEX_REF / EDGE_KEY column already carries.
                    // Raising whole-object demand here materialised the label
                    // set and every property for each row: SF1
                    //   MATCH (n:Person) RETURN count(id(n))  46.5 ms -> 5.0 ms
                    // (9,892 rows x 2 extra storage reads). The scalar kernel
                    // already has a dedicated VERTEX_REF/EDGE_KEY batch path
                    // (idBatchFn), so no object is required.
                    binder::BoundTypeKind kind = binder::BoundTypeKind::ANY;
                    if (isDirectEntityRef(ptr->args[0], kind))
                        deferred_child = &ptr->args[0];
                } else if (fname == "labels" && ptr->args.size() == 1) {
                    std::string var = reqVarIfPlan(varNameFromObject(ptr->args[0]));
                    if (!var.empty()) {
                        binder::SlotId canon = canonicalSlotOfObject(ptr->args[0], resolver);
                        if (canon != binder::INVALID_SLOT_ID) {
                            reqs[canon].need_vertex_labels = true;
                            deferred_child = &ptr->args[0];
                        }
                    }
                } else if (fname == "type" && ptr->args.size() == 1) {
                    std::string var = reqVarIfPlan(varNameFromObject(ptr->args[0]));
                    if (!var.empty()) {
                        binder::SlotId canon = canonicalSlotOfObject(ptr->args[0], resolver);
                        if (canon != binder::INVALID_SLOT_ID) {
                            reqs[canon].need_edge_type = true;
                            reqs[canon].need_whole_edge = true;
                        }
                    }
                } else if ((fname == "properties" || fname == "keys") && ptr->args.size() == 1) {
                    std::string var = reqVarIfPlan(varNameFromObject(ptr->args[0]));
                    if (!var.empty()) {
                        binder::SlotId canon = canonicalSlotOfObject(ptr->args[0], resolver);
                        if (canon != binder::INVALID_SLOT_ID) {
                            auto kind = binder::BoundTypeKind::ANY;
                            if (auto* vref = std::get_if<binder::BoundVariableRef>(&ptr->args[0]))
                                kind = vref->type.kind;
                            else if (auto* cref = std::get_if<binder::BoundColumnRef>(&ptr->args[0]))
                                kind = cref->type.kind;
                            // keys()/properties() also accept plain maps — those
                            // need no materialisation (constructing a vertex out
                            // of a map column would evaluate to NULL).
                            if (kind == binder::BoundTypeKind::EDGE)
                                reqs[canon].need_whole_edge = true;
                            else if (kind != binder::BoundTypeKind::MAP)
                                reqs[canon].need_whole_vertex = true;
                        }
                    }
                } else if ((fname == "startNode" || fname == "endNode") && ptr->args.size() == 1) {
                    std::string var = reqVarIfPlan(varNameFromObject(ptr->args[0]));
                    if (!var.empty()) {
                        binder::SlotId canon = canonicalSlotOfObject(ptr->args[0], resolver);
                        if (canon != binder::INVALID_SLOT_ID)
                            reqs[canon].need_whole_edge = true;
                    }
                } else if ((fname == "toInteger" || fname == "toFloat" || fname == "toBoolean" ||
                            fname == "toString") &&
                           ptr->args.size() == 1) {
                    std::string var = reqVarIfPlan(varNameFromObject(ptr->args[0]));
                    if (!var.empty()) {
                        binder::SlotId canon = canonicalSlotOfObject(ptr->args[0], resolver);
                        if (canon != binder::INVALID_SLOT_ID) {
                            auto setReqForType = [&](binder::BoundTypeKind kind) {
                                if (kind == binder::BoundTypeKind::EDGE)
                                    reqs[canon].need_whole_edge = true;
                                else if (kind == binder::BoundTypeKind::VERTEX)
                                    reqs[canon].need_whole_vertex = true;
                            };
                            if (auto* vref = std::get_if<binder::BoundVariableRef>(&ptr->args[0]))
                                setReqForType(vref->type.kind);
                            else if (auto* cref = std::get_if<binder::BoundColumnRef>(&ptr->args[0]))
                                setReqForType(cref->type.kind);
                        }
                    }
                }
                // Argument recursion is handled by forEachSubExpr below.
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLabelCast>>) {
                if (!ptr)
                    return;
                std::string var = varNameFromObject(ptr->object);
                if (!var.empty()) {
                    binder::SlotId canon = canonicalSlotOfObject(ptr->object, resolver);
                    if (canon != binder::INVALID_SLOT_ID)
                        reqs[canon].need_whole_vertex = true;
                }
                // Object recursion is handled by forEachSubExpr below.
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundListComprehension>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundAllExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundAnyExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundNoneExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSingleExpr>>) {
                if (!ptr)
                    return;
                // List comprehension introduces a fresh per-iteration variable;
                // update current_skip so child collection does not flag the
                // loop variable as needing whole-object materialization.
                current_skip = ptr->variable;
                // Child recursion is handled by forEachSubExpr below.
            } else if constexpr (std::is_same_v<T, binder::BoundVariableRef>) {
                if (!ptr.name.empty() && ptr.name != current_skip) {
                    binder::SlotId canon = resolver.canonicalForName(ptr.name);
                    if (canon != binder::INVALID_SLOT_ID) {
                        if (ptr.type.kind == binder::BoundTypeKind::EDGE)
                            reqs[canon].need_whole_edge = true;
                        else if (ptr.type.kind == binder::BoundTypeKind::VERTEX)
                            reqs[canon].need_whole_vertex = true;
                    }
                }
            } else if constexpr (std::is_same_v<T, binder::BoundColumnRef>) {
                if (!ptr.name.empty() && ptr.name != current_skip) {
                    binder::SlotId canon = canonicalSlotOfRef(ptr, resolver);
                    if (canon != binder::INVALID_SLOT_ID) {
                        if (ptr.type.kind == binder::BoundTypeKind::EDGE)
                            reqs[canon].need_whole_edge = true;
                        else if (ptr.type.kind == binder::BoundTypeKind::VERTEX)
                            reqs[canon].need_whole_vertex = true;
                    }
                }
            }
        },
        expr);
    if (identity_comparison_handled)
        return;
    forEachSubExpr(expr, [&](const binder::BoundExpression& child) {
        if (deferred_child == &child)
            return;
        collectExprReqs(child, reqs, resolver, current_skip, label_defs);
    });
}

/// True when the subtree contains an optimizer-produced shared-prefix fork.
/// Used only by the PatternComprehensionApply right-side rule: the apply
/// normally drops right-side demand, but a fork's branch label filter is a
/// genuine consumer of the anchor's labels column.
bool containsPatternComprehensionFork(const binder::BoundLogicalOperator& root) {
    bool found = false;
    optimizer::forEachPlanNode(root, [&](const binder::BoundLogicalOperator& node) {
        if (!found && std::holds_alternative<std::unique_ptr<binder::BoundPatternComprehensionForkOp>>(node))
            found = true;
    });
    return found;
}

/// Walk the BoundLogicalOperator tree and accumulate requirements. Keyed by
/// canonical slot (variable refs canonicalized through resolver).
void collectOpReqs(const binder::BoundLogicalOperator& op, PlanRequirements& reqs, const SlotResolver& resolver,
                   const std::unordered_map<LabelId, LabelDef>* label_defs) {
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>>) {
                if (v)
                    collectExprReqs(v->predicate, reqs, resolver, "", label_defs);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                if (v) {
                    // Forwarding an entity through a Project (`WITH n`) only
                    // needs its identity. Terminal output slots are re-marked
                    // by collectTerminalEntitySlots after this walk. Property /
                    // list / map / function uses take the collectExprReqs path.
                    for (const auto& item : v->items) {
                        binder::BoundTypeKind kind = binder::BoundTypeKind::ANY;
                        if (isDirectEntityRef(item.expr, kind))
                            continue;
                        collectExprReqs(item.expr, reqs, resolver, "", label_defs);
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>>) {
                if (v) {
                    for (const auto& item : v->items) {
                        collectExprReqs(item.expr, reqs, resolver, "", label_defs);
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>>) {
                if (v) {
                    for (const auto& k : v->group_keys) {
                        // Grouping by a bare entity is identity grouping; the
                        // runtime hash/equality folds refs and objects to the
                        // entity id. The group key is not itself an object
                        // consumer.
                        binder::BoundTypeKind kind = binder::BoundTypeKind::ANY;
                        if (isDirectEntityRef(k, kind))
                            continue;
                        collectExprReqs(k, reqs, resolver, "", label_defs);
                    }
                    for (const auto& agg : v->aggregates) {
                        for (const auto& arg : agg.arguments) {
                            // count(n) only needs non-null rows. A bare
                            // VertexRef/EdgeKey/Path column is enough; do not
                            // force whole-object materialization (labels + all
                            // properties) for every scanned entity.
                            bool bare_graph_ref = false;
                            if (agg.function_name == "count") {
                                if (auto* cref = std::get_if<binder::BoundColumnRef>(&arg)) {
                                    bare_graph_ref = cref->type.kind == binder::BoundTypeKind::VERTEX ||
                                                     cref->type.kind == binder::BoundTypeKind::EDGE ||
                                                     cref->type.kind == binder::BoundTypeKind::PATH;
                                } else if (auto* vref = std::get_if<binder::BoundVariableRef>(&arg)) {
                                    bare_graph_ref = vref->type.kind == binder::BoundTypeKind::VERTEX ||
                                                     vref->type.kind == binder::BoundTypeKind::EDGE ||
                                                     vref->type.kind == binder::BoundTypeKind::PATH;
                                }
                            }
                            if (!bare_graph_ref)
                                collectExprReqs(arg, reqs, resolver, "", label_defs);
                        }
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                if (v) {
                    // Inline edge-property filter expressions (e.g. `{score: a.name}`)
                    // are evaluated by the VLE operator over its input chunk.
                    // Their outer-variable properties must be explicit PE columns,
                    // not a runtime prefetch.
                    for (const auto& [_, exprs] : v->edge_prop_filter_exprs) {
                        for (const auto& entry : exprs) {
                            if (entry.second)
                                collectExprReqs(*entry.second, reqs, resolver, "", label_defs);
                        }
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>>) {
                if (v)
                    collectExprReqs(v->list_expr, reqs, resolver, "", label_defs);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>>) {
                // Only this operator's own expression: the child and the body are
                // walked separately (forEachChild), and the body's own property
                // reads are collected by the requirement collector.
                if (v)
                    collectExprReqs(v->list_expr, reqs, resolver, "", label_defs);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>) {
                // A comprehension walks its patterns for MATCHING only; the
                // properties of the vertices it touches are never read. Collect
                // requirements from the LEFT side (the correlation inputs, which
                // real consumers may still need as whole objects) but do NOT
                // descend into the RIGHT sub-plan: doing so marked its loop
                // variable as need_whole_vertex, and for LDBC's
                //   WITH collect(post) AS posts, p
                //   RETURN size([x IN posts WHERE (x)-[:HAS_TAG]->()])
                // that made the planner emit ConstructVertex, so each of 18321
                // posts built a full VertexValue whose property map was empty
                // (measured: 80% of samples in alloc/free, +3460 ms on the query).
                //
                // This is the same idea as current_skip above -- a comprehension's
                // variable must not demand whole-object materialisation -- applied
                // to the comprehension as a whole. current_skip could not express
                // it because the marking happens while walking the right
                // sub-plan's Unwind and Filter, not within a single expression.
                //
                // The right side still gets its own requirements from its own
                // traversal elsewhere; skipping it here only removes the
                // whole-object demand it would raise on the outer variables it
                // names, which no consumer reads.
                collectOpReqs(v->left, reqs, resolver, label_defs);
                // A shared-prefix fork inside the correlated sub-plan is the
                // one shape whose right side carries a real demand: each
                // branch filters on `labels(target)`, which must be
                // materialised by the anchor's Expand. Skipping the whole
                // right side would leave that call on a VertexRef at runtime.
                if (containsPatternComprehensionFork(v->right))
                    collectOpReqs(v->right, reqs, resolver, label_defs);
                return;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>>) {
                if (v) {
                    for (const auto& item : v->items) {
                        if (!item.target_variable.empty() || item.target_slot != binder::INVALID_SLOT_ID) {
                            binder::SlotId canon = item.target_slot != binder::INVALID_SLOT_ID
                                                       ? resolver.canonicalOf(item.target_slot)
                                                       : resolver.canonicalForName(item.target_variable);
                            if (canon != binder::INVALID_SLOT_ID) {
                                reqs[canon].need_whole_vertex = true;
                                reqs[canon].need_whole_edge = true;
                            }
                        }
                        if (item.value_expr)
                            collectExprReqs(*item.value_expr, reqs, resolver, "", label_defs);
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundRemoveOp>>) {
                if (v) {
                    for (const auto& item : v->items) {
                        if (!item.target_variable.empty() || item.target_slot != binder::INVALID_SLOT_ID) {
                            binder::SlotId canon = item.target_slot != binder::INVALID_SLOT_ID
                                                       ? resolver.canonicalOf(item.target_slot)
                                                       : resolver.canonicalForName(item.target_variable);
                            if (canon != binder::INVALID_SLOT_ID) {
                                reqs[canon].need_whole_vertex = true;
                                reqs[canon].need_whole_edge = true;
                            }
                        }
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>>) {
                if (v) {
                    for (const auto& t : v->targets) {
                        if (t.expr) {
                            collectExprReqs(*t.expr, reqs, resolver, "", label_defs);
                        } else if (!t.variable_name.empty() || t.variable_slot != binder::INVALID_SLOT_ID) {
                            binder::SlotId canon = t.variable_slot != binder::INVALID_SLOT_ID
                                                       ? resolver.canonicalOf(t.variable_slot)
                                                       : resolver.canonicalForName(t.variable_name);
                            if (canon != binder::INVALID_SLOT_ID) {
                                if (t.kind == binder::BoundDeleteOp::TargetKind::EDGE)
                                    reqs[canon].need_whole_edge = true;
                                else
                                    reqs[canon].need_whole_vertex = true;
                            }
                        }
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>>) {
                if (v) {
                    auto setWhole = [&](const std::string& var, binder::SlotId slot, bool is_edge) {
                        if (var.empty() && slot == binder::INVALID_SLOT_ID)
                            return;
                        binder::SlotId canon = slot != binder::INVALID_SLOT_ID ? resolver.canonicalOf(slot)
                                                                               : resolver.canonicalForName(var);
                        if (canon == binder::INVALID_SLOT_ID)
                            return;
                        if (is_edge)
                            reqs[canon].need_whole_edge = true;
                        else
                            reqs[canon].need_whole_vertex = true;
                    };
                    // Always mark MERGE variables as needing whole-object
                    // (pre-bound or not).  MERGE's physical op emits
                    // VertexValue/EdgeValue for every variable — pre-bound
                    // ones arrive from upstream, others are built by
                    // createNode/createEdge/buildVertexValue — and
                    // downstream RETURN/WHERE property refs must resolve
                    // through the covering (object-slot) path.
                    setWhole(v->start_var, v->start_slot, false);
                    if (v->has_relationship) {
                        setWhole(v->end_var, v->end_slot, false);
                        setWhole(v->edge_var, v->edge_slot, true);
                    }
                    for (const auto& [prop_name, expr] : v->start_pending_props)
                        collectExprReqs(expr, reqs, resolver, "", label_defs);
                    for (const auto& [prop_name, expr] : v->edge_pending_props)
                        collectExprReqs(expr, reqs, resolver, "", label_defs);
                    for (const auto& [prop_name, expr] : v->end_pending_props)
                        collectExprReqs(expr, reqs, resolver, "", label_defs);
                    for (const auto& [prop_id, expr] : v->start_prop_filters)
                        collectExprReqs(expr, reqs, resolver, "", label_defs);
                    for (const auto& [prop_id, expr] : v->edge_prop_filters)
                        collectExprReqs(expr, reqs, resolver, "", label_defs);
                    for (const auto& [prop_id, expr] : v->end_prop_filters)
                        collectExprReqs(expr, reqs, resolver, "", label_defs);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>>) {
                if (v) {
                    for (const auto& [prop_id, expr] : v->properties)
                        collectExprReqs(expr, reqs, resolver, "", label_defs);
                    for (const auto& [prop_name, expr] : v->pending_props)
                        collectExprReqs(expr, reqs, resolver, "", label_defs);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                if (v) {
                    for (const auto& [lid, props] : v->label_properties)
                        for (const auto& [prop_id, expr] : props)
                            collectExprReqs(expr, reqs, resolver, "", label_defs);
                    for (const auto& [prop_name, expr] : v->pending_props)
                        collectExprReqs(expr, reqs, resolver, "", label_defs);
                }
            }
            // Leaves (Scan/LabelScan/Singleton/CorrelatedSource) and pure-passthrough
            // ops (PathBuild/Skip/Limit/Distinct, BinaryJoin/LeftJoin/SemiJoin/Union)
            // have no per-op requirements; their children are visited below.
        },
        op);

    forEachExtractionChild(op, [&](const auto& child) { collectOpReqs(child, reqs, resolver, label_defs); });
}

void dedupeVarReqs(VariableRequirement& r) {
    auto dedupe = [](auto& vec) {
        std::sort(vec.begin(), vec.end());
        vec.erase(std::unique(vec.begin(), vec.end()), vec.end());
    };
    dedupe(r.vertex_props);
    dedupe(r.edge_props);
    for (auto& [prop, candidates] : r.coalesce_vertex_props)
        dedupe(candidates);
}

void collectSourceTypesOp(const binder::BoundLogicalOperator& op, SourceTypes& types, const SlotResolver& resolver) {
    auto setKind = [&](const std::string& var, binder::BoundTypeKind kind) {
        if (var.empty())
            return;
        binder::SlotId canon = resolver.canonicalForName(var);
        if (canon == binder::INVALID_SLOT_ID)
            return;
        types[canon] = kind;
    };
    /// Operators that introduce a binding carry its SlotId; prefer it over the
    /// name so a shadowed name cannot mark the wrong binding as a source.
    auto setKindSlot = [&](binder::SlotId slot, const std::string& var, binder::BoundTypeKind kind) {
        if (slot == binder::INVALID_SLOT_ID) {
            setKind(var, kind);
            return;
        }
        binder::SlotId canon = resolver.canonicalOf(slot);
        if (canon == binder::INVALID_SLOT_ID)
            return;
        types[canon] = kind;
    };
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, binder::BoundLabelScanOp> || std::is_same_v<T, binder::BoundScanOp>) {
                setKindSlot(v.slot_id, v.variable, binder::BoundTypeKind::VERTEX_REF);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                if (v) {
                    setKindSlot(v->edge_slot_id, v->edge_variable, binder::BoundTypeKind::EDGE_KEY);
                    setKindSlot(v->dst_slot_id, v->dst_variable, binder::BoundTypeKind::VERTEX_REF);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                if (v)
                    setKindSlot(v->dst_slot_id, v->dst_variable, binder::BoundTypeKind::VERTEX_REF);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                if (v)
                    setKindSlot(v->variable_slot, v->variable, binder::BoundTypeKind::VERTEX);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>>) {
                if (v)
                    setKindSlot(v->variable_slot, v->variable, binder::BoundTypeKind::EDGE);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>>) {
                if (v) {
                    // Only set source type for variables this MERGE actually
                    // CREATES. Pre-bound variables keep their source type from
                    // the upstream operator (e.g. Scan → VERTEX_REF). Marking a
                    // pre-bound VERTEX_REF as VERTEX would suppress the
                    // ConstructVertex op in buildExtractionInfo.
                    if (!v->start_pre_bound)
                        setKindSlot(v->start_slot, v->start_var, binder::BoundTypeKind::VERTEX);
                    if (v->has_relationship)
                        setKindSlot(v->edge_slot, v->edge_var, binder::BoundTypeKind::EDGE);
                    if (!v->end_pre_bound)
                        setKindSlot(v->end_slot, v->end_var, binder::BoundTypeKind::VERTEX);
                }
            }
            // Other ops don't introduce new variables; their children are visited below.
        },
        op);

    forEachExtractionChild(op, [&](const auto& child) { collectSourceTypesOp(child, types, resolver); });
}

/// Diagnostic: dump the aggregated Demand-Pull requirements. Enable with
/// EUGRAPH_DPL_DEBUG=1. Used to explain why a variable is materialised as a
/// whole VertexValue instead of only its referenced flat properties.
void dumpPlanRequirements(const PlanRequirements& reqs, const NameSlotMap& names) {
    std::unordered_map<binder::SlotId, std::string> slot_names;
    for (const auto& [name, slot] : names)
        slot_names.emplace(slot, name);
    for (const auto& [slot, r] : reqs) {
        if (r.empty())
            continue;
        auto it = slot_names.find(slot);
        const std::string& name = it != slot_names.end() ? it->second : std::string("<anon>");
        spdlog::info("[DPL] slot={} var={} whole_vertex={} whole_edge={} labels={} edge_type={} vprops={} eprops={} "
                     "coalesce={}",
                     slot, name, r.need_whole_vertex, r.need_whole_edge, r.need_vertex_labels, r.need_edge_type,
                     r.vertex_props.size(), r.edge_props.size(), r.coalesce_vertex_props.size());
    }
}
} // namespace

PlanRequirements collectPlanRequirements(const binder::BoundLogicalOperator& root, const SlotResolver& resolver,
                                         const std::unordered_map<LabelId, LabelDef>* label_defs) {
    PlanRequirements reqs;
    collectOpReqs(root, reqs, resolver, label_defs);
    std::unordered_map<binder::SlotId, binder::BoundTypeKind> terminal_entities;
    collectTerminalEntitySlots(root, resolver, terminal_entities);
    for (const auto& [slot, kind] : terminal_entities) {
        if (kind == binder::BoundTypeKind::EDGE || kind == binder::BoundTypeKind::EDGE_KEY)
            reqs[slot].need_whole_edge = true;
        else
            reqs[slot].need_whole_vertex = true;
    }
    for (auto& [slot, r] : reqs) {
        // Coalesced columns replace their flat per-label property columns.
        for (const auto& [prop, candidates] : r.coalesce_vertex_props) {
            r.vertex_props.erase(std::remove_if(r.vertex_props.begin(), r.vertex_props.end(),
                                                [&](const auto& cand) {
                                                    return std::find(candidates.begin(), candidates.end(), cand) !=
                                                           candidates.end();
                                                }),
                                 r.vertex_props.end());
        }
        dedupeVarReqs(r);
    }
    static const bool dpl_debug = std::getenv(config::kEnvDplDebug) != nullptr;
    if (dpl_debug)
        dumpPlanRequirements(reqs, resolver.names());
    return reqs;
}

std::vector<TopologyOnlyCollect> findTopologyOnlyCollectedEntities(const binder::BoundLogicalOperator& root,
                                                                   const SlotResolver& resolver) {
    optimizer::PlanRefIndex index = optimizer::collectPlanRefs(root);
    if (!index.complete)
        return {};

    const bool dbg = std::getenv(config::kEnvPlanDebug) != nullptr;
    std::vector<TopologyOnlyCollect> result;
    optimizer::forEachPlanNode(root, [&](const binder::BoundLogicalOperator& node) {
        const auto* pc_holder = std::get_if<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(&node);
        if (!pc_holder || !*pc_holder || !(*pc_holder)->size_only_output)
            return;

        const auto& apply = **pc_holder;

        // The list variable must be one of the apply's correlation inputs and
        // must be iterated by exactly one UNWIND inside the right sub-plan.
        const binder::BoundUnwindOp* unwind = nullptr;
        std::string list_name;
        optimizer::forEachPlanNode(apply.right, [&](const binder::BoundLogicalOperator& inner) {
            const auto* unwind_holder = std::get_if<std::unique_ptr<binder::BoundUnwindOp>>(&inner);
            if (!unwind_holder || !*unwind_holder || unwind)
                return;
            const std::string name = optimizer::bareRefName((*unwind_holder)->list_expr);
            if (name.empty())
                return;
            bool correlated = false;
            for (const auto& corr : apply.correlation)
                if (corr.left_var == name)
                    correlated = true;
            if (!correlated)
                return;
            unwind = unwind_holder->get();
            list_name = name;
        });
        if (!unwind || list_name.empty())
            return;

        // Find the aggregate in the left sub-plan that produces the list.
        const binder::BoundAggregateOp* producer = nullptr;
        size_t agg_index = 0;
        optimizer::forEachPlanNode(apply.left, [&](const binder::BoundLogicalOperator& inner) {
            const auto* agg_holder = std::get_if<std::unique_ptr<binder::BoundAggregateOp>>(&inner);
            if (!agg_holder || !*agg_holder || producer)
                return;
            const auto& agg = **agg_holder;
            for (size_t i = 0; i < agg.aggregates.size(); ++i) {
                if (agg.aggregates[i].alias == list_name) {
                    producer = agg_holder->get();
                    agg_index = i;
                    break;
                }
            }
        });
        if (!producer)
            return;
        const auto& collect = producer->aggregates[agg_index];
        if (collect.function_name != "collect" || collect.distinct || collect.arguments.size() != 1)
            return;
        const std::string collected_name = optimizer::bareRefName(collect.arguments[0]);
        if (collected_name.empty())
            return;
        const binder::BoundType* collected_type = nullptr;
        if (const auto* ref = optimizer::exprRef(collect.arguments[0]))
            collected_type = &ref->type;
        else if (const auto* ref = optimizer::exprVarRef(collect.arguments[0]))
            collected_type = &ref->type;
        if (!collected_type || (collected_type->kind != binder::BoundTypeKind::VERTEX &&
                                collected_type->kind != binder::BoundTypeKind::EDGE))
            return;

        const std::string& loop_var = unwind->variable;
        if (loop_var.empty())
            return;
        auto ref_count = [&](const std::string& name) {
            auto it = index.expr_refs.find(name);
            return it == index.expr_refs.end() ? 0 : it->second;
        };
        auto size_ref_count = [&](const std::string& name) {
            auto it = index.size_arg_refs.find(name);
            return it == index.size_arg_refs.end() ? 0 : it->second;
        };
        // Exactly: the aggregate argument; the UNWIND list expression plus any
        // number of direct `size(list)` calls; the comprehension's
        // collect(loop var). Anything else observes a value.
        if (ref_count(collected_name) != 1 || ref_count(list_name) - size_ref_count(list_name) != 1 ||
            ref_count(loop_var) != 1)
            return;
        if (index.path_elements.count(collected_name) > 0 || index.path_elements.count(loop_var) > 0)
            return;

        const binder::SlotId slot = resolver.canonicalForName(collected_name);
        if (dbg)
            spdlog::info("[TOPO] list elements stay topology-only: {} (slot {})", collected_name, slot);
        if (slot != binder::INVALID_SLOT_ID)
            result.push_back({slot, collected_name});
    });
    return result;
}

void suppressTopologyOnlyCollectedDemand(PlanRequirements& reqs, const binder::BoundLogicalOperator& root,
                                         const SlotResolver& resolver, bool read_only) {
    if (!read_only)
        return;
    // size([...]) list comprehensions: the list is only counted, so a collected
    // entity that is never observed as an object may stay at the topology stage.
    // The guard verifies that the collected variable / list / loop variable each
    // have exactly one expression consumer before suppressing.
    for (const auto& candidate : findTopologyOnlyCollectedEntities(root, resolver)) {
        auto it = reqs.find(candidate.slot);
        if (it == reqs.end())
            continue;
        auto& req = it->second;
        // Only drop whole-object demand; any property/label/edge consumer means
        // the guard's reference count was incomplete (or another slot shares the
        // name), so keep the object.
        if (!req.vertex_props.empty() || !req.coalesce_vertex_props.empty() || !req.edge_props.empty() ||
            req.need_vertex_labels || req.need_edge_type || req.need_whole_edge)
            continue;
        req.need_whole_vertex = false;
    }
}

SourceTypes collectSourceTypes(const binder::BoundLogicalOperator& root, const SlotResolver& resolver) {
    SourceTypes types;
    collectSourceTypesOp(root, types, resolver);
    return types;
}

} // namespace optimizer
} // namespace eugraph
