#pragma once

#include "common/types/graph_types.hpp"
#include "query/parser/ast.hpp"
#include "query/planner/logical_plan/operator/bound_semi_join_op.hpp"

#include <optional>
#include <vector>

namespace eugraph {
namespace optimizer {

/// Descriptor for a correlated EXISTS that can be answered by probing the
/// edge adjacency until the first matching destination, instead of
/// materialising every edge of the right SemiJoin side.
struct ExistsProbeDesc {
    EdgeLabelId edge_label = 0;
    std::vector<LabelId> dst_labels;
    cypher::RelationshipDirection direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
};

/// Facts only: the shape is exactly one correlated Expand over a
/// CorrelatedSource, one edge label, anonymous edge/destination variables, and
/// destination labels. Returns nullopt for every other shape; callers decide
/// whether to offer the probe candidate.
std::optional<ExistsProbeDesc> analyzeExistsProbe(const binder::BoundSemiJoinOp& semi_join,
                                                  const binder::BoundLogicalOperator& right,
                                                  const binder::BoundLogicalOperator& right_child);

} // namespace optimizer
} // namespace eugraph
