#pragma once

#include "common/types/graph_types.hpp"
#include "query/optimizer/analysis/expand_pushed_predicate.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"
#include "query/planner/logical_plan/operator/bound_expand_op.hpp"
#include "query/planner/logical_plan/operator/bound_sort_op.hpp"
#include "query/planner/slot_id.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace eugraph {
namespace optimizer {

/// One `TopN -> ... -> Expand` dynamic-boundary pushdown pair.
///
/// The TopN's first sort key is a property of the Expand destination; the
/// Expand already reads that property through its `ExpandPushedPredicate`
/// descriptor. The TopN publishes the current k-th best first-key value and the
/// Expand drops rows whose first key is strictly worse than it. This is a
/// runtime execution descriptor: the plan shape and the Filter stay unchanged.
///
/// Eligibility (v1, see docs/query/engine/topn-operator.md):
/// - `BoundSortOp` with the fused `top_n` window, not `input_ordered`;
/// - first sort item is `vertex.property`, descending or ascending;
/// - child chain is `Filter* -> single-hop Expand`;
/// - the Expand destination is the key's vertex binding (slot/name), not
///   `probe_bound_dst`, and the same Expand has a pushed predicate on the same
///   property (the property read already happens there);
/// - the producer is referenced exactly once in the materialized plan.
struct TopNBoundaryPlan {
    const binder::BoundSortOp* sort = nullptr;
    const binder::BoundExpandOp* producer = nullptr;
    binder::SlotId dst_slot = binder::INVALID_SLOT_ID;
    std::string property_name;
    bool ascending = false;
    /// Heap window: limit + offset. The boundary is valid once this many rows
    /// have been retained.
    uint64_t capacity = 0;

    std::string explainLabel() const {
        return property_name + (ascending ? " ASC" : " DESC");
    }
};

/// Read-only eligibility analysis over the materialized chosen plan. `root`
/// and `pushed_predicates` must come from the same tree (the physical planner
/// computes the Expand strategy on it first), so the Expand pointers match.
std::vector<TopNBoundaryPlan> analyzeTopNBoundaryPushdown(const binder::BoundLogicalOperator& root,
                                                          const ExpandPushedPredicateMap& pushed_predicates,
                                                          bool read_only);

} // namespace optimizer
} // namespace eugraph
