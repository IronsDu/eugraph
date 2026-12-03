#pragma once

#include "query/planner/bound_expression/bound_expression.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"
#include "query/planner/bound_type.hpp"
#include "query/planner/slot_id.hpp"

#include <cstddef>
#include <string>
#include <vector>

namespace eugraph {
namespace optimizer {

/// Structural matcher shared by the endpoint-id hoist analysis and lowering:
/// matches `startNode(x).id` / `endNode(x).id` and returns `x`.
const binder::BoundColumnRef* endpointCallArg(const binder::BoundExpression& expr, std::string& fn_name,
                                              const binder::BoundType** out_type);

struct EndpointHoistColumnFact {
    /// Endpoint expression re-bound to the driving pipeline's UNWIND column.
    binder::BoundExpression expr;
    /// Type of the comparison operand paired with the endpoint (e.g. INT64).
    /// The dynamic `.id` read itself is bound as ANY, which would make the
    /// hoisted column untyped and compare wrongly in the typed kernel.
    binder::BoundType type;
};

/// One hoistable comprehension: a driving UNWIND feeds a per-row correlated
/// pattern whose endpoint filter compares `a.id` / `b.id` with
/// `startNode(r).id` / `endNode(r).id`. This is a read-only fact: it allocates
/// no slots and does not mutate the plan. Slot allocation belongs to
/// optimizer/extraction (`buildEndpointHoistPlans`).
struct EndpointHoistFact {
    /// Apply or Fork node that owns the driving pipeline and the correlation.
    const binder::BoundLogicalOperator* container = nullptr;
    const binder::BoundUnwindOp* unwind = nullptr;
    const binder::BoundCorrelatedSourceOp* driving_source = nullptr;
    const binder::BoundCorrelatedSourceOp* pattern_source = nullptr;
    std::string variable;
    binder::SlotId variable_slot = binder::INVALID_SLOT_ID;
    /// Position of the batch key in `pattern_source->variables`; the hoisted
    /// columns are injected immediately before it (the Apply/Fork appends the
    /// batch value after the correlation values).
    size_t batch_index = 0;
    /// Static type of the UNWIND variable (the endpoint call argument).
    binder::BoundType unwind_type = binder::BoundType::Any();
    EndpointHoistColumnFact start;
    EndpointHoistColumnFact end;
};

/// Collect every hoistable comprehension in the plan. Applies to the two-apply
/// shape (inner batch-enabled Apply) and to the shared-prefix fork shape; the
/// caller runs it on the plan that won CBO, so the fork rule never sees the
/// hoisted shape.
std::vector<EndpointHoistFact> collectEndpointHoistFacts(const binder::BoundLogicalOperator& root);

} // namespace optimizer
} // namespace eugraph
