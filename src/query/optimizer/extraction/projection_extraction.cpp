#include "query/optimizer/extraction/projection_extraction.hpp"

#include "common/config/env_vars.hpp"
#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/optimizer/analysis/plan_refs.hpp"
#include "query/optimizer/analysis/slot_refs.hpp"

#include <cstdlib>
#include <spdlog/spdlog.h>

#include "query/planner/binder/join_equality.hpp"

#include "query/planner/bound_expression/bound_binary_op.hpp"
#include "query/planner/bound_expression/bound_dynamic_property_ref.hpp"
#include "query/planner/bound_expression/bound_expression_walk.hpp"
#include "query/planner/bound_expression/bound_function_call.hpp"
#include "query/planner/bound_expression/bound_map.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/bound_expression/bound_quantifier_expr.hpp"
#include "query/planner/bound_expression/bound_slice.hpp"
#include "query/planner/bound_expression/bound_subscript.hpp"
#include "query/planner/bound_expression/bound_variable_ref.hpp"
#include "query/planner/logical_plan/operator/bound_aggregate_op.hpp"
#include "query/planner/logical_plan/operator/bound_create_edge_op.hpp"
#include "query/planner/logical_plan/operator/bound_create_node_op.hpp"
#include "query/planner/logical_plan/operator/bound_delete_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_limit_op.hpp"
#include "query/planner/logical_plan/operator/bound_merge_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_apply_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_remove_op.hpp"
#include "query/planner/logical_plan/operator/bound_set_op.hpp"
#include "query/planner/logical_plan/operator/bound_sort_op.hpp"
#include "query/planner/logical_plan/operator/bound_unwind_op.hpp"

#include <algorithm>

namespace eugraph {
namespace optimizer {

namespace {

using binder::forEachSubExpr;

/// Extract the source variable name when a Project item's expression is a
/// bare forward (`WITH n` or `WITH n AS m`). Returns empty string for
/// derived expressions (`n.age + 1`, `count(*)`, etc.).
std::string forwardRefName(const binder::BoundExpression& expr) {
    if (auto* vr = std::get_if<binder::BoundVariableRef>(&expr))
        return vr->name;
    if (auto* cr = std::get_if<binder::BoundColumnRef>(&expr))
        return cr->name;
    return "";
}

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

/// Extract a variable name from an object expression (BoundVariableRef or
/// BoundColumnRef). Also unwraps BoundLabelCast and startNode/endNode
/// function calls. Returns empty string if not extractable.
std::string varNameFromObject(const binder::BoundExpression& obj) {
    if (auto* vref = std::get_if<binder::BoundVariableRef>(&obj))
        return vref->name;
    if (auto* cref = std::get_if<binder::BoundColumnRef>(&obj))
        return cref->name;
    if (auto* lc = std::get_if<std::unique_ptr<binder::BoundLabelCast>>(&obj)) {
        if (*lc)
            return varNameFromObject((*lc)->object);
    }
    if (auto* fc = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&obj)) {
        if (*fc && ((*fc)->func_def && ((*fc)->func_def->name == "startNode" || (*fc)->func_def->name == "endNode")) &&
            !(*fc)->args.empty())
            return varNameFromObject((*fc)->args[0]);
    }
    return "";
}

/// Resolve a direct entity reference to its canonical slot.
binder::SlotId canonicalSlotOfRef(const binder::BoundExpression& expr, const SlotResolver& resolver) {
    binder::SlotId slot = binder::INVALID_SLOT_ID;
    std::string name;
    if (const auto* cr = std::get_if<binder::BoundColumnRef>(&expr)) {
        slot = cr->slot_id;
        name = cr->name;
    } else if (const auto* vr = std::get_if<binder::BoundVariableRef>(&expr)) {
        name = vr->name;
    } else {
        return binder::INVALID_SLOT_ID;
    }
    // Names are authoritative for demand, matching collectExprReqs: a ref may
    // carry a stale bind-time slot after later alias allocation (e.g.
    // `WITH n AS a ... RETURN a`), while the name resolves through the alias
    // chain. Slot is the fallback for anonymous refs.
    if (!name.empty()) {
        const binder::SlotId by_name = resolver.canonicalForName(name);
        if (by_name != binder::INVALID_SLOT_ID)
            return by_name;
    }
    if (slot != binder::INVALID_SLOT_ID)
        return resolver.canonicalOf(slot);
    return binder::INVALID_SLOT_ID;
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

/// Look up the slot for a variable name. The caller guarantees the name has
/// been registered via allocateAllSlots, so this never returns INVALID.
binder::SlotId slotForName(const NameSlotMap& name_to_slot, const std::string& name) {
    if (name.empty())
        return binder::INVALID_SLOT_ID;
    auto it = name_to_slot.find(name);
    return it != name_to_slot.end() ? it->second : binder::INVALID_SLOT_ID;
}

/// Lookup-or-allocate: ensures `name` has a slot. Used by allocateAllSlots.
binder::SlotId ensureSlot(NameSlotMap& name_to_slot, binder::SlotAllocator& alloc, const std::string& name) {
    if (name.empty())
        return binder::INVALID_SLOT_ID;
    auto it = name_to_slot.find(name);
    if (it != name_to_slot.end())
        return it->second;
    binder::SlotId sid = alloc.next();
    name_to_slot.emplace(name, sid);
    return sid;
}

/// Iterate over every child of `op`, invoking `visit(child)` once per child.
/// Unifies child traversal across the four tree-walking passes
/// (collectOpReqs / collectSourceTypesOp / lowerAliasPassthroughOp / rewriteOp)
/// so the set of "which operators have children, and how many" lives in one
/// place. Adding a new op or closing a recursion gap is a single edit instead
/// of four.
///
/// Categories:
///   - Leaves (no children): BoundScanOp, BoundLabelScanOp, BoundSingletonOp,
///     BoundCorrelatedSourceOp.
///   - One child via `op->child`: Filter, Project, Sort, Aggregate, Expand,
///     VarLenExpand, Unwind, PathBuild, Skip, Limit, Distinct, Set, Remove,
///     Delete, Merge, CreateEdge.
///   - Optional child via `op->child` (std::optional): CreateNode.
///   - Two children via `op->left` / `op->right`: BinaryJoin, LeftJoin,
///     SemiJoin, Union.
template <typename OpRef, typename Visit> void forEachChild(OpRef&& op, Visit&& visit) {
    std::visit(
        [&](auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundPathBuildOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundPathCountOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundSkipOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundLimitOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundDistinctOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundRemoveOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>>) {
                if (v)
                    visit(v->child);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                if (v && v->child)
                    visit(*v->child);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>>) {
                // Two inputs: the row source and the body sub-plan. The body is
                // walked like any other subtree so slot allocation / rewriting see
                // the operators inside it.
                if (v) {
                    visit(v->child);
                    visit(v->body);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSemiJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundUnionOp>>) {
                if (v) {
                    visit(v->left);
                    visit(v->right);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeJoinOp>>) {
                // Slot allocation / predicate lowering / requirement collection
                // must see the anchor subtree. The probe is a descriptor leaf
                // consumed by physical lowering, not a logical sub-plan.
                if (v)
                    visit(v->anchor);
            }
            // Leaves: BoundScanOp / BoundLabelScanOp / BoundSingletonOp /
            // BoundCorrelatedSourceOp / BoundCallOp — no children.
        },
        std::forward<OpRef>(op));
}

/// Walk a BoundExpression and ensure every variable name referenced in it
/// has a slot. Used by allocateAllSlots.
void ensureSlotsInExpr(const binder::BoundExpression& expr, NameSlotMap& name_to_slot, binder::SlotAllocator& alloc) {
    // Per-variant leaf work: ensure slots for the variable names referenced
    // at this node (object names of PropertyRef / LabelCast / FunctionCall
    // args, plus BoundVariableRef / BoundColumnRef). PropertyRef and
    // DynamicPropertyRef carry per-visitor semantics around their `object`
    // child (handled here explicitly), so forEachSubExpr skips them.
    std::visit(
        [&](auto& val) {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                if (val) {
                    std::string var = varNameFromObject(val->object);
                    if (!var.empty())
                        ensureSlot(name_to_slot, alloc, var);
                    ensureSlotsInExpr(val->object, name_to_slot, alloc);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>>) {
                if (val)
                    ensureSlotsInExpr(val->object, name_to_slot, alloc);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                if (val) {
                    for (auto& arg : val->args) {
                        std::string var = varNameFromObject(arg);
                        if (!var.empty())
                            ensureSlot(name_to_slot, alloc, var);
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLabelCast>>) {
                if (val) {
                    std::string var = varNameFromObject(val->object);
                    if (!var.empty())
                        ensureSlot(name_to_slot, alloc, var);
                }
            } else if constexpr (std::is_same_v<T, binder::BoundVariableRef>) {
                if (!val.name.empty() && !binder::isJoinEqualityRef(val.name))
                    ensureSlot(name_to_slot, alloc, val.name);
            } else if constexpr (std::is_same_v<T, binder::BoundColumnRef>) {
                if (!val.name.empty() && !binder::isJoinEqualityRef(val.name))
                    ensureSlot(name_to_slot, alloc, val.name);
            }
        },
        expr);
    forEachSubExpr(expr, [&](const binder::BoundExpression& child) { ensureSlotsInExpr(child, name_to_slot, alloc); });
}

/// Recursive helper for allocateAllSlots. Walks the bound tree and ensures
/// every variable-producing op and every alias gets a slot.
static thread_local bool g_alloc_inside_left_join = false;

void allocateSlotsInOp(const binder::BoundLogicalOperator& op, NameSlotMap& name_to_slot,
                       binder::SlotAllocator& alloc) {
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, binder::BoundScanOp> || std::is_same_v<T, binder::BoundLabelScanOp>) {
                if (!v.variable.empty())
                    ensureSlot(name_to_slot, alloc, v.variable);
            } else if constexpr (std::is_same_v<T, binder::BoundSingletonOp>) {
                // Leaf with no output columns.
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCallOp>>) {
                if (v) {
                    for (const auto& name : v->output_names)
                        ensureSlot(name_to_slot, alloc, name);
                }
            } else if constexpr (std::is_same_v<T, binder::BoundCorrelatedSourceOp>) {
                for (const auto& var : v.variables)
                    ensureSlot(name_to_slot, alloc, var);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>>) {
                if (v) {
                    ensureSlotsInExpr(v->predicate, name_to_slot, alloc);
                    allocateSlotsInOp(v->child, name_to_slot, alloc);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                if (v) {
                    // Bottom-up: recurse into child FIRST so the input scope's
                    // names are in name_to_slot before we capture item.input_slot.
                    // Then process items in three passes:
                    //   Pass 1: ensure input scope complete + capture
                    //           item.input_slot from CURRENT (input) state.
                    //   Pass 2: allocate alias slots. Forward renames
                    //           (src_name≠alias) update name_to_slot; non-forward
                    //           (computed) aliases don't — they must not shadow
                    //           the inner-scope definition.
                    allocateSlotsInOp(v->child, name_to_slot, alloc);
                    for (auto& item : v->items)
                        ensureSlotsInExpr(item.expr, name_to_slot, alloc);
                    for (auto& item : v->items) {
                        std::string src_name = forwardRefName(item.expr);
                        if (auto* cref = std::get_if<binder::BoundColumnRef>(&item.expr);
                            cref && cref->slot_id != binder::INVALID_SLOT_ID) {
                            // The bind-time slot is scope-stable and globally
                            // unique (UNION sub-queries continue the allocator).
                            // A name lookup here could resolve a fresh MATCH b to
                            // an older WITH alias b (TCK With7).
                            item.input_slot = cref->slot_id;
                        } else {
                            item.input_slot =
                                src_name.empty() ? binder::INVALID_SLOT_ID : slotForName(name_to_slot, src_name);
                        }
                    }
                    for (auto& item : v->items) {
                        if (item.alias.empty())
                            continue;
                        std::string src_name = forwardRefName(item.expr);
                        if (!src_name.empty() && item.alias == src_name && item.input_slot != binder::INVALID_SLOT_ID) {
                            item.alias_slot = item.input_slot;
                            if (!g_alloc_inside_left_join)
                                name_to_slot[item.alias] = item.input_slot;
                            continue;
                        }
                        binder::SlotId fresh = alloc.next();
                        // Forward rename (WITH n AS a): update name_to_slot.
                        // Non-forward (RETURN a.id AS a): do NOT update — the
                        // inner scope's slot for 'a' must survive for
                        // downstream canonicalisation.
                        if (!src_name.empty())
                            name_to_slot[item.alias] = fresh;
                        item.alias_slot = fresh;
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>>) {
                if (v) {
                    for (auto& item : v->items)
                        ensureSlotsInExpr(item.expr, name_to_slot, alloc);
                    allocateSlotsInOp(v->child, name_to_slot, alloc);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>>) {
                if (v) {
                    for (auto& k : v->group_keys)
                        ensureSlotsInExpr(k, name_to_slot, alloc);
                    for (auto& agg : v->aggregates)
                        for (auto& arg : agg.arguments)
                            ensureSlotsInExpr(arg, name_to_slot, alloc);
                    for (const auto& name : v->output_names)
                        if (!name.empty())
                            ensureSlot(name_to_slot, alloc, name);
                    allocateSlotsInOp(v->child, name_to_slot, alloc);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                if (v) {
                    if (!v->edge_variable.empty()) {
                        binder::SlotId sid = ensureSlot(name_to_slot, alloc, v->edge_variable);
                        if (v->edge_slot_id == binder::INVALID_SLOT_ID)
                            v->planner_edge_slot_id = sid;
                    }
                    if (!v->dst_variable.empty()) {
                        binder::SlotId sid = ensureSlot(name_to_slot, alloc, v->dst_variable);
                        if (v->dst_slot_id == binder::INVALID_SLOT_ID)
                            v->planner_dst_slot_id = sid;
                    }
                    allocateSlotsInOp(v->child, name_to_slot, alloc);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                if (v) {
                    if (!v->path_variable.empty())
                        ensureSlot(name_to_slot, alloc, v->path_variable);
                    if (!v->edge_variable.empty()) {
                        binder::SlotId sid = ensureSlot(name_to_slot, alloc, v->edge_variable);
                        if (v->edge_slot_id == binder::INVALID_SLOT_ID)
                            v->planner_edge_slot_id = sid;
                    }
                    if (!v->dst_variable.empty()) {
                        binder::SlotId sid = ensureSlot(name_to_slot, alloc, v->dst_variable);
                        if (v->dst_slot_id == binder::INVALID_SLOT_ID)
                            v->planner_dst_slot_id = sid;
                    }
                    allocateSlotsInOp(v->child, name_to_slot, alloc);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>>) {
                if (v) {
                    ensureSlotsInExpr(v->list_expr, name_to_slot, alloc);
                    if (!v->variable.empty())
                        ensureSlot(name_to_slot, alloc, v->variable);
                    allocateSlotsInOp(v->child, name_to_slot, alloc);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>>) {
                if (v) {
                    ensureSlotsInExpr(v->list_expr, name_to_slot, alloc);
                    // The element variable and everything the body introduces already
                    // carry bind-time slots (the body binds in its own sub-scope, and
                    // the correlated source publishes the element's slot explicitly),
                    // so no name-based allocation is needed for them here.
                    allocateSlotsInOp(v->child, name_to_slot, alloc);
                    allocateSlotsInOp(v->body, name_to_slot, alloc);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPathBuildOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundPathCountOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundDistinctOp>>) {
                if (v)
                    allocateSlotsInOp(v->child, name_to_slot, alloc);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSkipOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundLimitOp>>) {
                if (v) {
                    if (v->expr)
                        ensureSlotsInExpr(*v->expr, name_to_slot, alloc);
                    allocateSlotsInOp(v->child, name_to_slot, alloc);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>>) {
                if (v) {
                    for (auto& item : v->items)
                        if (item.value_expr)
                            ensureSlotsInExpr(*item.value_expr, name_to_slot, alloc);
                    allocateSlotsInOp(v->child, name_to_slot, alloc);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundRemoveOp>>) {
                if (v)
                    allocateSlotsInOp(v->child, name_to_slot, alloc);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>>) {
                if (v) {
                    for (const auto& t : v->targets)
                        if (t.expr)
                            ensureSlotsInExpr(*t.expr, name_to_slot, alloc);
                    allocateSlotsInOp(v->child, name_to_slot, alloc);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>>) {
                if (v) {
                    for (const auto& [pn, e] : v->start_pending_props)
                        ensureSlotsInExpr(e, name_to_slot, alloc);
                    for (const auto& [pn, e] : v->edge_pending_props)
                        ensureSlotsInExpr(e, name_to_slot, alloc);
                    for (const auto& [pn, e] : v->end_pending_props)
                        ensureSlotsInExpr(e, name_to_slot, alloc);
                    for (const auto& [pid, e] : v->start_prop_filters)
                        ensureSlotsInExpr(e, name_to_slot, alloc);
                    for (const auto& [pid, e] : v->edge_prop_filters)
                        ensureSlotsInExpr(e, name_to_slot, alloc);
                    for (const auto& [pid, e] : v->end_prop_filters)
                        ensureSlotsInExpr(e, name_to_slot, alloc);
                    allocateSlotsInOp(v->child, name_to_slot, alloc);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>>) {
                if (v) {
                    for (const auto& [pid, e] : v->properties)
                        ensureSlotsInExpr(e, name_to_slot, alloc);
                    for (const auto& [pn, e] : v->pending_props)
                        ensureSlotsInExpr(e, name_to_slot, alloc);
                    allocateSlotsInOp(v->child, name_to_slot, alloc);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                if (v) {
                    for (const auto& [lid, props] : v->label_properties)
                        for (const auto& [pid, e] : props)
                            ensureSlotsInExpr(e, name_to_slot, alloc);
                    for (const auto& [pn, e] : v->pending_props)
                        ensureSlotsInExpr(e, name_to_slot, alloc);
                    if (v->child)
                        allocateSlotsInOp(*v->child, name_to_slot, alloc);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>>) {
                if (v) {
                    bool saved = g_alloc_inside_left_join;
                    g_alloc_inside_left_join = true;
                    allocateSlotsInOp(v->left, name_to_slot, alloc);
                    allocateSlotsInOp(v->right, name_to_slot, alloc);
                    g_alloc_inside_left_join = saved;
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSemiJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundUnionOp>>) {
                if (v) {
                    allocateSlotsInOp(v->left, name_to_slot, alloc);
                    allocateSlotsInOp(v->right, name_to_slot, alloc);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>) {
                if (v) {
                    allocateSlotsInOp(v->left, name_to_slot, alloc);
                    allocateSlotsInOp(v->right, name_to_slot, alloc);
                    // Output list columns: register each output slot under its
                    // internal name so downstream rewrites can resolve refs to
                    // the precomputed list column.
                    for (auto& out : v->outputs) {
                        if (out.slot_id != binder::INVALID_SLOT_ID && !out.name.empty())
                            name_to_slot[out.name] = out.slot_id;
                    }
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
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                if (!ptr)
                    return;
                std::string var = varNameFromObject(ptr->object);
                if (var.empty() || var == current_skip)
                    return;
                binder::SlotId canon = resolver.canonicalForName(var);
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
                    binder::SlotId canon = resolver.canonicalForName(var);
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
                        binder::SlotId canon = resolver.canonicalForName(var);
                        if (canon != binder::INVALID_SLOT_ID) {
                            reqs[canon].need_vertex_labels = true;
                            deferred_child = &ptr->args[0];
                        }
                    }
                } else if (fname == "type" && ptr->args.size() == 1) {
                    std::string var = reqVarIfPlan(varNameFromObject(ptr->args[0]));
                    if (!var.empty()) {
                        binder::SlotId canon = resolver.canonicalForName(var);
                        if (canon != binder::INVALID_SLOT_ID) {
                            reqs[canon].need_edge_type = true;
                            reqs[canon].need_whole_edge = true;
                        }
                    }
                } else if ((fname == "properties" || fname == "keys") && ptr->args.size() == 1) {
                    std::string var = reqVarIfPlan(varNameFromObject(ptr->args[0]));
                    if (!var.empty()) {
                        binder::SlotId canon = resolver.canonicalForName(var);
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
                        binder::SlotId canon = resolver.canonicalForName(var);
                        if (canon != binder::INVALID_SLOT_ID)
                            reqs[canon].need_whole_edge = true;
                    }
                } else if ((fname == "toInteger" || fname == "toFloat" || fname == "toBoolean" ||
                            fname == "toString") &&
                           ptr->args.size() == 1) {
                    std::string var = reqVarIfPlan(varNameFromObject(ptr->args[0]));
                    if (!var.empty()) {
                        binder::SlotId canon = resolver.canonicalForName(var);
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
                    binder::SlotId canon = resolver.canonicalForName(var);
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
                    binder::SlotId canon = resolver.canonicalForName(ptr.name);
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
    forEachSubExpr(expr, [&](const binder::BoundExpression& child) {
        if (deferred_child == &child)
            return;
        collectExprReqs(child, reqs, resolver, current_skip, label_defs);
    });
}

/// Walk the BoundLogicalOperator tree and accumulate requirements. Keyed by
/// canonical slot (variable refs canonicalized through resolver).
void collectOpReqs(const binder::BoundLogicalOperator& op, PlanRequirements& reqs, const SlotResolver& resolver,
                   const std::unordered_map<LabelId, LabelDef>* label_defs) {
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, binder::BoundScanOp> || std::is_same_v<T, binder::BoundLabelScanOp>) {
                if (!v.variable.empty()) {
                    binder::SlotId canon = resolver.canonicalForName(v.variable);
                    if (canon != binder::INVALID_SLOT_ID) {
                        for (const auto& [lid, pids] : v.label_prop_ids)
                            for (uint16_t pid : pids)
                                reqs[canon].vertex_props.emplace_back(lid, pid);
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>>) {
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
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                if (v) {
                    if (!v->edge_variable.empty() && !v->edge_prop_ids.empty() && !v->edge_label_ids.empty()) {
                        binder::SlotId canon = resolver.canonicalForName(v->edge_variable);
                        if (canon != binder::INVALID_SLOT_ID)
                            for (uint16_t pid : v->edge_prop_ids)
                                reqs[canon].edge_props.emplace_back(v->edge_label_ids[0], pid);
                    }
                    if (!v->dst_variable.empty()) {
                        binder::SlotId canon = resolver.canonicalForName(v->dst_variable);
                        if (canon != binder::INVALID_SLOT_ID) {
                            for (const auto& [lid, pids] : v->dst_label_prop_ids)
                                for (uint16_t pid : pids)
                                    reqs[canon].vertex_props.emplace_back(lid, pid);
                        }
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                if (v && !v->dst_variable.empty()) {
                    binder::SlotId canon = resolver.canonicalForName(v->dst_variable);
                    if (canon != binder::INVALID_SLOT_ID) {
                        for (const auto& [lid, pids] : v->dst_label_prop_ids)
                            for (uint16_t pid : pids)
                                reqs[canon].vertex_props.emplace_back(lid, pid);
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
                return;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>>) {
                if (v) {
                    for (const auto& item : v->items) {
                        if (!item.target_variable.empty()) {
                            binder::SlotId canon = resolver.canonicalForName(item.target_variable);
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
                        if (!item.target_variable.empty()) {
                            binder::SlotId canon = resolver.canonicalForName(item.target_variable);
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
                        } else if (!t.variable_name.empty()) {
                            binder::SlotId canon = resolver.canonicalForName(t.variable_name);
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
                    auto setWhole = [&](const std::string& var, bool is_edge) {
                        if (var.empty())
                            return;
                        binder::SlotId canon = resolver.canonicalForName(var);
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
                    setWhole(v->start_var, false);
                    if (v->has_relationship) {
                        setWhole(v->end_var, false);
                        setWhole(v->edge_var, true);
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

    forEachChild(op, [&](const auto& child) { collectOpReqs(child, reqs, resolver, label_defs); });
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
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, binder::BoundLabelScanOp> || std::is_same_v<T, binder::BoundScanOp>) {
                setKind(v.variable, binder::BoundTypeKind::VERTEX_REF);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                if (v) {
                    setKind(v->edge_variable, binder::BoundTypeKind::EDGE_KEY);
                    setKind(v->dst_variable, binder::BoundTypeKind::VERTEX_REF);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                if (v)
                    setKind(v->dst_variable, binder::BoundTypeKind::VERTEX_REF);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                if (v)
                    setKind(v->variable, binder::BoundTypeKind::VERTEX);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>>) {
                if (v)
                    setKind(v->variable, binder::BoundTypeKind::EDGE);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>>) {
                if (v) {
                    // Only set source type for variables this MERGE actually
                    // CREATES. Pre-bound variables keep their source type from
                    // the upstream operator (e.g. Scan → VERTEX_REF). Marking a
                    // pre-bound VERTEX_REF as VERTEX would suppress the
                    // ConstructVertex op in buildExtractionInfo.
                    if (!v->start_pre_bound)
                        setKind(v->start_var, binder::BoundTypeKind::VERTEX);
                    if (v->has_relationship)
                        setKind(v->edge_var, binder::BoundTypeKind::EDGE);
                    if (!v->end_pre_bound)
                        setKind(v->end_var, binder::BoundTypeKind::VERTEX);
                }
            }
            // Other ops don't introduce new variables; their children are visited below.
        },
        op);

    forEachChild(op, [&](const auto& child) { collectSourceTypesOp(child, types, resolver); });
}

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

    forEachChild(op, [&](auto& child) { rewriteOp(child, plans, resolver); });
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
    item.output_slot = source_slot;
    name_to_slot[alias_name] = source_slot;
    proj.items.push_back(std::move(item));
}

/// Check whether the immediate child of an operator is a fresh Expand
/// (re-)introducing `name`. Returns its planner slot or INVALID_SLOT_ID.
/// Only the direct child is checked — nested Expands belong to a different
/// scope and must not shadow the outer fresh binding (§6.2).
binder::SlotId findFreshExpandSlot(const binder::BoundLogicalOperator& op, const std::string& name) {
    binder::SlotId found = binder::INVALID_SLOT_ID;
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                if (v) {
                    if (v->dst_variable == name && v->planner_dst_slot_id != binder::INVALID_SLOT_ID)
                        found = v->planner_dst_slot_id;
                    if (v->edge_variable == name && v->planner_edge_slot_id != binder::INVALID_SLOT_ID)
                        found = v->planner_edge_slot_id;
                }
            }
        },
        op);
    return found;
}

/// Recursive helper for lowerAliasPassthrough. Walks the tree and mutates
/// each Project containing alias items.
void lowerAliasPassthroughOp(binder::BoundLogicalOperator& op, const PEPlans& plans, NameSlotMap& name_to_slot,
                             AliasSlotMap& alias_map, binder::SlotAllocator& alloc) {
    // lowerAliasPassthrough both reads (canonical lookup) and writes
    // (allocate fresh alias slots, register name→slot). Construct a local
    // SlotResolver over the maps for read paths; write paths continue to
    // mutate the maps directly.
    SlotResolver resolver(name_to_slot, alias_map);
    std::visit(
        [&](auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                if (!v)
                    return;
                // Compute the output slot for each original item, and append
                // flat-derived passthrough columns for forwarded variables.
                //
                // items[i].output_slot must equal the slot the item's
                // *rewritten* expression will produce, so the Project's
                // physical layout is consistent with the data it emits:
                //   - forward (item.expr is a bare variable/column ref X):
                //     rewrite will promote X to its object slot when whole-object
                //     demand was raised, else leave it at the source slot. We
                //     mirror that choice here so downstream refs (covering
                //     X.name, RETURN X) resolve against the right column.
                //   - derived (computed expr / property alias): the output slot
                //     is the binder's alias slot; the column holds the computed
                //     value under that fresh slot.
                //
                // A "forward" is a bare BoundVariableRef OR BoundColumnRef — the
                // binder emits `WITH n` as a BoundColumnRef and `WITH n AS m` as
                // a BoundVariableRef, so both must be recognised. We also carry
                // the ref's static type: PEPlan-based promotion / flat-append
                // only applies when the forwarded column is a graph entity.
                // When a projection alias SHADOWS a graph variable with a scalar
                // (`WITH a.name AS a`), the binder reuses the variable's slot,
                // so the slot has a stale PEPlan; the type guard prevents us
                // from wrongly re-materialising the old node's columns.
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
                size_t original_count = v->items.size();
                for (size_t i = 0; i < original_count; ++i) {
                    auto [fwd, fwd_kind] = forwardRef(v->items[i].expr);
                    if (!fwd.empty()) {
                        // When a direct child Expand reintroduces `fwd`,
                        // use its planner slot. Otherwise prefer the
                        // per-item input_slot captured during allocation,
                        // falling back to name-based lookup (§6.2).
                        binder::SlotId fresh_expand = findFreshExpandSlot(v->child, fwd);
                        binder::SlotId canon;
                        if (fresh_expand != binder::INVALID_SLOT_ID)
                            canon = resolver.canonicalOf(fresh_expand);
                        else if (v->items[i].input_slot != binder::INVALID_SLOT_ID)
                            canon = resolver.canonicalOf(v->items[i].input_slot);
                        else
                            canon = resolver.canonicalForName(fwd);
                        const PEPlan* pi = nullptr;
                        if (isGraphKind(fwd_kind) && canon != binder::INVALID_SLOT_ID) {
                            auto it = plans.find(canon);
                            if (it != plans.end())
                                pi = &it->second;
                        }
                        binder::SlotId out_slot;
                        if (pi && pi->object_slot_id != binder::INVALID_SLOT_ID) {
                            out_slot = pi->object_slot_id;
                        } else if (pi) {
                            out_slot = canon;
                        } else {
                            binder::SlotId alias_own = v->items[i].alias_slot;
                            out_slot = alias_own != binder::INVALID_SLOT_ID ? alias_own : canon;
                        }
                        v->items[i].output_slot = out_slot;
                        // When canon came from a fresh Expand, also rewrite
                        // the BoundExpression's slot_id so rewriteExpr
                        // finds the correct PEPlan via planForSlot (§6.2).
                        if (fresh_expand != binder::INVALID_SLOT_ID) {
                            if (auto* bcr = std::get_if<binder::BoundColumnRef>(&v->items[i].expr))
                                bcr->slot_id = fresh_expand;
                            else if (auto* bvr = std::get_if<binder::BoundVariableRef>(&v->items[i].expr))
                                v->items[i].expr = binder::BoundColumnRef{0, bvr->type, bvr->name, fresh_expand};
                        }
                        continue;
                    }
                    // Derived column: keep the binder's alias slot.
                    binder::SlotId alias_slot = v->items[i].alias_slot;
                    if (alias_slot == binder::INVALID_SLOT_ID) {
                        alias_slot = alloc.next();
                        if (!v->items[i].alias.empty())
                            name_to_slot[v->items[i].alias] = alias_slot;
                    }
                    v->items[i].output_slot = alias_slot;
                }

                // Append flat-derived passthrough columns for forwarded
                // variables (props / labels / type). Only the FLAT case needs
                // this: when a whole-object column exists, downstream covering
                // reads properties out of the object slot (already carried by
                // the forward item's output slot), so no flat columns exist.
                // appendAliasPassthroughItem sets item.output_slot directly.
                for (size_t i = 0; i < original_count; ++i) {
                    auto [fwd, fwd_kind] = forwardRef(v->items[i].expr);
                    if (fwd.empty() || !isGraphKind(fwd_kind))
                        continue;
                    binder::SlotId fresh_expand = findFreshExpandSlot(v->child, fwd);
                    binder::SlotId canon;
                    if (fresh_expand != binder::INVALID_SLOT_ID)
                        canon = resolver.canonicalOf(fresh_expand);
                    else if (v->items[i].input_slot != binder::INVALID_SLOT_ID)
                        canon = resolver.canonicalOf(v->items[i].input_slot);
                    else
                        canon = resolver.canonicalForName(fwd);
                    if (canon == binder::INVALID_SLOT_ID)
                        continue;
                    auto it = plans.find(canon);
                    if (it == plans.end())
                        continue;
                    const PEPlan& pi = it->second;
                    if (pi.object_slot_id != binder::INVALID_SLOT_ID)
                        continue; // covering — flat slots don't exist
                    const std::string tag = v->items[i].alias.empty() ? fwd : v->items[i].alias;
                    for (size_t j = 0; j < pi.prop_order.size(); ++j) {
                        binder::SlotId pslot = pi.prop_slot_ids[j];
                        appendAliasPassthroughItem(*v,
                                                   "__fwd_" + tag + "_v_" + std::to_string(pi.prop_order[j].first) +
                                                       "_" + std::to_string(pi.prop_order[j].second),
                                                   pslot, binder::BoundType::Any(), name_to_slot);
                    }
                    for (size_t j = 0; j < pi.edge_prop_order.size(); ++j) {
                        binder::SlotId pslot = pi.edge_prop_slot_ids[j];
                        appendAliasPassthroughItem(*v,
                                                   "__fwd_" + tag + "_e_" +
                                                       std::to_string(pi.edge_prop_order[j].first) + "_" +
                                                       std::to_string(pi.edge_prop_order[j].second),
                                                   pslot, binder::BoundType::Any(), name_to_slot);
                    }
                    // Multi-candidate properties are emitted as one coalesced
                    // flat column. That column must be forwarded too, or a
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
            // contain Projects) are visited below. Leaves (Scan / LabelScan /
            // Singleton / CorrelatedSource) have no children.
        },
        op);

    forEachChild(op, [&](auto& child) { lowerAliasPassthroughOp(child, plans, name_to_slot, alias_map, alloc); });
}

void collectAliasSlotMapOp(const binder::BoundLogicalOperator& op, AliasSlotMap& alias_map,
                           const NameSlotMap& name_to_slot) {
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                if (v) {
                    for (const auto& item : v->items) {
                        // A rename `X AS Y` may be bound as either a
                        // BoundVariableRef (fresh alias) or a BoundColumnRef
                        // (forward of an existing column). Both establish an
                        // alias slot → source slot mapping.
                        std::string src_name = forwardRefName(item.expr);
                        if (src_name.empty() || item.alias.empty() || item.alias == src_name)
                            continue;
                        // Read the per-item input_slot / alias_slot captured by
                        // allocateSlotsInOp rather than consulting the global
                        // name_to_slot. The global map reflects the outermost
                        // scope's state and would form cycles (§13.12.1).
                        if (item.input_slot == binder::INVALID_SLOT_ID || item.alias_slot == binder::INVALID_SLOT_ID)
                            continue;
                        alias_map.emplace(item.alias_slot, item.input_slot);
                    }
                    collectAliasSlotMapOp(v->child, alias_map, name_to_slot);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundPathBuildOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundPathCountOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSkipOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundLimitOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundDistinctOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundRemoveOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>>) {
                if (v)
                    collectAliasSlotMapOp(v->child, alias_map, name_to_slot);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                if (v && v->child)
                    collectAliasSlotMapOp(*v->child, alias_map, name_to_slot);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>>) {
                if (v) {
                    collectAliasSlotMapOp(v->child, alias_map, name_to_slot);
                    collectAliasSlotMapOp(v->body, alias_map, name_to_slot);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSemiJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundUnionOp>>) {
                if (v) {
                    collectAliasSlotMapOp(v->left, alias_map, name_to_slot);
                    collectAliasSlotMapOp(v->right, alias_map, name_to_slot);
                }
            }
        },
        op);
}

} // namespace

NameSlotMap buildFreshExpandMap(const binder::BoundLogicalOperator& root) {
    NameSlotMap fresh;
    auto walk = [&](auto& self, const binder::BoundLogicalOperator& op) -> void {
        std::visit(
            [&](const auto& v) {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>> ||
                              std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                    if (v) {
                        if (v->planner_edge_slot_id != binder::INVALID_SLOT_ID)
                            fresh[v->edge_variable] = v->planner_edge_slot_id;
                        if (v->planner_dst_slot_id != binder::INVALID_SLOT_ID)
                            fresh[v->dst_variable] = v->planner_dst_slot_id;
                    }
                }
                forEachChild(op, [&](const auto& child) { self(self, child); });
            },
            op);
    };
    walk(walk, root);
    return fresh;
}

void allocateAllSlots(const binder::BoundLogicalOperator& root, NameSlotMap& name_to_slot,
                      binder::SlotAllocator& alloc) {
    g_alloc_inside_left_join = false;
    allocateSlotsInOp(root, name_to_slot, alloc);
}

AliasSlotMap collectAliasSlotMap(const binder::BoundLogicalOperator& root, const NameSlotMap& name_to_slot) {
    AliasSlotMap alias_map;
    collectAliasSlotMapOp(root, alias_map, name_to_slot);
    return alias_map;
}

binder::SlotId getCanonicalSlot(const AliasSlotMap& alias_map, binder::SlotId slot) {
    if (slot == binder::INVALID_SLOT_ID)
        return slot;
    binder::SlotId cur = slot;
    for (size_t hop = 0; hop < 64; ++hop) {
        auto it = alias_map.find(cur);
        if (it == alias_map.end())
            return cur;
        cur = it->second;
        if (cur == slot) // cycle — defensive; should not happen
            return slot;
    }
    return cur;
}

namespace {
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
                                         const NameSlotMap* fresh_expands,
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
    // When a name was reintroduced by a descendant Expand after WITH
    // aliasing, canonicalForName follows the alias chain to a different
    // slot. The fresh binding must have its own PEPlan so RETURN-level
    // consumers get a Construct column from the correct source (§6.2).
    if (fresh_expands) {
        for (const auto& [name, slot] : *fresh_expands) {
            binder::SlotId canon = resolver.canonicalForName(name);
            if (canon != binder::INVALID_SLOT_ID && canon != slot) {
                auto it = reqs.find(canon);
                if (it != reqs.end() && !it->second.empty())
                    reqs[slot] = it->second;
            }
        }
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

SourceTypes collectSourceTypes(const binder::BoundLogicalOperator& root, const SlotResolver& resolver,
                               const NameSlotMap* fresh_expands) {
    SourceTypes types;
    collectSourceTypesOp(root, types, resolver);
    if (fresh_expands) {
        for (const auto& [name, slot] : *fresh_expands) {
            binder::SlotId canon = resolver.canonicalForName(name);
            if (canon != binder::INVALID_SLOT_ID && canon != slot) {
                auto it = types.find(canon);
                if (it != types.end())
                    types[slot] = it->second;
            }
        }
    }
    return types;
}

PEPlans buildExtractionInfo(const PlanRequirements& reqs, const SourceTypes& source_types, const SlotResolver& resolver,
                            binder::SlotAllocator& alloc) {
    (void)resolver; // currently unused; reserved for future diagnostic / name lookups
    PEPlans plans;
    for (const auto& [slot, r] : reqs) {
        if (r.empty())
            continue;

        PEPlan pi;
        pi.source_slot_id = slot;
        // Created/Merged entities already arrive as VertexValue/EdgeValue; a
        // labels/type column is only needed for topology sources that would
        // otherwise have to construct the object. In particular, CREATE nodes
        // never get a ProjectionExtract above them, so allocating a labels slot
        // here would rewrite labels(n) to a column that does not exist.
        auto source_type_it = source_types.find(slot);
        const bool source_already_object =
            source_type_it != source_types.end() && (source_type_it->second == binder::BoundTypeKind::VERTEX ||
                                                     source_type_it->second == binder::BoundTypeKind::EDGE);

        if (r.need_whole_vertex || r.need_whole_edge) {
            if (source_already_object) {
                pi.object_slot_id = pi.source_slot_id;
            } else {
                pi.object_slot_id = alloc.nextInternal();
            }
            // A whole-vertex Construct column must carry every property of the
            // entity (RETURN n, path elements, dynamic property access). The
            // precise property list in r.vertex_props is only for flat
            // per-label loads / coalesced property columns, not for limiting
            // full vertex construction.
            plans[slot] = std::move(pi);
            continue;
        }

        pi.prop_order = r.vertex_props;
        pi.prop_slot_ids.reserve(pi.prop_order.size());
        pi.prop_strong.reserve(pi.prop_order.size());
        pi.prop_declared_count.reserve(pi.prop_order.size());
        for (size_t i = 0; i < pi.prop_order.size(); ++i) {
            pi.prop_slot_ids.push_back(alloc.nextInternal());
            auto it = r.prop_strong.find(pi.prop_order[i]);
            pi.prop_strong.push_back(it != r.prop_strong.end() && it->second);
            auto cit = r.prop_declared_count.find(pi.prop_order[i]);
            pi.prop_declared_count.push_back(cit != r.prop_declared_count.end() ? cit->second : 0);
        }

        pi.edge_prop_order = r.edge_props;
        pi.edge_prop_slot_ids.reserve(pi.edge_prop_order.size());
        for (size_t i = 0; i < pi.edge_prop_order.size(); ++i)
            pi.edge_prop_slot_ids.push_back(alloc.nextInternal());

        for (const auto& [prop, candidates] : r.coalesce_vertex_props) {
            PEPlan::CoalesceVertex co;
            co.candidates = candidates;
            co.slot_id = alloc.nextInternal();
            co.type = binder::BoundType::Any();
            pi.coalesce_vertices[prop] = std::move(co);
        }

        if (r.need_vertex_labels && !source_already_object)
            pi.labels_slot_id = alloc.nextInternal();
        if (r.need_edge_type)
            pi.type_slot_id = alloc.nextInternal();

        plans[slot] = std::move(pi);
    }
    return plans;
}

namespace {

/// True when `slot` is one of the PE columns the extraction plan emits.
bool isPEOutputSlot(const PEPlans& plans, binder::SlotId slot) {
    if (slot == binder::INVALID_SLOT_ID)
        return false;
    for (const auto& [canon, plan] : plans) {
        (void)canon;
        if (plan.object_slot_id == slot || plan.labels_slot_id == slot || plan.type_slot_id == slot)
            return true;
        for (binder::SlotId s : plan.prop_slot_ids)
            if (s == slot)
                return true;
        for (binder::SlotId s : plan.edge_prop_slot_ids)
            if (s == slot)
                return true;
        for (const auto& [name, co] : plan.coalesce_vertices) {
            (void)name;
            if (co.slot_id == slot)
                return true;
        }
    }
    return false;
}

/// True when a Project/Aggregate item forwards a whole graph entity. A filter
/// boundary cannot cross such an alias: the Project outputs the (renamed) source
/// slot, while a deferred Construct column is re-appended under the original slot
/// and the alias would read NULL.
bool boundaryForwardsWholeEntity(const binder::BoundExpression& expr) {
    if (const auto* vr = std::get_if<binder::BoundVariableRef>(&expr))
        return vr->type.kind == binder::BoundTypeKind::VERTEX || vr->type.kind == binder::BoundTypeKind::EDGE;
    if (const auto* cr = std::get_if<binder::BoundColumnRef>(&expr))
        return cr->type.kind == binder::BoundTypeKind::VERTEX || cr->type.kind == binder::BoundTypeKind::EDGE;
    return false;
}

std::unordered_set<binder::SlotId> allPEOutputSlots(const PEPlans& plans) {
    std::unordered_set<binder::SlotId> out;
    auto add = [&](binder::SlotId s) {
        if (s != binder::INVALID_SLOT_ID)
            out.insert(s);
    };
    for (const auto& [canon, plan] : plans) {
        (void)canon;
        add(plan.object_slot_id);
        add(plan.labels_slot_id);
        add(plan.type_slot_id);
        for (binder::SlotId s : plan.prop_slot_ids)
            add(s);
        for (binder::SlotId s : plan.edge_prop_slot_ids)
            add(s);
        for (const auto& [name, co] : plan.coalesce_vertices) {
            (void)name;
            add(co.slot_id);
        }
    }
    return out;
}

/// Columns a Filter may defer: PE columns that neither the predicate nor any
/// operator below reads, and that no enclosing boundary already defers.
std::unordered_set<binder::SlotId> computeFilterDeferral(const PEPlans& plans, const SlotResolver& resolver,
                                                         const binder::BoundFilterOp& filter,
                                                         const std::unordered_set<binder::SlotId>& inherited) {
    std::unordered_set<binder::SlotId> candidates = allPEOutputSlots(plans);
    if (candidates.empty())
        return {};
    auto same_binding = [&](binder::SlotId a, binder::SlotId b) {
        if (a == b)
            return true;
        if (a == binder::INVALID_SLOT_ID || b == binder::INVALID_SLOT_ID)
            return false;
        const auto ca = resolver.canonicalOf(a);
        const auto cb = resolver.canonicalOf(b);
        return (ca != binder::INVALID_SLOT_ID && ca == b) || (cb != binder::INVALID_SLOT_ID && cb == a) ||
               (ca != binder::INVALID_SLOT_ID && ca == cb);
    };
    std::unordered_set<binder::SlotId> predicate_slots;
    collectExprSlots(filter.predicate, predicate_slots);
    std::unordered_set<binder::SlotId> used_below;
    bool has_write = false;
    collectOpSlots(filter.child, used_below, has_write);
    if (has_write)
        return {};
    for (auto it = candidates.begin(); it != candidates.end();) {
        bool keep = true;
        for (binder::SlotId s : predicate_slots) {
            if (same_binding(*it, s)) {
                keep = false;
                break;
            }
        }
        if (keep) {
            for (binder::SlotId s : used_below) {
                if (same_binding(*it, s)) {
                    keep = false;
                    break;
                }
            }
        }
        if (keep) {
            for (binder::SlotId s : inherited) {
                if (same_binding(*it, s)) {
                    keep = false;
                    break;
                }
            }
        }
        if (keep)
            ++it;
        else
            it = candidates.erase(it);
    }
    return candidates;
}

void walkMaterializationBoundaries(const binder::BoundLogicalOperator& node, const PEPlans& plans,
                                   const SlotResolver& resolver, SplitPEPlans& split, bool pc_statement,
                                   const std::unordered_set<binder::SlotId>& inherited, bool suppress_filter) {
    // LIMIT boundary: Limit(Project(...)) -> Project on top of a late-materialised LIMIT.
    if (const auto* limit = std::get_if<std::unique_ptr<binder::BoundLimitOp>>(&node); limit && *limit) {
        const auto* project = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&(*limit)->child);
        if (project != nullptr && *project && !planHasWriteOperator((*project)->child)) {
            const auto demand = analyzePropertyDemand(**project, (*project)->child);
            std::unordered_set<binder::SlotId> deferred;
            for (binder::SlotId slot : demand.output_only) {
                if (isPEOutputSlot(plans, slot))
                    deferred.insert(slot);
            }
            if (!deferred.empty()) {
                split.limit_deferrals[limit->get()] = deferred;
                // The LIMIT boundary replaces the inherited set for its child:
                // surviving rows materialise these columns above the LIMIT.
                walkMaterializationBoundaries((*project)->child, plans, resolver, split, pc_statement, deferred,
                                              suppress_filter);
                return;
            }
        }
    }
    // FILTER boundary.
    if (const auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&node); filter && *filter) {
        if (!pc_statement && !suppress_filter) {
            auto deferred = computeFilterDeferral(plans, resolver, **filter, inherited);
            if (!deferred.empty()) {
                split.filter_deferrals[filter->get()] = deferred;
                auto combined = inherited;
                combined.insert(deferred.begin(), deferred.end());
                walkMaterializationBoundaries((*filter)->child, plans, resolver, split, pc_statement, combined,
                                              suppress_filter);
                return;
            }
        }
    }
    // A Project/Aggregate that forwards a whole entity suppresses the boundary
    // for the Filter directly below it (the alias would read the deferred slot).
    if (const auto* project = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&node); project && *project) {
        bool forwards = false;
        for (const auto& item : (*project)->items)
            forwards = forwards || boundaryForwardsWholeEntity(item.expr);
        const bool child_is_filter = std::holds_alternative<std::unique_ptr<binder::BoundFilterOp>>((*project)->child);
        walkMaterializationBoundaries((*project)->child, plans, resolver, split, pc_statement, inherited,
                                      forwards && child_is_filter);
        return;
    }
    if (const auto* agg = std::get_if<std::unique_ptr<binder::BoundAggregateOp>>(&node); agg && *agg) {
        bool forwards = false;
        for (const auto& key : (*agg)->group_keys)
            forwards = forwards || boundaryForwardsWholeEntity(key);
        const bool child_is_filter = std::holds_alternative<std::unique_ptr<binder::BoundFilterOp>>((*agg)->child);
        walkMaterializationBoundaries((*agg)->child, plans, resolver, split, pc_statement, inherited,
                                      forwards && child_is_filter);
        return;
    }
    // The right side of a correlated join/apply is planned with its own demand
    // model in lowering (`ctx.deferred_slots` is reset), so an outer boundary's
    // deferral set must not leak into it here either.
    if (const auto* semi = std::get_if<std::unique_ptr<binder::BoundSemiJoinOp>>(&node); semi && *semi) {
        walkMaterializationBoundaries((*semi)->left, plans, resolver, split, pc_statement, inherited, suppress_filter);
        walkMaterializationBoundaries((*semi)->right, plans, resolver, split, pc_statement, {}, suppress_filter);
        return;
    }
    if (const auto* left = std::get_if<std::unique_ptr<binder::BoundLeftJoinOp>>(&node); left && *left) {
        walkMaterializationBoundaries((*left)->left, plans, resolver, split, pc_statement, inherited, suppress_filter);
        walkMaterializationBoundaries((*left)->right, plans, resolver, split, pc_statement, {}, suppress_filter);
        return;
    }
    if (const auto* apply = std::get_if<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(&node);
        apply && *apply) {
        walkMaterializationBoundaries((*apply)->left, plans, resolver, split, pc_statement, inherited, suppress_filter);
        walkMaterializationBoundaries((*apply)->right, plans, resolver, split, pc_statement, {}, suppress_filter);
        return;
    }
    forEachLogicalChild(node, [&](const binder::BoundLogicalOperator& child) {
        walkMaterializationBoundaries(child, plans, resolver, split, pc_statement, inherited, suppress_filter);
    });
}

} // namespace

void computeMaterializationBoundaries(const binder::BoundLogicalOperator& root, const PEPlans& plans,
                                      const SlotResolver& resolver, SplitPEPlans& split) {
    const bool pc_statement = planContainsPatternComprehension(root);
    walkMaterializationBoundaries(root, plans, resolver, split, pc_statement, {}, false);
}

SplitPEPlans buildExtractionPlans(const PlanRequirements& reqs, const SourceTypes& source_types,
                                  const SlotResolver& resolver, const PropertyDemand& demand,
                                  binder::SlotAllocator& alloc) {
    auto all = buildExtractionInfo(reqs, source_types, resolver, alloc);
    auto split = splitPEPlans(all, demand, {});
    split.all = std::move(all);
    return split;
}

void lowerAliasPassthrough(binder::BoundLogicalOperator& root, const PEPlans& plans, NameSlotMap& name_to_slot,
                           AliasSlotMap& alias_map, binder::SlotAllocator& alloc) {
    lowerAliasPassthroughOp(root, plans, name_to_slot, alias_map, alloc);
}

bool rewriteExpression(binder::BoundExpression& expr, const PEPlans& plans, const SlotResolver& resolver) {
    return rewriteExpr(expr, plans, resolver);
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
    forEachChild(op, [&](auto& child) { lowerEdgeUniquenessRefs(child, var_slots); });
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
    forEachChild(op, [&](auto& child) { lowerPredicateRefs(child, var_slots); });
}

void lowerColumnIndices(binder::BoundLogicalOperator& op, const PEPlans& plans, const SlotResolver& resolver) {
    rewriteOp(op, plans, resolver);
}

} // namespace optimizer
} // namespace eugraph

namespace eugraph {
namespace optimizer {

SplitPEPlans splitPEPlans(const PEPlans& plans, const PropertyDemand& demand, const AliasSlotMap& alias_map) {
    SplitPEPlans split;
    for (const auto& [canon, plan] : plans) {
        auto is_deferred = [&](binder::SlotId slot) {
            if (slot == binder::INVALID_SLOT_ID)
                return false;
            if (demand.output_only.contains(slot))
                return true;
            const auto canonical = getCanonicalSlot(alias_map, slot);
            return canonical != binder::INVALID_SLOT_ID && demand.output_only.contains(canonical);
        };

        PEPlan pre = plan;
        pre.prop_order.clear();
        pre.prop_slot_ids.clear();
        pre.prop_strong.clear();
        pre.prop_declared_count.clear();
        for (size_t i = 0; i < plan.prop_slot_ids.size(); ++i) {
            if (is_deferred(plan.prop_slot_ids[i]))
                continue;
            pre.prop_order.push_back(plan.prop_order[i]);
            pre.prop_slot_ids.push_back(plan.prop_slot_ids[i]);
            pre.prop_strong.push_back(i < plan.prop_strong.size() ? plan.prop_strong[i] : false);
            pre.prop_declared_count.push_back(i < plan.prop_declared_count.size() ? plan.prop_declared_count[i] : 0);
        }
        pre.edge_prop_order.clear();
        pre.edge_prop_slot_ids.clear();
        for (size_t i = 0; i < plan.edge_prop_slot_ids.size(); ++i) {
            if (is_deferred(plan.edge_prop_slot_ids[i]))
                continue;
            pre.edge_prop_order.push_back(plan.edge_prop_order[i]);
            pre.edge_prop_slot_ids.push_back(plan.edge_prop_slot_ids[i]);
        }
        for (auto it = pre.coalesce_vertices.begin(); it != pre.coalesce_vertices.end();) {
            if (is_deferred(it->second.slot_id))
                it = pre.coalesce_vertices.erase(it);
            else
                ++it;
        }
        if (is_deferred(pre.object_slot_id))
            pre.object_slot_id = binder::INVALID_SLOT_ID;
        if (is_deferred(pre.labels_slot_id))
            pre.labels_slot_id = binder::INVALID_SLOT_ID;
        if (is_deferred(pre.type_slot_id))
            pre.type_slot_id = binder::INVALID_SLOT_ID;

        PEPlan deferred = plan;
        deferred.prop_order.clear();
        deferred.prop_slot_ids.clear();
        for (size_t i = 0; i < plan.prop_slot_ids.size(); ++i) {
            if (!is_deferred(plan.prop_slot_ids[i]))
                continue;
            deferred.prop_order.push_back(plan.prop_order[i]);
            deferred.prop_slot_ids.push_back(plan.prop_slot_ids[i]);
        }
        deferred.edge_prop_order.clear();
        deferred.edge_prop_slot_ids.clear();
        for (size_t i = 0; i < plan.edge_prop_slot_ids.size(); ++i) {
            if (!is_deferred(plan.edge_prop_slot_ids[i]))
                continue;
            deferred.edge_prop_order.push_back(plan.edge_prop_order[i]);
            deferred.edge_prop_slot_ids.push_back(plan.edge_prop_slot_ids[i]);
        }
        for (auto it = deferred.coalesce_vertices.begin(); it != deferred.coalesce_vertices.end();) {
            if (!is_deferred(it->second.slot_id))
                it = deferred.coalesce_vertices.erase(it);
            else
                ++it;
        }
        if (!is_deferred(deferred.object_slot_id))
            deferred.object_slot_id = binder::INVALID_SLOT_ID;
        if (!is_deferred(deferred.labels_slot_id))
            deferred.labels_slot_id = binder::INVALID_SLOT_ID;
        if (!is_deferred(deferred.type_slot_id))
            deferred.type_slot_id = binder::INVALID_SLOT_ID;

        if (!pre.prop_slot_ids.empty() || !pre.edge_prop_slot_ids.empty() || !pre.coalesce_vertices.empty() ||
            pre.object_slot_id != binder::INVALID_SLOT_ID || pre.labels_slot_id != binder::INVALID_SLOT_ID ||
            pre.type_slot_id != binder::INVALID_SLOT_ID)
            split.pre_limit.emplace(canon, std::move(pre));
        if (!deferred.prop_slot_ids.empty() || !deferred.edge_prop_slot_ids.empty() ||
            !deferred.coalesce_vertices.empty() || deferred.object_slot_id != binder::INVALID_SLOT_ID ||
            deferred.labels_slot_id != binder::INVALID_SLOT_ID || deferred.type_slot_id != binder::INVALID_SLOT_ID)
            split.deferred.emplace(canon, std::move(deferred));
    }
    return split;
}

} // namespace optimizer
} // namespace eugraph
