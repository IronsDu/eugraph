#pragma once

#include "common/types/graph_types.hpp"
#include "query/optimizer/analysis/expand_pushed_predicate.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"
#include "query/planner/slot_id.hpp"

#include <cstdint>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

namespace eugraph {
namespace binder {
struct BoundExpandOp;
struct BoundPropertyRef;
} // namespace binder

namespace optimizer {

/// The static part of a TopN boundary requirement: which binding/property the
/// first key is on, the sort direction, and the retained window size. Derived
/// from the fused TopN; producer capabilities decide whether they can enforce
/// it, and the runtime boundary value stays in `TopNBoundaryState`.
struct TopKBoundaryRequirement {
    std::string variable;
    binder::SlotId slot = binder::INVALID_SLOT_ID;
    const binder::BoundPropertyRef* property = nullptr;
    bool ascending = false;
    /// Heap window: limit + offset. The boundary is valid once this many rows
    /// have been retained.
    uint64_t capacity = 0;
};

/// Producers that can consume a TopK boundary. Keep the variant alternatives
/// and this enum in the same order: `producerKindOf` is exhaustive over the
/// variant, so adding a producer forces a mapping and a lowering lookup.
enum class TopKBoundaryProducerKind {
    Expand,
};

using TopKBoundaryProducerRef = std::variant<const binder::BoundExpandOp*>;

inline TopKBoundaryProducerKind producerKindOf(const TopKBoundaryProducerRef& producer) {
    return std::visit(
        [](const auto& value) -> TopKBoundaryProducerKind {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, const binder::BoundExpandOp*>) {
                return TopKBoundaryProducerKind::Expand;
            } else {
                static_assert(std::is_same_v<T, const binder::BoundExpandOp*>,
                              "add a TopKBoundaryProducerKind mapping for the new producer");
            }
        },
        producer);
}

/// One `TopN -> ... -> producer` dynamic-boundary pushdown pair.
///
/// The TopN's first sort key is a property of the producer's destination; the
/// producer already reads that property through its `ExpandPushedPredicate`
/// descriptor. The TopN publishes the current k-th best first-key value and the
/// producer drops rows whose first key is strictly worse than it. This is a
/// runtime execution descriptor: the plan shape and the Filter stay unchanged.
///
/// Eligibility (v1, see docs/query/engine/operators/topn-operator.md):
/// - `BoundSortOp` with the fused `top_n` window, not `input_ordered`;
/// - first sort item is `vertex.property`, descending or ascending;
/// - child chain is `Filter* -> single capability producer (Expand for now)`;
/// - the producer destination is the key's vertex binding (slot/name), not
///   `probe_bound_dst`, and the same producer has a pushed predicate on the
///   same property (the property read already happens there);
/// - the producer node is referenced exactly once in the materialized plan.
struct TopNBoundaryPlan {
    /// Materialized-tree node identities; physical lowering looks these up
    /// directly (`&op`) and only wires the shared state.
    const binder::BoundLogicalOperator* sort_node = nullptr;
    const binder::BoundLogicalOperator* producer_node = nullptr;
    /// Typed producer identity; no `void*` and no separate kind field.
    TopKBoundaryProducerRef producer;
    binder::SlotId dst_slot = binder::INVALID_SLOT_ID;
    std::string property_name;
    bool ascending = false;
    uint64_t capacity = 0;

    TopKBoundaryProducerKind producerKind() const {
        return producerKindOf(producer);
    }

    std::string explainLabel() const {
        return property_name + (ascending ? " ASC" : " DESC");
    }
};

/// Read-only eligibility analysis over the materialized chosen plan. `root`
/// and `pushed_predicates` must come from the same tree (the physical planner
/// computes the Expand strategy on it first), so the producer pointers match.
std::vector<TopNBoundaryPlan> analyzeTopNBoundaryPushdown(const binder::BoundLogicalOperator& root,
                                                          const ExpandPushedPredicateMap& pushed_predicates,
                                                          bool read_only);

} // namespace optimizer
} // namespace eugraph
