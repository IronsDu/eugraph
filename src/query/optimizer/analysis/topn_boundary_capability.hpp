#pragma once

#include "query/optimizer/analysis/topn_boundary.hpp"

#include <optional>

namespace eugraph {
namespace optimizer {

/// How a producer would get the destination property value needed for the
/// boundary comparison. This is a capability fact, not a cost decision.
enum class TopKBoundaryPropertyAccess {
    /// Reuse the property read of the already-attached pushed predicate.
    SharedWithPushedPredicate,
};

/// What a producer capability can offer. `canEnforce` only answers the
/// structural/access question; `shouldEnforce` (analysis policy) decides
/// whether the plan attaches it.
struct TopKBoundaryCapabilityResult {
    TopKBoundaryProducerRef producer;
    binder::SlotId dst_slot = binder::INVALID_SLOT_ID;
    TopKBoundaryPropertyAccess access = TopKBoundaryPropertyAccess::SharedWithPushedPredicate;
};

/// Facts a capability may need. Expand uses the pushed-predicate map; a future
/// scan capability can add fields without changing the analysis walk.
struct TopKBoundaryContext {
    const ExpandPushedPredicateMap& pushed_predicates;
};

/// Dispatch to the registered producer capability. Pure capability query: no
/// cost/policy, no plan mutation. Returns nullopt when no producer kind can
/// enforce the requirement on this node.
std::optional<TopKBoundaryCapabilityResult> tryEnforceTopKBoundary(const binder::BoundLogicalOperator& producer,
                                                                   const TopKBoundaryRequirement& requirement,
                                                                   const TopKBoundaryContext& context);

} // namespace optimizer
} // namespace eugraph
