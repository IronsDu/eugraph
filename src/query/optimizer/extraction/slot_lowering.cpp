#include "query/optimizer/extraction/slot_lowering.hpp"
#include "query/optimizer/extraction/plan_walk.hpp"
#include "query/planner/binder/join_equality.hpp"
#include "query/planner/bound_expression/bound_expression_walk.hpp"
#include <string>
#include <utility>
#include <vector>

namespace eugraph {
namespace optimizer {

using binder::forEachSubExpr;

namespace {

/// Look up the slot_id for a (label_id, prop_id) pair in a PEPlan.
binder::SlotId findVertexPropSlot(const PEPlan& plan, LabelId lid, uint16_t pid) {
    for (size_t i = 0; i < plan.prop_order.size(); ++i) {
        if (plan.prop_order[i].first == lid && plan.prop_order[i].second == pid)
            return plan.prop_slot_ids[i];
    }
    return binder::INVALID_SLOT_ID;
}

binder::SlotId findEdgePropSlot(const PEPlan& plan, EdgeLabelId elid, uint16_t pid) {
    for (size_t i = 0; i < plan.edge_prop_order.size(); ++i) {
        if (plan.edge_prop_order[i].first == elid && plan.edge_prop_order[i].second == pid)
            return plan.edge_prop_slot_ids[i];
    }
    return binder::INVALID_SLOT_ID;
}

/// Rewrite a BoundExpression, replacing BoundPropertyRef with BoundColumnRef
/// referencing the slot_id of the corresponding flat property column (or, in
/// the covering case, leaving BoundPropertyRef intact but pointing its inner
/// BoundColumnRef at the appended object slot).
bool rewriteExpr(binder::BoundExpression& expr, const PEPlans& plans, const SlotResolver& resolver) {
    auto planForName = [&](const std::string& name) -> const PEPlan* {
        binder::SlotId canon = resolver.canonicalForName(name);
        if (canon == binder::INVALID_SLOT_ID)
            return nullptr;
        auto it = plans.find(canon);
        return it != plans.end() ? &it->second : nullptr;
    };
    /// Prefer the bind-time slot_id carried on the BoundColumnRef, falling
    /// back to name-based lookup. The bind-time slot is scope-stable.
    auto planForSlot = [&](binder::SlotId slot, const std::string& name) -> const PEPlan* {
        if (slot != binder::INVALID_SLOT_ID) {
            binder::SlotId canon = resolver.canonicalOf(slot);
            if (canon != binder::INVALID_SLOT_ID) {
                auto it = plans.find(canon);
                if (it != plans.end())
                    return &it->second;
            }
        }
        return planForName(name);
    };
    /// Scope-aware variant. The bind-time slot is authoritative when scope
    /// provenance exists; name lookup is allowed only when it resolves to the
    /// same canonical slot (so legacy refs without scope keep old behavior).
    auto planForRef = [&](const binder::BoundColumnRef& ref) -> const PEPlan* {
        if (ref.scope_id == binder::INVALID_SCOPE_ID)
            return planForSlot(ref.slot_id, ref.name);
        if (ref.slot_id == binder::INVALID_SLOT_ID)
            return nullptr;
        binder::SlotId canon = resolver.canonicalOf(ref.slot_id);
        if (canon != binder::INVALID_SLOT_ID) {
            auto it = plans.find(canon);
            if (it != plans.end())
                return &it->second;
        }
        // Scalar refs do not have cross-scope object-slot ambiguity; keep the
        // legacy name fallback so UNION text projections and aggregate
        // expressions continue to resolve through name-based plans.
        if (!binder::isSemanticGraphKind(ref.type.kind) && !binder::isTopologyKind(ref.type.kind))
            return planForName(ref.name);
        // Only names bound in multiple scopes need the strict path.
        if (!resolver.isAmbiguousName(ref.name))
            return planForName(ref.name);
        // Legacy global map is authoritative for carry-forward aliases whose
        // scope_id still points at the pre-WITH scope.
        binder::SlotId global_slot = resolver.slotForName(ref.name);
        if (global_slot != binder::INVALID_SLOT_ID && resolver.canonicalOf(global_slot) == canon)
            return planForName(ref.name);
        binder::SlotId name_slot = resolver.slotForName(ref.scope_id, ref.name);
        if (name_slot == binder::INVALID_SLOT_ID)
            return nullptr;
        if (resolver.canonicalOf(name_slot) != canon)
            return nullptr;
        return planForName(ref.name);
    };
    bool changed = std::visit(
        [&](auto& val) -> bool {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                if (!val)
                    return false;
                std::string var = varNameFromObject(val->object);
                if (var.empty())
                    return false;
                binder::SlotId bind_slot = binder::INVALID_SLOT_ID;
                if (auto* cref = std::get_if<binder::BoundColumnRef>(&val->object))
                    bind_slot = cref->slot_id;
                const PEPlan* pi = nullptr;
                if (auto* cref = std::get_if<binder::BoundColumnRef>(&val->object))
                    pi = planForRef(*cref);
                else
                    pi = planForSlot(bind_slot, var);
                if (!pi)
                    return false;

                bool is_edge = false;
                if (auto* vref = std::get_if<binder::BoundVariableRef>(&val->object))
                    is_edge = (vref->type.kind == binder::BoundTypeKind::EDGE);
                else if (auto* cref = std::get_if<binder::BoundColumnRef>(&val->object))
                    is_edge = (cref->type.kind == binder::BoundTypeKind::EDGE);

                // Multi-candidate vertex property: rewrite the whole
                // BoundPropertyRef to the coalesced flat column.
                if (!is_edge && val->candidates.size() > 1) {
                    auto co = pi->coalesce_vertices.find(val->property_name);
                    if (co != pi->coalesce_vertices.end()) {
                        expr = binder::BoundColumnRef{0, co->second.type, var, co->second.slot_id};
                        return true;
                    }
                }

                // Covering case: object column exists → rewrite the inner
                // BoundColumnRef/BoundVariableRef to point at the object slot,
                // and keep the BoundPropertyRef wrapper so the runtime
                // evaluator extracts the property out of the constructed
                // VertexValue/EdgeValue.
                if (pi->object_slot_id != binder::INVALID_SLOT_ID) {
                    bool changed_inner = false;
                    if (auto* cref = std::get_if<binder::BoundColumnRef>(&val->object)) {
                        if (cref->slot_id != pi->object_slot_id) {
                            cref->slot_id = pi->object_slot_id;
                            cref->column_index = pi->object_slot_id;
                            changed_inner = true;
                        }
                    } else if (auto* vref = std::get_if<binder::BoundVariableRef>(&val->object)) {
                        val->object = binder::BoundColumnRef{0, vref->type, vref->name, pi->object_slot_id};
                        changed_inner = true;
                    }
                    return changed_inner;
                }

                // Flat-column case: pick the matching candidate slot and
                // replace the whole BoundPropertyRef with a BoundColumnRef.
                if (is_edge) {
                    for (const auto& cand : val->candidates) {
                        binder::SlotId sid = findEdgePropSlot(*pi, EdgeLabelId{cand.label_id}, cand.prop_id);
                        if (sid != binder::INVALID_SLOT_ID) {
                            expr = binder::BoundColumnRef{0, cand.type, var, sid};
                            return true;
                        }
                    }
                } else {
                    for (const auto& cand : val->candidates) {
                        binder::SlotId sid = findVertexPropSlot(*pi, cand.label_id, cand.prop_id);
                        if (sid != binder::INVALID_SLOT_ID) {
                            expr = binder::BoundColumnRef{0, cand.type, var, sid};
                            return true;
                        }
                    }
                }
                return false;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>>) {
                if (!val)
                    return false;
                bool changed_inner = false;
                std::string var = varNameFromObject(val->object);
                if (!var.empty()) {
                    binder::SlotId bind_slot = binder::INVALID_SLOT_ID;
                    if (auto* cref = std::get_if<binder::BoundColumnRef>(&val->object))
                        bind_slot = cref->slot_id;
                    const PEPlan* pi = nullptr;
                    if (auto* cref = std::get_if<binder::BoundColumnRef>(&val->object))
                        pi = planForRef(*cref);
                    else
                        pi = planForSlot(bind_slot, var);
                    if (pi) {
                        auto co = pi->coalesce_vertices.find(val->property);
                        if (co != pi->coalesce_vertices.end()) {
                            expr = binder::BoundColumnRef{0, co->second.type, var, co->second.slot_id};
                            return true;
                        }
                    }
                    if (pi && pi->object_slot_id != binder::INVALID_SLOT_ID) {
                        if (auto* cref = std::get_if<binder::BoundColumnRef>(&val->object)) {
                            if (cref->slot_id != pi->object_slot_id) {
                                cref->slot_id = pi->object_slot_id;
                                cref->column_index = pi->object_slot_id;
                                changed_inner = true;
                            }
                        } else if (auto* vref = std::get_if<binder::BoundVariableRef>(&val->object)) {
                            val->object = binder::BoundColumnRef{0, vref->type, vref->name, pi->object_slot_id};
                            changed_inner = true;
                        }
                    }
                }
                changed_inner |= rewriteExpr(val->object, plans, resolver);
                return changed_inner;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                // labels(x) reads the label set the PE already materialises
                // (LoadVertexLabels). Without this the call keeps its vertex
                // argument and the evaluator can only answer it by looking at a
                // fully constructed VertexValue — which is what forced
                // ConstructVertex (3 storage reads per vertex) for `WHERE m:Comment`.
                if (!val || !val->func_def || val->func_def->name != "labels" || val->args.size() != 1)
                    return false;
                std::string var = varNameFromObject(val->args[0]);
                if (var.empty())
                    return false;
                const PEPlan* pi = nullptr;
                if (auto* cref = std::get_if<binder::BoundColumnRef>(&val->args[0]))
                    pi = planForRef(*cref);
                if (!pi)
                    pi = planForSlot(binder::INVALID_SLOT_ID, var);
                if (!pi || pi->labels_slot_id == binder::INVALID_SLOT_ID)
                    return false;
                expr = binder::BoundColumnRef{0, binder::BoundType::List(binder::BoundType::String()), var,
                                              pi->labels_slot_id};
                return true;
            } else if constexpr (std::is_same_v<T, binder::BoundVariableRef>) {
                if (!binder::isSemanticGraphKind(val.type.kind))
                    return false;
                const PEPlan* pi = planForSlot(binder::INVALID_SLOT_ID, val.name);
                if (!pi)
                    return false;
                binder::SlotId target =
                    pi->object_slot_id != binder::INVALID_SLOT_ID ? pi->object_slot_id : pi->source_slot_id;
                if (target == binder::INVALID_SLOT_ID)
                    return false;
                expr = binder::BoundColumnRef{0, val.type, val.name, target};
                return true;
            } else if constexpr (std::is_same_v<T, binder::BoundColumnRef>) {
                // Topology-stage references must keep reading the topology
                // column. Promoting them to a ConstructVertex/Edge object
                // slot would change their runtime type and break filters that
                // deliberately compare two VertexRef/EdgeKey values (e.g. the
                // saved-correlation equality filter in EXISTS sub-plans).
                if (binder::isTopologyKind(val.type.kind))
                    return false;
                // Anonymous refs are internal (e.g. cross-product equality
                // right operands) and must read the raw source column; PE
                // promotion would redirect both operands to the same
                // name-based object slot.
                // Internal equality refs must read the raw source column; PE
                // promotion would redirect both operands to the same
                // name-based object slot.
                if (val.name.empty() || binder::isJoinEqualityRef(val.name))
                    return false;
                // Scalar aliases may reuse a graph variable's slot when the
                // projection shadows it (`RETURN n.num AS n`). They must keep
                // reading the scalar aggregate/projection column — promoting
                // them to the graph object slot would replace the value with
                // a VertexValue.
                if (!binder::isSemanticGraphKind(val.type.kind))
                    return false;
                const PEPlan* pi = planForRef(val);
                if (!pi)
                    return false;
                binder::SlotId target =
                    pi->object_slot_id != binder::INVALID_SLOT_ID ? pi->object_slot_id : pi->source_slot_id;
                if (target == binder::INVALID_SLOT_ID || target == val.slot_id)
                    return false;
                val.slot_id = target;
                val.column_index = target;
                return true;
            } else if constexpr (std::is_same_v<T, binder::BoundPatternComprehension>) {
                // Hoisting left a placeholder pointing at the precomputed
                // list column. Rewrite it to a BoundColumnRef so the evaluator
                // treats it as an ordinary column read.
                if (val.output_slot == binder::INVALID_SLOT_ID)
                    return false;
                expr = binder::BoundColumnRef{0, val.result_type, val.output_name, val.output_slot};
                return true;
            }
            // Variants with only recursion (no leaf rewrite) fall through;
            // their children are visited by forEachSubExpr below.
            return false;
        },
        expr);
    forEachSubExpr(expr, [&](binder::BoundExpression& child) { changed |= rewriteExpr(child, plans, resolver); });
    return changed;
}

void rewriteOp(binder::BoundLogicalOperator& op, const PEPlans& plans, const SlotResolver& resolver) {
    std::visit(
        [&](auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>>) {
                if (v)
                    rewriteExpr(v->predicate, plans, resolver);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                if (v) {
                    for (auto& item : v->items)
                        rewriteExpr(item.expr, plans, resolver);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>>) {
                if (v) {
                    for (auto& item : v->items)
                        rewriteExpr(item.expr, plans, resolver);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>>) {
                if (v) {
                    for (auto& k : v->group_keys)
                        rewriteExpr(k, plans, resolver);
                    for (auto& agg : v->aggregates)
                        for (auto& arg : agg.arguments)
                            rewriteExpr(arg, plans, resolver);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>>) {
                if (v)
                    rewriteExpr(v->list_expr, plans, resolver);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>>) {
                if (v)
                    rewriteExpr(v->list_expr, plans, resolver);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>>) {
                // SET items' value_expr may reference entity variables (e.g.
                // `SET r = a` where a is a vertex). Rewrite those BoundColumnRefs
                // to point at the ConstructVertex object slot so the runtime
                // sees a fully-built VertexValue/EdgeValue, not a topology-form
                // VertexRef/EdgeKey.
                if (v) {
                    for (auto& item : v->items) {
                        if (item.value_expr)
                            rewriteExpr(*item.value_expr, plans, resolver);
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>>) {
                // ON CREATE / ON MATCH SET items have the same need as BoundSetOp.
                if (v) {
                    auto rewriteItems = [&](std::vector<binder::BoundSetOp::SetItem>& items) {
                        for (auto& item : items) {
                            if (item.value_expr)
                                rewriteExpr(*item.value_expr, plans, resolver);
                        }
                    };
                    rewriteItems(v->on_create_items);
                    rewriteItems(v->on_match_items);
                    // Property filters / pending props may reference bound
                    // variables (e.g. MERGE (x {name: a.name})) whose props
                    // were lowered to flat extract slots.
                    for (auto& [pid, e] : v->start_prop_filters)
                        rewriteExpr(e, plans, resolver);
                    for (auto& [pid, e] : v->edge_prop_filters)
                        rewriteExpr(e, plans, resolver);
                    for (auto& [pid, e] : v->end_prop_filters)
                        rewriteExpr(e, plans, resolver);
                    for (auto& [pn, e] : v->start_pending_props)
                        rewriteExpr(e, plans, resolver);
                    for (auto& [pn, e] : v->edge_pending_props)
                        rewriteExpr(e, plans, resolver);
                    for (auto& [pn, e] : v->end_pending_props)
                        rewriteExpr(e, plans, resolver);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                // CREATE (x {name: c.name + '0'}) — property value expressions
                // reference matched variables whose props were lowered to
                // flat extract slots.
                if (v) {
                    for (auto& [lid, props] : v->label_properties)
                        for (auto& [pid, e] : props)
                            rewriteExpr(e, plans, resolver);
                    for (auto& [pn, e] : v->pending_props)
                        rewriteExpr(e, plans, resolver);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>>) {
                if (v) {
                    for (auto& [pid, e] : v->properties)
                        rewriteExpr(e, plans, resolver);
                    for (auto& [pn, e] : v->pending_props)
                        rewriteExpr(e, plans, resolver);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>>) {
                if (v) {
                    for (auto& t : v->targets)
                        if (t.expr)
                            rewriteExpr(*t.expr, plans, resolver);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>>) {
                // CBO equi-join hints are clones of Filter predicates; rewrite
                // them to the same flat property columns as the Filter.
                if (v) {
                    for (auto& cond : v->join_conditions)
                        rewriteExpr(cond, plans, resolver);
                }
            }
            // Write ops (Remove/Delete) and pure-passthrough ops
            // (PathBuild/Skip/Limit/Distinct, Expand/VarLenExpand,
            // BinaryJoin/LeftJoin/SemiJoin/Union) don't need expr rewriting at
            // this op; their children are visited below. Leaves (Scan /
            // LabelScan / Singleton / CorrelatedSource) are unmodified.
        },
        op);

    forEachExtractionChild(op, [&](auto& child) { rewriteOp(child, plans, resolver); });
}

/// Append a passthrough item `BoundColumnRef(slot=S) AS __alias_<Y>_<kind>`
/// to the given Project. Also register the alias name → slot in name_to_slot.
///
/// The ref carries the alias name so ExpressionCompiler resolves its slot_id
/// against the child layout. lowerColumnIndices only promotes *semantic
/// graph* refs, so the scalar/ANY/List types used here are left untouched.
/// (An anonymous ref would skip slot resolution and read column 0.)
void appendAliasPassthroughItem(binder::BoundProjectOp& proj, const std::string& alias_name, binder::SlotId source_slot,
                                const binder::BoundType& result_type, NameSlotMap& name_to_slot) {
    binder::BoundProjectOp::ProjectItem item;
    item.expr = binder::BoundColumnRef{0, result_type, alias_name, source_slot};
    item.alias = alias_name;
    item.result_type = result_type;
    // Internal forwarding column: no user identity; the layout slot comes from
    // the expression's (internal) slot at lowering time.
    item.slot = binder::INVALID_SLOT_ID;
    name_to_slot[alias_name] = source_slot;
    proj.items.push_back(std::move(item));
}

/// Recursive helper for lowerAliasPassthrough. It appends the flat forwarding
/// columns a Project needs so a forwarded graph variable's PE columns survive
/// the row-shaping boundary (§6.2).
///
/// Output identities (`ProjectItem::slot`) are binder-owned and are NOT
/// touched here: no slot is allocated, no identity is rewritten.
void lowerAliasPassthroughOp(binder::BoundLogicalOperator& op, const PEPlans& plans, NameSlotMap& name_to_slot,
                             const AliasSlotMap& alias_map, ProjectionCarriers& carriers) {
    SlotResolver resolver(name_to_slot, alias_map);
    std::visit(
        [&](auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                if (!v)
                    return;
                // A "forward" is a bare BoundVariableRef OR BoundColumnRef - the
                // binder emits `WITH n` as a BoundColumnRef and `WITH n AS m` as
                // a BoundVariableRef, so both must be recognised. The ref's
                // static type guards PEPlan promotion / flat appends to graph
                // entities (a scalar alias shadowing a graph name must not
                // re-materialise the old node's columns).
                auto forwardRef =
                    [](const binder::BoundExpression& e) -> std::pair<std::string, binder::BoundTypeKind> {
                    if (auto* vr = std::get_if<binder::BoundVariableRef>(&e))
                        return {vr->name, vr->type.kind};
                    if (auto* cr = std::get_if<binder::BoundColumnRef>(&e))
                        return {cr->name, cr->type.kind};
                    return {"", binder::BoundTypeKind::ANY};
                };
                auto isGraphKind = [](binder::BoundTypeKind k) {
                    return k == binder::BoundTypeKind::VERTEX || k == binder::BoundTypeKind::EDGE ||
                           k == binder::BoundTypeKind::VERTEX_REF || k == binder::BoundTypeKind::EDGE_KEY;
                };
                const size_t original_count = v->items.size();
                // Output carrier (Q2): the slot the item's *rewritten*
                // expression will produce. A forward graph variable is promoted
                // (below) to the source variable's object column when PE built
                // one, else to the canonical source slot; derived items keep
                // their own user identity.
                std::vector<binder::SlotId> item_carriers(original_count, binder::INVALID_SLOT_ID);
                for (size_t i = 0; i < original_count; ++i) {
                    binder::SlotId carrier = v->items[i].slot;
                    auto [cfwd, ckind] = forwardRef(v->items[i].expr);
                    if (!cfwd.empty() && isGraphKind(ckind)) {
                        binder::SlotId src = binder::INVALID_SLOT_ID;
                        if (auto* cr = std::get_if<binder::BoundColumnRef>(&v->items[i].expr);
                            cr != nullptr && cr->slot_id != binder::INVALID_SLOT_ID)
                            src = cr->slot_id;
                        if (src == binder::INVALID_SLOT_ID)
                            src = resolver.slotForName(cfwd);
                        const binder::SlotId canon = resolver.canonicalOf(src);
                        if (canon != binder::INVALID_SLOT_ID) {
                            auto pit = plans.find(canon);
                            if (pit != plans.end())
                                carrier = pit->second.object_slot_id != binder::INVALID_SLOT_ID
                                              ? pit->second.object_slot_id
                                              : canon;
                        }
                    }
                    item_carriers[i] = carrier;
                }
                carriers[v.get()] = std::move(item_carriers);
                for (size_t i = 0; i < original_count; ++i) {
                    auto [fwd, fwd_kind] = forwardRef(v->items[i].expr);
                    if (fwd.empty() || !isGraphKind(fwd_kind))
                        continue;
                    // Prefer the bind-time slot carried by the expression itself
                    // (scope stable, unlike a global name lookup), then the name
                    // map.
                    binder::SlotId src = binder::INVALID_SLOT_ID;
                    if (auto* cr = std::get_if<binder::BoundColumnRef>(&v->items[i].expr);
                        cr != nullptr && cr->slot_id != binder::INVALID_SLOT_ID)
                        src = cr->slot_id;
                    if (src == binder::INVALID_SLOT_ID)
                        src = resolver.slotForName(fwd);
                    const binder::SlotId canon = resolver.canonicalOf(src);
                    if (canon == binder::INVALID_SLOT_ID)
                        continue;
                    auto it = plans.find(canon);
                    if (it == plans.end())
                        continue;
                    const PEPlan& pi = it->second;
                    if (pi.object_slot_id != binder::INVALID_SLOT_ID)
                        continue; // covering - flat slots don't exist
                    const std::string tag = v->items[i].alias.empty() ? fwd : v->items[i].alias;
                    for (size_t j = 0; j < pi.prop_order.size(); ++j) {
                        appendAliasPassthroughItem(*v,
                                                   "__fwd_" + tag + "_v_" + std::to_string(pi.prop_order[j].first) +
                                                       "_" + std::to_string(pi.prop_order[j].second),
                                                   pi.prop_slot_ids[j], binder::BoundType::Any(), name_to_slot);
                    }
                    for (size_t j = 0; j < pi.edge_prop_order.size(); ++j) {
                        appendAliasPassthroughItem(*v,
                                                   "__fwd_" + tag + "_e_" +
                                                       std::to_string(pi.edge_prop_order[j].first) + "_" +
                                                       std::to_string(pi.edge_prop_order[j].second),
                                                   pi.edge_prop_slot_ids[j], binder::BoundType::Any(), name_to_slot);
                    }
                    // Multi-candidate properties are emitted as one coalesced
                    // flat column; that column must be forwarded too, or a
                    // downstream `WITH n RETURN n.name` reads a slot the
                    // Project dropped.
                    for (const auto& [prop, co] : pi.coalesce_vertices) {
                        appendAliasPassthroughItem(*v, "__fwd_" + tag + "_c_" + prop, co.slot_id, co.type,
                                                   name_to_slot);
                    }
                    if (pi.labels_slot_id != binder::INVALID_SLOT_ID) {
                        appendAliasPassthroughItem(*v, "__fwd_" + tag + "_labels", pi.labels_slot_id,
                                                   binder::BoundType::List(binder::BoundType::String()), name_to_slot);
                    }
                    if (pi.type_slot_id != binder::INVALID_SLOT_ID) {
                        appendAliasPassthroughItem(*v, "__fwd_" + tag + "_type", pi.type_slot_id,
                                                   binder::BoundType::String(), name_to_slot);
                    }
                }
            }
            // Non-Project ops have no per-op work; their children (which may
            // contain Projects) are visited below.
        },
        op);

    forEachExtractionChild(
        op, [&](auto& child) { lowerAliasPassthroughOp(child, plans, name_to_slot, alias_map, carriers); });
}

} // namespace

void lowerAliasPassthrough(binder::BoundLogicalOperator& root, const PEPlans& plans, NameSlotMap& name_to_slot,
                           AliasSlotMap& alias_map, ProjectionCarriers& carriers) {
    lowerAliasPassthroughOp(root, plans, name_to_slot, alias_map, carriers);
}

std::string describeBoundExpression(const binder::BoundExpression& expr) {
    std::string out;
    std::visit(
        [&](const auto& ptr) {
            using T = std::decay_t<decltype(ptr)>;
            if constexpr (std::is_same_v<T, binder::BoundColumnRef>) {
                out = "ColRef(" + ptr.name + " slot=" + std::to_string(ptr.slot_id) +
                      " kind=" + std::to_string(static_cast<int>(ptr.type.kind)) + ")";
            } else if constexpr (std::is_same_v<T, binder::BoundLiteral>) {
                out = "Literal";
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                out = "PropRef(" + (ptr ? ptr->property_name : std::string("?")) +
                      " cands=" + std::to_string(ptr ? ptr->candidates.size() : 0) +
                      " obj=" + (ptr ? describeBoundExpression(ptr->object) : std::string("?")) + ")";
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryOp>>) {
                out = "Binary(" + std::to_string(ptr ? static_cast<int>(ptr->op) : -1) + ", " +
                      (ptr ? describeBoundExpression(ptr->left) : std::string("?")) + ", " +
                      (ptr ? describeBoundExpression(ptr->right) : std::string("?")) + ")";
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                out = "Func(" + (ptr && ptr->func_def ? ptr->func_def->name : std::string("?")) + ")";
            } else {
                out = "expr#" + std::to_string(expr.index());
            }
        },
        expr);
    return out;
}

void lowerEdgeUniquenessRefs(binder::BoundLogicalOperator& op, const NameSlotMap& var_slots) {
    std::visit(
        [&](auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>>) {
                if (!v)
                    return;
                auto* call = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&v->predicate);
                if (!call || !*call || !(*call)->func_def || (*call)->func_def->name != "__edge_unique")
                    return;
                for (auto& arg : (*call)->args) {
                    auto* ref = std::get_if<binder::BoundColumnRef>(&arg);
                    if (!ref || ref->type.kind != binder::BoundTypeKind::EDGE)
                        continue;
                    auto it = var_slots.find(ref->name);
                    if (it == var_slots.end())
                        continue;
                    ref->slot_id = it->second;
                    ref->type = binder::BoundType::EdgeKey();
                }
            }
        },
        op);
    forEachExtractionChild(op, [&](auto& child) { lowerEdgeUniquenessRefs(child, var_slots); });
}

void lowerPredicateRefs(binder::BoundLogicalOperator& op, const NameSlotMap& var_slots) {
    std::visit(
        [&](auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>>) {
                if (!v)
                    return;
                auto* bin = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&v->predicate);
                if (!bin || !*bin || (*bin)->op != cypher::BinaryOperator::IN)
                    return;
                auto* ref = std::get_if<binder::BoundColumnRef>(&(*bin)->left);
                if (!ref)
                    return;
                binder::BoundType lowered;
                if (ref->type.kind == binder::BoundTypeKind::VERTEX)
                    lowered = binder::BoundType::VertexRef();
                else if (ref->type.kind == binder::BoundTypeKind::EDGE)
                    lowered = binder::BoundType::EdgeKey();
                else
                    return;
                auto it = var_slots.find(ref->name);
                if (it == var_slots.end())
                    return;
                ref->slot_id = it->second;
                ref->type = lowered;
            }
        },
        op);
    forEachExtractionChild(op, [&](auto& child) { lowerPredicateRefs(child, var_slots); });
}

void lowerColumnIndices(binder::BoundLogicalOperator& op, const PEPlans& plans, const SlotResolver& resolver) {
    rewriteOp(op, plans, resolver);
}

} // namespace optimizer
} // namespace eugraph
