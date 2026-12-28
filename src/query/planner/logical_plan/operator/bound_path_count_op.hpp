#pragma once

#include "common/types/graph_types.hpp"
#include "query/parser/ast.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

#include <string>
#include <vector>

namespace eugraph {
namespace binder {

/// Counts the final hop of a fixed-length chain without materialising its
/// edges. The original shape is OUT; a destination-anchored reversed 2-hop
/// chain may expose an IN final hop.
///
/// The child is the prefix plan after N-1 hops. For each prefix row the final
/// hop contributes:
///
///   outdegree(current) - previous edges whose source == current
///
/// which preserves relationship uniqueness for the original OUT shape. When
/// the final hop carries a destination-label filter, the optimizer only
/// produces this operator when the final edge-label set is explicit and
/// disjoint from every previous edge-label set; then no previous edge can be
/// reused, and the physical operator counts labeled out/in-degree without the
/// subtraction.
struct BoundPathCountOp {
    std::string source_variable;
    std::string dst_variable;
    std::vector<std::string> previous_edge_variables;
    std::vector<EdgeLabelId> edge_label_ids;
    /// Required destination labels of the final hop. Empty for the original
    /// unlabeled PathCount shape.
    std::vector<LabelId> dst_label_ids;
    /// Set only together with non-empty dst_label_ids: the final edge-label
    /// set is explicit and disjoint from all previous hop edge-label sets, so
    /// relationship uniqueness needs no per-prefix previous-edge subtraction.
    bool edge_reuse_impossible = false;
    /// Direction of the final hop. The original shape is OUT; a
    /// destination-anchored fixed chain exposes an IN final hop.
    cypher::RelationshipDirection direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    std::string output_name;
    BoundLogicalOperator child;
};

} // namespace binder
} // namespace eugraph
