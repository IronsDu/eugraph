#pragma once

#include "query/optimizer/extraction/endpoint_hoist_plan.hpp"
#include "query/optimizer/extraction/plan_data.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

namespace eugraph {
namespace lowering {

/// Materialise the endpoint-id hoist plans on the plan that won CBO:
///   * insert a Project above the driving UNWIND computing
///     `startNode(r).id` / `endNode(r).id` once per r;
///   * append the two columns to the Apply/Fork correlation and to the
///     pattern's CorrelatedSource (before the batch key);
///   * rewrite the endpoint filter to compare the hoisted columns.
///
/// Mechanical lowering only: the decision (which comprehension, which
/// columns, which slots) comes from optimizer/extraction. The plan is consumed
/// by value so the prepared expressions can be moved into the Project.
void lowerEndpointHoists(binder::BoundLogicalOperator& root, optimizer::EndpointHoistPlans plans,
                         optimizer::NameSlotMap& name_to_slot);

} // namespace lowering
} // namespace eugraph
