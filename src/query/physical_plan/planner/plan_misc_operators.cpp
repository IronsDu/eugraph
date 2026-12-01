#include "query/physical_plan/planner/physical_planner.hpp"

#include "query/physical_plan/planner/plan_internal.hpp"

namespace eugraph {
namespace compute {

FamilyResult PhysicalPlanner::planMiscOperator(binder::BoundLogicalOperator& op, IAsyncGraphDataStore& store,
                                               IAsyncGraphMetaStore& meta, PlanContext& ctx, const Schema& input_schema,
                                               const std::vector<binder::BoundType>& input_types,
                                               const DeferredSlotSet* deferred) {
    return std::visit(
        [&](auto& val) -> FamilyResult {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCallOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                Schema output_schema = v.output_names;
                std::vector<binder::BoundType> output_types = v.output_types;
                auto result = std::make_unique<CallPhysicalOp>(v.procedure_name, std::move(v.output_names),
                                                               std::vector<binder::BoundType>(v.output_types), &store,
                                                               &meta, ctx.func_registry);
                TupleSlotLayout layout = makeSlotLayout(output_schema, ctx);
                return PlanOperatorResult{std::move(result), std::move(output_schema), std::move(output_types),
                                          std::move(layout)};

            } else {
                return NotHandled{};
            }
        },
        op);
}

} // namespace compute
} // namespace eugraph
