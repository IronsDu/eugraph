#pragma once

#include "query/optimizer/framework/memo.hpp"
#include "query/parser/ast.hpp"
#include "query/planner/logical_plan/operator/bound_expand_op.hpp"

#include <optional>
#include <string>
#include <vector>

namespace eugraph {
namespace binder {
struct BoundProjectOp;
} // namespace binder

namespace optimizer {

/// Read-only facts for fusing the final hop of a fixed-length path count into
/// `BoundPathCountOp`. The enclosing `__edge_unique` Filter supplies the edge
/// variable names in binder path order; a destination-anchored reversed chain
/// may expose its final hop at the other end of that list.
struct FixedPathCountFact {
    /// The final forward Expand that the fused PathCount represents.
    const binder::BoundExpandOp* final_expand = nullptr;
    /// Group that supplies the prefix rows after N-1 hops.
    GroupId prefix_group = INVALID_GROUP_ID;
    /// Edge variables of the previous N-1 hops, in path order.
    std::vector<std::string> previous_edge_variables;
    /// Required destination labels of the final hop. Empty means the final
    /// hop has no destination-label constraint (the pre-existing PathCount
    /// shape, which subtracts reused previous edges per prefix row).
    std::vector<LabelId> final_dst_label_ids;
    /// Final-hop edge labels.
    std::vector<EdgeLabelId> final_edge_label_ids;
    /// Final-hop traversal direction. The original PathCount shape is OUT;
    /// a destination-anchored fixed chain may expose an IN final hop.
    cypher::RelationshipDirection final_direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    /// True only for a labeled final hop where every previous hop has an
    /// explicit edge-label set disjoint from the final edge-label set. Then no
    /// previous edge can be reused as the final edge, so the per-prefix
    /// previous-edge subtraction is unnecessary.
    bool edge_reuse_impossible = false;
};

/// True when a Projection only forwards/reorders its child columns: every item
/// is a bare column reference whose alias and slot preserve that column. The
/// destination-anchored fixed-chain rule adds such a schema-restoring
/// Projection; PathCount fusion may look through it without changing values.
bool isTransparentPathCountProjection(const binder::BoundProjectOp& project);

/// Analyze the final Expand of a fixed-length path count. Returns nullopt when
/// the final hop is not a supported directed expand, the filter's edge list
/// does not contain the final edge in that orientation, or a
/// destination-label-filtered final hop cannot be proven free of
/// previous-edge reuse.
std::optional<FixedPathCountFact> analyzeFixedPathCount(Memo& memo, GroupExpr& final_expand_expr,
                                                        const std::vector<std::string>& edge_variables);

} // namespace optimizer
} // namespace eugraph
