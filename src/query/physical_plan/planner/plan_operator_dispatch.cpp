#include "query/physical_plan/planner/physical_planner.hpp"

#include "query/physical_plan/planner/plan_internal.hpp"

#include <optional>

namespace eugraph {
namespace compute {

namespace {

/// Turn a family result into the planner result, or nullopt when the operator
/// belongs to another family.
std::optional<PlanResult> takeFamily(FamilyResult&& result) {
    if (auto* plan = std::get_if<PlanOperatorResult>(&result))
        return std::move(*plan);
    if (auto* error = std::get_if<std::string>(&result))
        return std::move(*error);
    return std::nullopt;
}

} // namespace

PlanResult PhysicalPlanner::planBoundOperator(binder::BoundLogicalOperator& op, IAsyncGraphDataStore& store,
                                              IAsyncGraphMetaStore& meta, PlanContext& ctx, Schema input_schema,
                                              const std::vector<binder::BoundType>& input_types,
                                              const DeferredSlotSet* deferred) {
    if (auto result = takeFamily(planScanOperator(op, store, meta, ctx, input_schema, input_types, deferred)))
        return std::move(*result);
    if (auto result = takeFamily(planExpandOperator(op, store, meta, ctx, input_schema, input_types, deferred)))
        return std::move(*result);
    if (auto result = takeFamily(planJoinOperator(op, store, meta, ctx, input_schema, input_types, deferred)))
        return std::move(*result);
    if (auto result = takeFamily(planProjectionOperator(op, store, meta, ctx, input_schema, input_types, deferred)))
        return std::move(*result);
    if (auto result = takeFamily(planDmlOperator(op, store, meta, ctx, input_schema, input_types, deferred)))
        return std::move(*result);
    if (auto result = takeFamily(planMiscOperator(op, store, meta, ctx, input_schema, input_types, deferred)))
        return std::move(*result);
    return std::string("Unknown bound logical operator type");
}

} // namespace compute
} // namespace eugraph
