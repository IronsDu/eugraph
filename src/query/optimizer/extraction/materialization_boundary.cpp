#include "query/optimizer/extraction/materialization_boundary.hpp"
#include "common/config/env_vars.hpp"
#include "query/optimizer/analysis/expression_slots.hpp"
#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/optimizer/analysis/plan_refs.hpp"
#include "query/optimizer/analysis/property_demand.hpp"
#include "query/optimizer/analysis/slot_refs.hpp"
#include <cstdlib>
#include <optional>
#include <spdlog/spdlog.h>
#include <unordered_set>

namespace eugraph {
namespace optimizer {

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

/// True when `slot` is an object/labels/type PE column. Aggregate deferral
/// only moves flat property/coalesce columns; representation columns must stay
/// with the group key that produces them.
bool isObjectPEOutputSlot(const PEPlans& plans, binder::SlotId slot) {
    if (slot == binder::INVALID_SLOT_ID)
        return false;
    for (const auto& [canon, plan] : plans) {
        (void)canon;
        if (plan.object_slot_id == slot || plan.labels_slot_id == slot || plan.type_slot_id == slot)
            return true;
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

/// True when two slots denote the same binding after alias canonicalisation.
bool sameBinding(const SlotResolver& resolver, binder::SlotId a, binder::SlotId b) {
    if (a == b)
        return true;
    if (a == binder::INVALID_SLOT_ID || b == binder::INVALID_SLOT_ID)
        return false;
    const auto ca = resolver.canonicalOf(a);
    const auto cb = resolver.canonicalOf(b);
    return (ca != binder::INVALID_SLOT_ID && ca == b) || (cb != binder::INVALID_SLOT_ID && cb == a) ||
           (ca != binder::INVALID_SLOT_ID && ca == cb);
}

/// Canonical source binding that feeds a PE output column.
binder::SlotId peSourceBinding(const PEPlans& plans, binder::SlotId out) {
    for (const auto& [canon, plan] : plans) {
        if (plan.object_slot_id == out || plan.labels_slot_id == out || plan.type_slot_id == out)
            return canon;
        for (binder::SlotId s : plan.prop_slot_ids)
            if (s == out)
                return canon;
        for (binder::SlotId s : plan.edge_prop_slot_ids)
            if (s == out)
                return canon;
        for (const auto& [name, co] : plan.coalesce_vertices) {
            (void)name;
            if (co.slot_id == out)
                return canon;
        }
    }
    return binder::INVALID_SLOT_ID;
}

/// Bindings the subtree introduces (as opposed to bindings injected from an
/// outer scope). Used to keep a Filter from "deferring" a PE column whose
/// source binding does not exist below it: such a column has no
/// rematerialisation point in this subtree, so it would silently disappear.
void collectIntroducedSlots(const binder::BoundLogicalOperator& op, std::unordered_set<binder::SlotId>& out) {
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            auto add = [&](binder::SlotId s) {
                if (s != binder::INVALID_SLOT_ID)
                    out.insert(s);
            };
            if constexpr (std::is_same_v<T, binder::BoundScanOp> || std::is_same_v<T, binder::BoundLabelScanOp>) {
                add(v.slot_id);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                if (v) {
                    add(v->dst_slot_id);
                    add(v->edge_slot_id);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                if (v) {
                    add(v->dst_slot_id);
                    add(v->edge_slot_id);
                    add(v->path_slot_id);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>>) {
                if (v)
                    add(v->variable_slot_id);
            } else if constexpr (std::is_same_v<T, binder::BoundCorrelatedSourceOp>) {
                for (auto s : v.slot_ids)
                    add(s);
            }
        },
        op);
    forEachLogicalChild(op, [&](const binder::BoundLogicalOperator& child) { collectIntroducedSlots(child, out); });
}

/// Columns a Filter may defer: PE columns that neither the predicate nor any
/// operator below reads, and that no enclosing boundary already defers.
std::unordered_set<binder::SlotId> computeFilterDeferral(const PEPlans& plans, const SlotResolver& resolver,
                                                         const binder::BoundFilterOp& filter,
                                                         const std::unordered_set<binder::SlotId>& inherited) {
    std::unordered_set<binder::SlotId> candidates = allPEOutputSlots(plans);
    if (candidates.empty())
        return {};
    std::unordered_set<binder::SlotId> predicate_slots;
    collectExprSlots(filter.predicate, predicate_slots);
    std::unordered_set<binder::SlotId> used_below;
    bool has_write = false;
    collectOpSlots(filter.child, used_below, has_write);
    if (has_write)
        return {};
    // Which binding feeds a PE output column. A Filter may only defer a column
    // whose source is produced (or referenced) in the subtree it guards: PE
    // plans are global, so without this a Filter in one correlated sub-plan can
    // "defer" a sibling sub-plan's column. That column is skipped at its real
    // materialisation point and the boundary here has no way to re-emit it
    // (the source binding is not in this subtree), leaving it absent.
    auto sourceBindingOf = [&](binder::SlotId out) -> binder::SlotId { return peSourceBinding(plans, out); };
    auto inSet = [&](const std::unordered_set<binder::SlotId>& set, binder::SlotId binding) {
        if (binding == binder::INVALID_SLOT_ID)
            return false;
        for (binder::SlotId s : set) {
            if (sameBinding(resolver, s, binding))
                return true;
        }
        return false;
    };
    std::unordered_set<binder::SlotId> introduced_below;
    collectIntroducedSlots(filter.child, introduced_below);
    const bool has_producers = !introduced_below.empty();
    for (auto it = candidates.begin(); it != candidates.end();) {
        const binder::SlotId source = sourceBindingOf(*it);
        if (has_producers && !inSet(introduced_below, source) && !inSet(used_below, source)) {
            it = candidates.erase(it);
            continue;
        }
        bool keep = true;
        for (binder::SlotId s : predicate_slots) {
            if (sameBinding(resolver, *it, s)) {
                keep = false;
                break;
            }
        }
        if (keep) {
            for (binder::SlotId s : used_below) {
                if (sameBinding(resolver, *it, s)) {
                    keep = false;
                    break;
                }
            }
        }
        if (keep) {
            for (binder::SlotId s : inherited) {
                if (sameBinding(resolver, *it, s)) {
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

/// Columns an Aggregate may push above itself: flat properties of a group-key
/// binding that neither the group keys nor the aggregate arguments read.
/// The Aggregate emits one row per group, so loading these below it would pay
/// one property read per input row (c5: forum.id on 525k memberships vs 72k
/// groups).
std::unordered_set<binder::SlotId> computeAggregateDeferral(const PEPlans& plans, const SlotResolver& resolver,
                                                            const binder::BoundAggregateOp& agg,
                                                            const std::unordered_set<binder::SlotId>& inherited) {
    std::unordered_set<binder::SlotId> candidates = allPEOutputSlots(plans);
    if (candidates.empty())
        return {};
    for (auto it = candidates.begin(); it != candidates.end();) {
        if (isObjectPEOutputSlot(plans, *it))
            it = candidates.erase(it);
        else
            ++it;
    }
    if (candidates.empty())
        return {};

    // Bindings the Aggregate groups by. Only a group key survives the
    // Aggregate, so only its properties can be re-materialised above it.
    std::unordered_set<binder::SlotId> group_bindings;
    std::unordered_set<binder::SlotId> used_by_aggregate;
    auto groupSlotOf = [&](const binder::BoundExpression& key) -> binder::SlotId {
        if (const auto* cr = std::get_if<binder::BoundColumnRef>(&key))
            return cr->slot_id == binder::INVALID_SLOT_ID ? binder::INVALID_SLOT_ID : resolver.canonicalOf(cr->slot_id);
        if (const auto* vr = std::get_if<binder::BoundVariableRef>(&key))
            return resolver.canonicalForName(vr->name);
        return binder::INVALID_SLOT_ID;
    };
    for (const auto& key : agg.group_keys) {
        collectExprSlots(key, used_by_aggregate);
        const binder::SlotId binding = groupSlotOf(key);
        if (binding != binder::INVALID_SLOT_ID)
            group_bindings.insert(binding);
    }
    for (const auto& item : agg.aggregates)
        for (const auto& arg : item.arguments)
            collectExprSlots(arg, used_by_aggregate);
    std::unordered_set<binder::SlotId> used_below;
    bool has_write = false;
    collectOpSlots(agg.child, used_below, has_write);
    if (has_write)
        return {};

    auto inSet = [&](const std::unordered_set<binder::SlotId>& set, binder::SlotId binding) {
        if (binding == binder::INVALID_SLOT_ID)
            return false;
        for (binder::SlotId s : set) {
            if (sameBinding(resolver, s, binding))
                return true;
        }
        return false;
    };
    for (auto it = candidates.begin(); it != candidates.end();) {
        const binder::SlotId source = peSourceBinding(plans, *it);
        bool keep = source != binder::INVALID_SLOT_ID;
        if (keep)
            keep = inSet(group_bindings, source);
        if (keep)
            keep = inSet(used_by_aggregate, *it) == false;
        if (keep)
            keep = inSet(used_below, *it) == false;
        if (keep)
            keep = inSet(inherited, *it) == false;
        if (keep)
            ++it;
        else
            it = candidates.erase(it);
    }
    return candidates;
}

/// True when the extraction plan would append at least one column. An
/// object_slot_id that aliases the source needs no column (created/merged
/// entities already arrive as an object).
bool hasAppendedColumns(const PEPlan& plan) {
    return (plan.object_slot_id != binder::INVALID_SLOT_ID && plan.object_slot_id != plan.source_slot_id) ||
           plan.labels_slot_id != binder::INVALID_SLOT_ID || plan.type_slot_id != binder::INVALID_SLOT_ID ||
           !plan.prop_slot_ids.empty() || !plan.edge_prop_slot_ids.empty() || !plan.coalesce_vertices.empty();
}

size_t countAppendedColumns(const PEPlans& plans) {
    size_t count = 0;
    for (const auto& [canon, plan] : plans) {
        (void)canon;
        if (plan.object_slot_id != binder::INVALID_SLOT_ID && plan.object_slot_id != plan.source_slot_id)
            ++count;
        if (plan.labels_slot_id != binder::INVALID_SLOT_ID)
            ++count;
        if (plan.type_slot_id != binder::INVALID_SLOT_ID)
            ++count;
        count += plan.prop_slot_ids.size() + plan.edge_prop_slot_ids.size() + plan.coalesce_vertices.size();
    }
    return count;
}

/// Keep only the appended columns that `referenced` names. The parallel
/// metadata arrays are rebuilt together so prop_slot_ids[i] keeps denoting
/// prop_order[i].
PEPlan scopePEPlanToReferences(const PEPlan& plan, const std::unordered_set<binder::SlotId>& referenced) {
    PEPlan scoped = plan;
    if (scoped.object_slot_id != binder::INVALID_SLOT_ID && scoped.object_slot_id != scoped.source_slot_id &&
        !referenced.contains(scoped.object_slot_id))
        scoped.object_slot_id = binder::INVALID_SLOT_ID;
    if (scoped.labels_slot_id != binder::INVALID_SLOT_ID && !referenced.contains(scoped.labels_slot_id))
        scoped.labels_slot_id = binder::INVALID_SLOT_ID;
    if (scoped.type_slot_id != binder::INVALID_SLOT_ID && !referenced.contains(scoped.type_slot_id))
        scoped.type_slot_id = binder::INVALID_SLOT_ID;

    std::vector<std::pair<LabelId, uint16_t>> prop_order;
    std::vector<binder::SlotId> prop_slot_ids;
    std::vector<bool> prop_strong;
    std::vector<int> prop_declared_count;
    for (size_t i = 0; i < scoped.prop_slot_ids.size(); ++i) {
        if (!referenced.contains(scoped.prop_slot_ids[i]))
            continue;
        prop_order.push_back(scoped.prop_order[i]);
        prop_slot_ids.push_back(scoped.prop_slot_ids[i]);
        prop_strong.push_back(i < scoped.prop_strong.size() ? scoped.prop_strong[i] : false);
        prop_declared_count.push_back(i < scoped.prop_declared_count.size() ? scoped.prop_declared_count[i] : 0);
    }
    scoped.prop_order = std::move(prop_order);
    scoped.prop_slot_ids = std::move(prop_slot_ids);
    scoped.prop_strong = std::move(prop_strong);
    scoped.prop_declared_count = std::move(prop_declared_count);

    std::vector<std::pair<EdgeLabelId, uint16_t>> edge_prop_order;
    std::vector<binder::SlotId> edge_prop_slot_ids;
    for (size_t i = 0; i < scoped.edge_prop_slot_ids.size(); ++i) {
        if (!referenced.contains(scoped.edge_prop_slot_ids[i]))
            continue;
        edge_prop_order.push_back(scoped.edge_prop_order[i]);
        edge_prop_slot_ids.push_back(scoped.edge_prop_slot_ids[i]);
    }
    scoped.edge_prop_order = std::move(edge_prop_order);
    scoped.edge_prop_slot_ids = std::move(edge_prop_slot_ids);

    for (auto it = scoped.coalesce_vertices.begin(); it != scoped.coalesce_vertices.end();) {
        if (!referenced.contains(it->second.slot_id))
            it = scoped.coalesce_vertices.erase(it);
        else
            ++it;
    }
    return scoped;
}

/// Add the bindings a correlated right sub-plan receives from its outer scope.
/// The join's correlation list is the authoritative interface; a
/// CorrelatedSource leaf may additionally name slots (EXISTS paths fill
/// `slot_ids`, the OPTIONAL MATCH path leaves it empty and carries the
/// interface on BoundLeftJoinOp::correlation).
void addOuterBinding(std::unordered_set<binder::SlotId>& outer, binder::SlotId slot, const SlotResolver& resolver) {
    if (slot == binder::INVALID_SLOT_ID)
        return;
    const binder::SlotId canon = resolver.canonicalOf(slot);
    outer.insert(canon != binder::INVALID_SLOT_ID ? canon : slot);
}

std::unordered_set<binder::SlotId> collectCorrelatedSourceSlots(const binder::BoundLogicalOperator& right,
                                                                const SlotResolver& resolver) {
    std::unordered_set<binder::SlotId> outer;
    forEachPlanNode(right, [&](const binder::BoundLogicalOperator& node) {
        const auto* source = std::get_if<binder::BoundCorrelatedSourceOp>(&node);
        if (source == nullptr)
            return;
        for (binder::SlotId slot : source->slot_ids)
            addOuterBinding(outer, slot, resolver);
    });
    return outer;
}

/// Build the scoped extraction plans for a correlated right sub-plan. Returns
/// nullopt when the sub-plan has no injected outer bindings or already reads
/// every column of them (nothing to scope). PE columns of bindings introduced
/// *inside* the sub-plan always stay: the sub-plan is their only
/// materialisation point, and an outer consumer may read them through the
/// join's output (forwarded columns appear as references in the sub-plan).
std::optional<PEPlans> scopeCorrelatedRightSubPlan(const binder::BoundLogicalOperator& right,
                                                   const std::unordered_set<binder::SlotId>& join_outer,
                                                   const PEPlans& plans, const SlotResolver& resolver) {
    std::unordered_set<binder::SlotId> outer = collectCorrelatedSourceSlots(right, resolver);
    for (binder::SlotId slot : join_outer)
        addOuterBinding(outer, slot, resolver);
    if (outer.empty())
        return std::nullopt;
    std::unordered_set<binder::SlotId> referenced;
    bool has_write = false;
    collectOpSlots(right, referenced, has_write);
    static const bool scope_debug = std::getenv(config::kEnvDplDebug) != nullptr;
    if (scope_debug)
        spdlog::info("[SCOPE] right sub-plan outer_bindings={} referenced_slots={} plans={}", outer.size(),
                     referenced.size(), plans.size());
    PEPlans scoped = plans;
    bool changed = false;
    for (auto it = scoped.begin(); it != scoped.end();) {
        bool outer_binding = false;
        for (binder::SlotId slot : outer) {
            if (sameBinding(resolver, it->first, slot)) {
                outer_binding = true;
                break;
            }
        }
        if (!outer_binding) {
            ++it;
            continue;
        }
        PEPlan filtered = scopePEPlanToReferences(it->second, referenced);
        changed = true;
        if (!hasAppendedColumns(filtered)) {
            it = scoped.erase(it);
            continue;
        }
        it->second = std::move(filtered);
        ++it;
    }
    if (scope_debug)
        spdlog::info("[SCOPE] changed={} scoped_source_plans={}", changed, scoped.size());
    if (!changed)
        return std::nullopt;
    return scoped;
}

void walkCorrelatedDemandScopes(const binder::BoundLogicalOperator& node, const PEPlans& current,
                                const SlotResolver& resolver, SplitPEPlans& split) {
    // Scoped view for a correlated right sub-plan, or `current` when nothing
    // can be scoped. References to unordered_map elements stay valid across
    // rehash (node-based container), so the recursion can keep using it.
    auto scopeFor = [&](const binder::BoundLogicalOperator& right,
                        const std::unordered_set<binder::SlotId>& join_outer) -> const PEPlans& {
        auto scoped = scopeCorrelatedRightSubPlan(right, join_outer, current, resolver);
        if (!scoped)
            return current;
        auto [it, inserted] = split.correlated_scopes.emplace(&node, std::move(*scoped));
        (void)inserted;
        return it->second;
    };

    if (const auto* holder = std::get_if<std::unique_ptr<binder::BoundLeftJoinOp>>(&node); holder && *holder) {
        const auto& join = **holder;
        std::unordered_set<binder::SlotId> outer;
        for (const auto& corr : join.correlation)
            outer.insert(corr.left_slot);
        const PEPlans& right_scope = scopeFor(join.right, outer);
        walkCorrelatedDemandScopes(join.left, current, resolver, split);
        walkCorrelatedDemandScopes(join.right, right_scope, resolver, split);
        return;
    }
    if (const auto* holder = std::get_if<std::unique_ptr<binder::BoundSemiJoinOp>>(&node); holder && *holder) {
        const auto& join = **holder;
        std::unordered_set<binder::SlotId> outer;
        for (const auto& [left_slot, right_slot] : join.correlation) {
            (void)right_slot;
            outer.insert(left_slot);
        }
        const PEPlans& right_scope = scopeFor(join.right, outer);
        walkCorrelatedDemandScopes(join.left, current, resolver, split);
        walkCorrelatedDemandScopes(join.right, right_scope, resolver, split);
        return;
    }
    if (const auto* holder = std::get_if<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(&node);
        holder && *holder) {
        const auto& apply = **holder;
        std::unordered_set<binder::SlotId> outer;
        for (const auto& corr : apply.correlation)
            outer.insert(corr.left_slot);
        const PEPlans& right_scope = scopeFor(apply.right, outer);
        walkCorrelatedDemandScopes(apply.left, current, resolver, split);
        walkCorrelatedDemandScopes(apply.right, right_scope, resolver, split);
        return;
    }
    forEachLogicalChild(node, [&](const binder::BoundLogicalOperator& child) {
        walkCorrelatedDemandScopes(child, current, resolver, split);
    });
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
        std::unordered_set<binder::SlotId> combined = inherited;
        if (!pc_statement && std::getenv("EUGRAPH_AGG_PROP_DEFERRAL_OFF") == nullptr) {
            auto deferred = computeAggregateDeferral(plans, resolver, **agg, inherited);
            if (!deferred.empty()) {
                split.aggregate_deferrals[agg->get()] = deferred;
                combined.insert(deferred.begin(), deferred.end());
            }
        }
        walkMaterializationBoundaries((*agg)->child, plans, resolver, split, pc_statement, combined,
                                      forwards && child_is_filter);
        return;
    }
    // The right side of a correlated join/apply is planned with its own demand
    // model in lowering (the deferred scope is reset), so an outer boundary's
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
    if (const auto* fork = std::get_if<std::unique_ptr<binder::BoundPatternComprehensionForkOp>>(&node);
        fork && *fork) {
        walkMaterializationBoundaries((*fork)->left, plans, resolver, split, pc_statement, inherited, suppress_filter);
        // The fork's anchor/branches are plain correlated sub-plans, not an
        // Apply right side: the branch label filter consumes `labels(target)`
        // only after the anchor's endpoint Filter, so the labels PE column may
        // be materialised above that Filter. Without this, the whole statement
        // is flagged as a PC statement and every Filter boundary is disabled,
        // materialising labels for every pre-filter row.
        walkMaterializationBoundaries((*fork)->anchor, plans, resolver, split, /*pc_statement=*/false, {},
                                      suppress_filter);
        for (const auto& branch : (*fork)->branches)
            walkMaterializationBoundaries(branch, plans, resolver, split, /*pc_statement=*/false, {}, suppress_filter);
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

void computeCorrelatedDemandScopes(const binder::BoundLogicalOperator& root, const PEPlans& plans,
                                   const SlotResolver& resolver, SplitPEPlans& split) {
    static const bool disabled = std::getenv(config::kEnvCorrelatedScopeOff) != nullptr;
    if (disabled)
        return;
    walkCorrelatedDemandScopes(root, plans, resolver, split);
    static const bool dpl_debug = std::getenv(config::kEnvDplDebug) != nullptr;
    if (dpl_debug && !split.correlated_scopes.empty()) {
        size_t scoped_columns = 0;
        for (const auto& [join, scoped] : split.correlated_scopes) {
            (void)join;
            scoped_columns += countAppendedColumns(scoped);
        }
        spdlog::info("[SCOPE] correlated right sub-plans={} global_appended_columns={} scoped_appended_columns={}",
                     split.correlated_scopes.size(), countAppendedColumns(plans), scoped_columns);
    }
}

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
