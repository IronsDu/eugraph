#pragma once

#include "query/optimizer/analysis/expand_pushed_predicate.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

namespace eugraph {
namespace catalog {
class Catalog;
} // namespace catalog

namespace optimizer {

/// Analyze the logical plan and produce one descriptor per Expand whose
/// destination scalar-property comparisons can be evaluated redundantly inside
/// the Expand. Read-only: the plan is not modified.
///
/// `read_only` is the statement property. `catalog` supplies source/edge
/// cardinalities for the size gate (nullptr = unknown, descriptor still
/// produced and guarded at runtime). The decision is an execution strategy:
/// Filter/requirements/plan shape stay untouched (Phase 1).
ExpandPushedPredicateMap analyzeExpandPredicatePushdown(const binder::BoundLogicalOperator& root, bool read_only,
                                                        const catalog::Catalog* catalog = nullptr);

} // namespace optimizer
} // namespace eugraph
