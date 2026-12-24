#pragma once

#include "query/optimizer/analysis/plan_refs.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

#include <unordered_set>

namespace eugraph {
namespace binder {
struct BoundVarLenExpandOp;
} // namespace binder

namespace optimizer {

/// Read-only facts for VarLenExpand endpoint pruning.
///
/// A bounded VLE can emit several traversal rows for one input row that carry
/// the same (anchor, endpoint) pair and differ only in the path/edge columns.
/// Those duplicates are unobservable when:
///
/// - the VLE's path/edge outputs are not observed anywhere (the existing
///   shape guard below), and
/// - the duplicate rows only pass through deterministic operators that
///   preserve row multiplicity (Projection / Filter / Expand) until the first
///   Aggregate, and
/// - that Aggregate discards duplicate input rows: every aggregate item is
///   DISTINCT and its keys/arguments are not volatile.
///
/// The previously supported shape (VLE is the Aggregate's direct child) is
/// the same rule with an empty intermediate chain. This analyzer owns the
/// eligibility proof so normalization only applies the descriptor and never
/// re-derives it.
struct VarlenEndpointPruneFact {
    /// VarLenExpand nodes that may set `prune_unique_endpoints`. Pointers
    /// identify nodes in the analyzed plan; the plan outlives the fact.
    std::unordered_set<const binder::BoundVarLenExpandOp*> varlens;
};

/// Analyze a full bound plan and collect eligible VLEs. An incomplete
/// PlanRefIndex (an operator/expression the reference walker does not
/// enumerate) yields an empty fact: an unobserved consumer must never make the
/// proof unsound.
VarlenEndpointPruneFact analyzeVarlenEndpointPrune(const binder::BoundLogicalOperator& root, const PlanRefIndex& refs);

} // namespace optimizer
} // namespace eugraph
