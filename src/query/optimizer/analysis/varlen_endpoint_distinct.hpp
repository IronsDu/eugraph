#pragma once

#include "query/planner/bound_logical_plan_fwd.hpp"

#include <cstddef>
#include <optional>
#include <vector>

namespace eugraph {
namespace catalog {
class Catalog;
}
namespace optimizer {

/// Read-only facts for removing a redundant grouped DISTINCT count over an
/// endpoint-pruned VarLenExpand.
///
/// The VLE already emits a unique (source, destination) endpoint pair per
/// input row. If the Aggregate group key functionally determines one side of
/// the VLE (through a non-null PUBLIC unique index / primary key) and the VLE
/// input is a plain label scan, then the other side is unique within each
/// group and count(DISTINCT other_side) is equivalent to count(other_side).
/// Nothing in this analysis mutates the plan.
struct VarlenEndpointDistinctFact {
    /// Indices into BoundAggregateOp::aggregates whose count(DISTINCT ...)
    /// item is provably redundant.
    std::vector<size_t> redundant_aggregate_indices;
};

std::optional<VarlenEndpointDistinctFact> analyzeVarlenEndpointDistinct(const binder::BoundAggregateOp& aggregate,
                                                                        const catalog::Catalog& catalog);

} // namespace optimizer
} // namespace eugraph
