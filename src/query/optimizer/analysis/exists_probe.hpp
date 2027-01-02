#pragma once

#include "query/optimizer/framework/physical_op_descriptor.hpp"
#include "query/planner/logical_plan/operator/bound_semi_join_op.hpp"

#include <optional>

namespace eugraph {
namespace optimizer {

/// Facts only: the shape is exactly one correlated Expand over a
/// CorrelatedSource, one edge label, anonymous edge/destination variables, and
/// destination labels. Returns nullopt for every other shape; callers decide
/// whether to offer the probe candidate.
std::optional<ExistsProbeDesc> analyzeExistsProbe(const binder::BoundSemiJoinOp& semi_join,
                                                  const binder::BoundLogicalOperator& right,
                                                  const binder::BoundLogicalOperator& right_child);

} // namespace optimizer
} // namespace eugraph
