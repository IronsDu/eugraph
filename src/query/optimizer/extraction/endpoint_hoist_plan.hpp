#pragma once

#include "query/optimizer/analysis/endpoint_hoist.hpp"
#include "query/planner/slot_id.hpp"

#include <string>
#include <vector>

namespace eugraph {
namespace optimizer {

struct EndpointHoistColumnPlan {
    /// Executable endpoint expression (already re-bound to the driving UNWIND).
    binder::BoundExpression expr;
    binder::BoundType type;
    /// Internal slot allocated by extraction; no user slot is created.
    binder::SlotId slot = binder::INVALID_SLOT_ID;
    std::string name;
};

/// Extraction's decision for one hoistable comprehension: which driving node
/// receives the computed columns, which pattern source receives them as
/// correlation columns, and the internal slots/names. Slot allocation is an
/// extraction responsibility; neither the analysis nor the optimizer rules
/// allocate or name columns.
struct EndpointHoistPlan {
    const binder::BoundLogicalOperator* container = nullptr;
    const binder::BoundUnwindOp* unwind = nullptr;
    const binder::BoundCorrelatedSourceOp* pattern_source = nullptr;
    std::string variable;
    binder::SlotId variable_slot = binder::INVALID_SLOT_ID;
    size_t batch_index = 0;
    binder::BoundType unwind_type = binder::BoundType::Any();
    EndpointHoistColumnPlan start;
    EndpointHoistColumnPlan end;
};

using EndpointHoistPlans = std::vector<EndpointHoistPlan>;

/// Allocate the two internal columns per fact and build the lowering plan.
/// Returns empty when the optimization is disabled via
/// `EUGRAPH_ENDPOINT_HOIST_OFF`.
EndpointHoistPlans buildEndpointHoistPlans(std::vector<EndpointHoistFact> facts, binder::SlotAllocator& alloc);

} // namespace optimizer
} // namespace eugraph
