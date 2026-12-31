#pragma once

#include "query/optimizer/framework/cbo.hpp"
#include "query/optimizer/framework/physical_op_descriptor.hpp"

#include <cstddef>
#include <vector>

namespace eugraph {
namespace optimizer {

struct LogProp;
struct PhysicalExpr;

// ============================================================
// findLocalCost — thin dispatch to PhysicalOpDescriptor::find_local_cost
//
// Concrete per-operator cost formulas live in `optimizer/physical_model/`.
// ============================================================
Cost findLocalCost(PhysicalOpTag tag, const LogProp& group_lp, const std::vector<LogProp>& input_lps,
                   const PhysicalExpr* phys = nullptr);

/// Runtime hash-table row budget (same env as the HashJoin operator). Candidate
/// feasibility is decided in the physical cost model so lowering never has to
/// reject a chosen join. A positive budget can be overridden by the optimizer's
/// `allow_build_spill` join descriptor; 0 remains the explicit HashJoin-disable
/// switch.
size_t joinBuildRowBudget();

} // namespace optimizer
} // namespace eugraph
