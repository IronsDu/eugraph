#include "query/physical_plan/planner/physical_planner.hpp"

#include "query/physical_plan/planner/plan_internal.hpp"

namespace eugraph {
namespace compute {

FamilyResult PhysicalPlanner::planScanOperator(binder::BoundLogicalOperator& op, IAsyncGraphDataStore& store,
                                               IAsyncGraphMetaStore& meta, PlanContext& ctx, const Schema& input_schema,
                                               const std::vector<binder::BoundType>& input_types,
                                               const DeferredSlotSet* deferred) {
    const LabelId anon_id = resolveAnonLabelId(ctx);
    return std::visit(
        [&](auto& val) -> FamilyResult {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, binder::BoundSingletonOp>) {
                Schema output_schema;
                std::vector<binder::BoundType> output_types;
                auto result = std::make_unique<SingletonPhysicalOp>(std::vector<binder::BoundType>(output_types));
                TupleSlotLayout layout = makeSlotLayout(output_schema, ctx);
                return PlanOperatorResult{std::move(result), std::move(output_schema), std::move(output_types),
                                          std::move(layout)};

            } else if constexpr (std::is_same_v<T, binder::BoundCorrelatedSourceOp>) {
                Schema output_schema = val.variables;
                std::vector<binder::BoundType> output_types = val.types;
                auto result = std::make_unique<CorrelatedSourcePhysicalOp>(std::vector<std::string>(val.variables),
                                                                           std::vector<binder::BoundType>(val.types));
                // Use binder-assigned slot_ids when available so downstream
                // BoundColumnRefs (which carry bind-time slot_ids) resolve to
                // the correct columns in this operator's output layout.
                // Binder-assigned slots are set only by bindExistsSubPlan.
                // Correlated OPTIONAL MATCH sources still rely on column-index
                // correlation (bindOptionalMatch deliberately does not set
                // slot_ids); wrapping those in ProjectionExtract changes the
                // right sub-plan's schema and breaks LeftJoin matching.
                TupleSlotLayout layout;
                if (val.slot_ids.size() == output_schema.size() && !val.slot_ids.empty()) {
                    for (size_t i = 0; i < val.slot_ids.size(); ++i)
                        layout.append(val.slot_ids[i]);
                    auto plan_result = PlanOperatorResult{std::move(result), std::move(output_schema),
                                                          std::move(output_types), std::move(layout)};
                    plan_result = dispatchProjectionExtract(std::move(plan_result), store, ctx, false, deferred);
                    return plan_result;
                }
                layout = makeSlotLayout(output_schema, ctx);
                return PlanOperatorResult{std::move(result), std::move(output_schema), std::move(output_types),
                                          std::move(layout)};

            } else if constexpr (std::is_same_v<T, binder::BoundScanOp>) {
                Schema output_schema;
                std::vector<binder::BoundType> output_types;
                if (!val.variable.empty()) {
                    output_schema.push_back(val.variable);
                    output_types.push_back(binder::BoundType::VertexRef());
                }
                // The optimizer owns scan pruning decisions; the lowering only
                // instantiates the chosen scan (currently always a full scan for
                // an unlabelled variable).
                auto result = std::make_unique<AllNodeScanPhysicalOp>(
                    val.variable, std::vector<binder::BoundType>(output_types), store, ctx.label_name_to_id, ctx.schema,
                    anon_id, std::unordered_map<LabelId, std::vector<uint16_t>>{});
                // Publish the binder slot, never a name-resolved one: `variable`
                // may be shadowed by a later binding of the same name.
                TupleSlotLayout scan_layout = slotLayoutForVariable(val.slot_id, output_schema, ctx);
                auto plan_result = PlanOperatorResult{std::move(result), std::move(output_schema),
                                                      std::move(output_types), std::move(scan_layout)};
                plan_result = dispatchProjectionExtract(std::move(plan_result), store, ctx, false, deferred);
                return plan_result;

            } else if constexpr (std::is_same_v<T, binder::BoundLabelScanOp>) {
                Schema output_schema;
                std::vector<binder::BoundType> output_types;
                if (!val.variable.empty()) {
                    output_schema.push_back(val.variable);
                    output_types.push_back(binder::BoundType::VertexRef());
                }
                std::unique_ptr<PhysicalOperator> result;
                if (val.index_scan && val.index_id != 0) {
                    auto mode = val.index_prefix
                                    ? IndexScanPhysicalOp::ScanMode::PREFIX
                                    : (val.index_eq_values.empty() ? IndexScanPhysicalOp::ScanMode::RANGE
                                                                   : IndexScanPhysicalOp::ScanMode::EQUALITY);
                    const size_t prefix_col =
                        (val.index_prefix && !val.index_eq_values.empty()) ? val.index_eq_values.size() - 1 : 0;
                    std::optional<std::vector<PropertyValue>> lower;
                    std::optional<std::vector<PropertyValue>> upper;
                    if (val.index_lower)
                        lower = std::vector<PropertyValue>{*val.index_lower};
                    if (val.index_upper)
                        upper = std::vector<PropertyValue>{*val.index_upper};
                    result = std::make_unique<IndexScanPhysicalOp>(
                        val.variable, val.index_id, val.index_prop_ids, mode, val.index_eq_values, lower, upper,
                        std::vector<binder::BoundType>(output_types), store, ctx.schema, prefix_col,
                        val.index_lower_inclusive, val.index_upper_inclusive, val.reverse_scan);
                } else if (val.index_scan_values && val.index_id != 0) {
                    result = std::make_unique<IndexScanValuesPhysicalOp>(val.variable, val.index_id, store,
                                                                         output_types, output_schema, ctx.schema);
                } else {
                    result = std::make_unique<LabelScanPhysicalOp>(
                        val.variable, val.label_ids, std::vector<binder::BoundType>(output_types), store, ctx.schema,
                        anon_id, std::unordered_map<LabelId, std::vector<uint16_t>>{});
                }
                TupleSlotLayout scan_layout = slotLayoutForVariable(val.slot_id, output_schema, ctx);
                auto plan_result = PlanOperatorResult{std::move(result), std::move(output_schema),
                                                      std::move(output_types), std::move(scan_layout)};
                plan_result = dispatchProjectionExtract(std::move(plan_result), store, ctx, false, deferred);
                return plan_result;

            } else {
                return NotHandled{};
            }
        },
        op);
}

} // namespace compute
} // namespace eugraph
