#include "query/optimizer/extraction/materialization_boundary.hpp"
#include "common/config/env_vars.hpp"
#include "query/catalog/catalog.hpp"
#include "query/optimizer/analysis/expression_slots.hpp"
#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/optimizer/analysis/plan_refs.hpp"
#include "query/optimizer/analysis/property_demand.hpp"
#include "query/optimizer/analysis/slot_refs.hpp"
#include "query/planner/logical_plan/operator/bound_binary_join_op.hpp"
#include <cstdlib>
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

/// Flat vertex-property / coalesced-property PE outputs. Internal forwarding
/// items for these columns may be lifted while computing a boundary because
/// they are transparent carriers, not consumers. Object/labels/type (and edge
/// properties) are deliberately excluded from this transparency.
bool isFlatVertexPropertySlot(const PEPlans& plans, binder::SlotId slot) {
    if (slot == binder::INVALID_SLOT_ID)
        return false;
    for (const auto& [canon, plan] : plans) {
        (void)canon;
        for (binder::SlotId s : plan.prop_slot_ids)
            if (s == slot)
                return true;
        for (const auto& [name, coalesce] : plan.coalesce_vertices) {
            (void)name;
            if (coalesce.slot_id == slot)
                return true;
        }
    }
    return false;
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

using InternalForwardingMap =
    std::unordered_map<binder::BoundProjectOp*, std::vector<binder::BoundProjectOp::ProjectItem>>;

/// Walk-local state. Kept out of SplitPEPlans so the extraction data contract
/// contains only boundary decisions that lowering consumes.
struct BoundaryWalkContext {
    std::unordered_map<const binder::BoundProjectOp*, std::unordered_set<binder::SlotId>> project_deferred;
    const catalog::Catalog* catalog = nullptr;
};

/// Lift lowering-appended flat vertex-property forwarding items out of the
/// logical tree for the boundary walk. They are pure carriers: a Filter above
/// the Project only needs the property to survive to its consumer, not to be
/// materialised below the Filter. Lifting them lets the existing demand walk
/// decide the boundary; `computeMaterializationBoundaries` restores the items
/// whose property is not deferred above their Project.
void extractFlatVertexForwarding(binder::BoundLogicalOperator& op, const PEPlans& plans,
                                 InternalForwardingMap& extracted) {
    std::visit(
        [&](auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                if (!v)
                    return;
                std::vector<binder::BoundProjectOp::ProjectItem> lifted;
                for (auto it = v->items.begin(); it != v->items.end();) {
                    if (it->slot == binder::INVALID_SLOT_ID && it->alias.rfind("__fwd_", 0) == 0) {
                        const auto* cr = std::get_if<binder::BoundColumnRef>(&it->expr);
                        if (cr != nullptr && isFlatVertexPropertySlot(plans, cr->slot_id)) {
                            lifted.push_back(std::move(*it));
                            it = v->items.erase(it);
                            continue;
                        }
                    }
                    ++it;
                }
                if (!lifted.empty())
                    extracted[v.get()] = std::move(lifted);
            }
        },
        op);
    forEachLogicalChild(
        op, [&](binder::BoundLogicalOperator& child) { extractFlatVertexForwarding(child, plans, extracted); });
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

/// Flat PE output slots that a LeftJoin's correlated right side should not
/// materialise. The right side may consume an outer binding's identity
/// (pattern endpoint) without reading any of its properties; the left/outer
/// side already produces those properties. Only plans with no object/labels/
/// type whose source is not introduced in the right subtree and none of whose
/// output columns the right subtree references are eligible.
std::unordered_set<binder::SlotId> suppressedPeForCorrelatedRight(const PEPlans& plans, const SlotResolver& resolver,
                                                                  const binder::BoundLogicalOperator& right) {
    std::unordered_set<binder::SlotId> used;
    bool has_write = false;
    collectOpSlots(right, used, has_write);
    if (has_write)
        return {};

    std::unordered_set<binder::SlotId> introduced;
    collectIntroducedSlots(right, introduced);

    auto inSet = [&](const std::unordered_set<binder::SlotId>& set, binder::SlotId slot) {
        if (slot == binder::INVALID_SLOT_ID)
            return false;
        for (binder::SlotId s : set) {
            if (sameBinding(resolver, s, slot))
                return true;
        }
        return false;
    };

    std::unordered_set<binder::SlotId> out;
    for (const auto& [source, plan] : plans) {
        if (source == binder::INVALID_SLOT_ID)
            continue;
        // Representation columns are part of the sub-plan's pattern/semantics.
        if (plan.object_slot_id != binder::INVALID_SLOT_ID || plan.labels_slot_id != binder::INVALID_SLOT_ID ||
            plan.type_slot_id != binder::INVALID_SLOT_ID)
            continue;
        if (inSet(introduced, source) || inSet(used, source))
            continue;
        bool used_flat = false;
        for (binder::SlotId slot : plan.prop_slot_ids) {
            used_flat = used_flat || inSet(used, slot);
        }
        for (binder::SlotId slot : plan.edge_prop_slot_ids) {
            used_flat = used_flat || inSet(used, slot);
        }
        for (const auto& [name, coalesce] : plan.coalesce_vertices) {
            (void)name;
            used_flat = used_flat || inSet(used, coalesce.slot_id);
        }
        if (used_flat)
            continue;
        // Suppression is expressed as the plan's flat output slots, so lowering
        // can forward it through the existing deferred-set contract.
        for (binder::SlotId slot : plan.prop_slot_ids)
            out.insert(slot);
        for (binder::SlotId slot : plan.edge_prop_slot_ids)
            out.insert(slot);
        for (const auto& [name, coalesce] : plan.coalesce_vertices) {
            (void)name;
            out.insert(coalesce.slot_id);
        }
    }
    return out;
}

/// Flat/coalesced properties of the right-side label-scan anchor that a
/// CorrelatedVertexProbe does not need for matching. The probe matches the
/// anchor by vertex id; property values are consumed by operators above it
/// (typically the endpoint Filter), so they can be materialised above the CVP.
///
/// Representation columns (whole vertex / labels / edge type) are deliberately
/// not moved here: this boundary only covers property loads, and keeping the
/// representation below avoids changing the probe's input contract.
std::unordered_set<binder::SlotId> endpointProbeRightDeferrals(const PEPlans& plans, const SlotResolver& resolver,
                                                               const binder::BoundBinaryJoinOp& join,
                                                               const std::unordered_set<binder::SlotId>& inherited,
                                                               const catalog::Catalog* catalog) {
    if (join.endpoint_probe_edge_var.empty() || !std::holds_alternative<binder::BoundLabelScanOp>(join.right))
        return {};
    const auto& anchor_scan = std::get<binder::BoundLabelScanOp>(join.right);
    // Cost guard: only defer anchor properties when the right side is a plain,
    // single-label scan larger than the CVP cache budget. When the whole right
    // side fits the probe cache, loading properties on the right is bounded by
    // the label size; deferring to every emitted match can multiply property
    // loads on high-fanout probes. Index-backed scans can be much smaller than
    // the label count, so they keep the right-side loads as well.
    if (anchor_scan.label_ids.size() != 1 || anchor_scan.index_scan || anchor_scan.index_scan_values ||
        anchor_scan.index_id != 0 || catalog == nullptr ||
        catalog->getVertexCount(anchor_scan.label_ids.front()) <= config::cvpCacheMaxRows())
        return {};
    std::unordered_set<binder::SlotId> introduced;
    collectIntroducedSlots(join.right, introduced);
    if (introduced.empty())
        return {};

    auto inSet = [&](const std::unordered_set<binder::SlotId>& set, binder::SlotId slot) {
        if (slot == binder::INVALID_SLOT_ID)
            return false;
        for (binder::SlotId s : set) {
            if (sameBinding(resolver, s, slot))
                return true;
        }
        return false;
    };
    auto can_defer = [&](binder::SlotId slot) { return slot != binder::INVALID_SLOT_ID && !inSet(inherited, slot); };

    std::unordered_set<binder::SlotId> out;
    for (const auto& [source, plan] : plans) {
        if (source == binder::INVALID_SLOT_ID || !inSet(introduced, source))
            continue;
        for (binder::SlotId slot : plan.prop_slot_ids)
            if (can_defer(slot))
                out.insert(slot);
        for (const auto& [name, coalesce] : plan.coalesce_vertices) {
            (void)name;
            if (can_defer(coalesce.slot_id))
                out.insert(coalesce.slot_id);
        }
    }
    return out;
}

/// LIMIT boundaries need the direct Project's forwarding carriers as output
/// columns, while forwarding items deeper below the LIMIT must stay transparent
/// (they are not real consumers for `required_below_limit`). Compute from the
/// lifted tree and add back only the direct Limit Project's lifted items; the
/// walk below then only consumes the map.
void precomputeLimitDeferrals(const binder::BoundLogicalOperator& root, const PEPlans& plans,
                              const InternalForwardingMap& lifted, SplitPEPlans& split) {
    forEachPlanNode(root, [&](const binder::BoundLogicalOperator& node) {
        const auto* limit = std::get_if<std::unique_ptr<binder::BoundLimitOp>>(&node);
        if (limit == nullptr || !*limit)
            return;
        const auto* project = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&(*limit)->child);
        if (project == nullptr || !*project || planHasWriteOperator((*project)->child))
            return;
        const auto demand = analyzePropertyDemand(**project, (*project)->child);
        std::unordered_set<binder::SlotId> deferred;
        for (binder::SlotId slot : demand.output_only) {
            if (isPEOutputSlot(plans, slot))
                deferred.insert(slot);
        }
        const auto lifted_it = lifted.find(project->get());
        if (lifted_it != lifted.end()) {
            for (const auto& item : lifted_it->second) {
                const auto* cr = std::get_if<binder::BoundColumnRef>(&item.expr);
                if (cr != nullptr && !demand.required_below_limit.contains(cr->slot_id) &&
                    isPEOutputSlot(plans, cr->slot_id))
                    deferred.insert(cr->slot_id);
            }
        }
        if (!deferred.empty())
            split.limit_deferrals[limit->get()] = std::move(deferred);
    });
}

void walkMaterializationBoundaries(const binder::BoundLogicalOperator& node, const PEPlans& plans,
                                   const SlotResolver& resolver, SplitPEPlans& split, bool pc_statement,
                                   const std::unordered_set<binder::SlotId>& inherited, bool suppress_filter,
                                   BoundaryWalkContext& context) {
    // LIMIT boundary: Limit(Project(...)) -> Project on top of a late-materialised LIMIT.
    if (const auto* limit = std::get_if<std::unique_ptr<binder::BoundLimitOp>>(&node); limit && *limit) {
        const auto* project = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&(*limit)->child);
        const auto defer_it = split.limit_deferrals.find(limit->get());
        if (project != nullptr && *project && defer_it != split.limit_deferrals.end() && !defer_it->second.empty()) {
            // Lowering moves this Project above the LIMIT, so it is still
            // below any outer boundary. Its own lift context is therefore
            // the inherited set, not the LIMIT's deferred set.
            context.project_deferred[project->get()] = inherited;
            // The LIMIT boundary replaces the inherited set for its child:
            // surviving rows materialise these columns above the LIMIT.
            walkMaterializationBoundaries((*project)->child, plans, resolver, split, pc_statement, defer_it->second,
                                          suppress_filter, context);
            return;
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
                                              suppress_filter, context);
                return;
            }
        }
    }
    // A Project/Aggregate that forwards a whole entity suppresses the boundary
    // for the Filter directly below it (the alias would read the deferred slot).
    if (const auto* project = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&node); project && *project) {
        context.project_deferred[project->get()] = inherited;
        bool forwards = false;
        for (const auto& item : (*project)->items)
            forwards = forwards || boundaryForwardsWholeEntity(item.expr);
        const bool child_is_filter = std::holds_alternative<std::unique_ptr<binder::BoundFilterOp>>((*project)->child);
        walkMaterializationBoundaries((*project)->child, plans, resolver, split, pc_statement, inherited,
                                      forwards && child_is_filter, context);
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
                                      forwards && child_is_filter, context);
        return;
    }
    // The right side of a correlated join/apply is planned with its own demand
    // model in lowering (the deferred scope is reset), so an outer boundary's
    // deferral set must not leak into it here either.
    if (const auto* semi = std::get_if<std::unique_ptr<binder::BoundSemiJoinOp>>(&node); semi && *semi) {
        walkMaterializationBoundaries((*semi)->left, plans, resolver, split, pc_statement, inherited, suppress_filter,
                                      context);
        walkMaterializationBoundaries((*semi)->right, plans, resolver, split, pc_statement, {}, suppress_filter,
                                      context);
        return;
    }
    if (const auto* left = std::get_if<std::unique_ptr<binder::BoundLeftJoinOp>>(&node); left && *left) {
        if (!(*left)->correlation.empty()) {
            auto suppressed = suppressedPeForCorrelatedRight(plans, resolver, (*left)->right);
            if (!suppressed.empty())
                split.left_join_suppressed_pe[left->get()] = std::move(suppressed);
        }
        walkMaterializationBoundaries((*left)->left, plans, resolver, split, pc_statement, inherited, suppress_filter,
                                      context);
        walkMaterializationBoundaries((*left)->right, plans, resolver, split, pc_statement, {}, suppress_filter,
                                      context);
        return;
    }
    if (const auto* apply = std::get_if<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(&node);
        apply && *apply) {
        walkMaterializationBoundaries((*apply)->left, plans, resolver, split, pc_statement, inherited, suppress_filter,
                                      context);
        walkMaterializationBoundaries((*apply)->right, plans, resolver, split, pc_statement, {}, suppress_filter,
                                      context);
        return;
    }
    if (const auto* fork = std::get_if<std::unique_ptr<binder::BoundPatternComprehensionForkOp>>(&node);
        fork && *fork) {
        walkMaterializationBoundaries((*fork)->left, plans, resolver, split, pc_statement, inherited, suppress_filter,
                                      context);
        // The fork's anchor/branches are plain correlated sub-plans, not an
        // Apply right side: the branch label filter consumes `labels(target)`
        // only after the anchor's endpoint Filter, so the labels PE column may
        // be materialised above that Filter. Without this, the whole statement
        // is flagged as a PC statement and every Filter boundary is disabled,
        // materialising labels for every pre-filter row.
        walkMaterializationBoundaries((*fork)->anchor, plans, resolver, split, /*pc_statement=*/false, {},
                                      suppress_filter, context);
        for (const auto& branch : (*fork)->branches)
            walkMaterializationBoundaries(branch, plans, resolver, split, /*pc_statement=*/false, {}, suppress_filter,
                                          context);
        return;
    }
    if (const auto* join = std::get_if<std::unique_ptr<binder::BoundBinaryJoinOp>>(&node); join && *join) {
        // The endpoint-probe candidate is a CrossProduct(CorrelatedSource(edge),
        // LabelScan(anchor)) candidate. Its right-side anchor identity is all
        // the probe consumes; property loads demanded by a Filter above belong
        // above the probe. The optimizer/extraction records the set; lowering
        // only instantiates the boundary when the CBO actually picked CVP.
        if (!(*join)->endpoint_probe_edge_var.empty() &&
            std::holds_alternative<binder::BoundLabelScanOp>((*join)->right)) {
            auto deferred = endpointProbeRightDeferrals(plans, resolver, **join, inherited, context.catalog);
            if (!deferred.empty()) {
                split.endpoint_probe_deferrals[join->get()] = deferred;
                walkMaterializationBoundaries((*join)->left, plans, resolver, split, pc_statement, inherited,
                                              suppress_filter, context);
                walkMaterializationBoundaries((*join)->right, plans, resolver, split, pc_statement, deferred,
                                              suppress_filter, context);
                return;
            }
        }
    }
    forEachLogicalChild(node, [&](const binder::BoundLogicalOperator& child) {
        walkMaterializationBoundaries(child, plans, resolver, split, pc_statement, inherited, suppress_filter, context);
    });
}

} // namespace

void computeMaterializationBoundaries(binder::BoundLogicalOperator& root, const PEPlans& plans,
                                      const SlotResolver& resolver, SplitPEPlans& split,
                                      const catalog::Catalog* catalog) {
    split.limit_deferrals.clear();
    BoundaryWalkContext context;
    context.catalog = catalog;
    InternalForwardingMap lifted;
    extractFlatVertexForwarding(root, plans, lifted);
    // The LIMIT Project is moved above the LIMIT: its own lifted forwarding
    // carriers are real output columns, while forwarding items deeper below
    // must remain transparent for required_below_limit.
    precomputeLimitDeferrals(root, plans, lifted, split);

    const bool pc_statement = planContainsPatternComprehension(root);
    walkMaterializationBoundaries(root, plans, resolver, split, pc_statement, {}, false, context);

    // A lifted forwarding item survives only when its property was not deferred
    // by a boundary above its Project. If a Filter deferred it, the Project
    // below must not carry a column that is now materialised above the Filter.
    for (auto& [project, items] : lifted) {
        const auto context_it = context.project_deferred.find(project);
        for (auto& item : items) {
            const auto* cr = std::get_if<binder::BoundColumnRef>(&item.expr);
            if (cr != nullptr && context_it != context.project_deferred.end() &&
                context_it->second.contains(cr->slot_id))
                continue;
            project->items.push_back(std::move(item));
        }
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
