#include "query/physical_plan/planner/physical_planner.hpp"

#include "query/physical_plan/planner/plan_internal.hpp"

namespace eugraph {
namespace compute {

FamilyResult PhysicalPlanner::planJoinOperator(binder::BoundLogicalOperator& op, IAsyncGraphDataStore& store,
                                               IAsyncGraphMetaStore& meta, PlanContext& ctx, const Schema& input_schema,
                                               const std::vector<binder::BoundType>& input_types,
                                               const DeferredSlotSet* deferred) {
    return std::visit(
        [&](auto& val) -> FamilyResult {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                auto left_result = planBoundOperator(v.left, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(left_result))
                    return std::get<std::string>(left_result);
                auto lr = extractChildResult(std::move(left_result));

                // The optimizer chooses the join algorithm (Impl candidates +
                // cost); lowering only instantiates the chosen tag. The
                // correlated-vertex-probe candidate is offered only for
                // CrossProduct(CorrelatedSource(edge), LabelScan(v)), so the
                // column resolution below is a descriptor invariant.
                auto attr_it = ctx.chosen_join_attrs.find(&v);
                const auto chosen_tag = attr_it == ctx.chosen_join_attrs.end() ? optimizer::PhysicalOpTag::CrossProduct
                                                                               : attr_it->second.tag;
                // CVP boundary: the probe matches its right LabelScan by
                // vertex id. Properties of that anchor demanded by a Filter
                // above can be materialised above the probe; extraction has
                // already decided which flat/coalesced PE columns those are.
                DeferredSlotSet cvp_deferred_specific;
                DeferredSlotSet right_deferred_storage;
                const DeferredSlotSet* right_deferred = deferred;
                if (chosen_tag == optimizer::PhysicalOpTag::CorrelatedVertexProbe) {
                    auto defer_it = ctx.split_pe_plans.endpoint_probe_deferrals.find(&v);
                    if (defer_it != ctx.split_pe_plans.endpoint_probe_deferrals.end() && !defer_it->second.empty()) {
                        cvp_deferred_specific = defer_it->second;
                        right_deferred_storage = cvp_deferred_specific;
                        if (deferred != nullptr)
                            right_deferred_storage.insert(deferred->begin(), deferred->end());
                        right_deferred = &right_deferred_storage;
                    }
                }

                // Remap right child's column indices: the binder assigns
                // global indices (0 for left, N for right), but the right
                // child produces columns starting from 0 locally.
                auto right_col_offset = static_cast<uint32_t>(lr.output_schema.size());
                remapLogicalOpColumnIndices(v.right, right_col_offset);

                Schema right_input_schema;
                std::vector<binder::BoundType> right_input_types;
                auto right_result =
                    planBoundOperator(v.right, store, meta, ctx, right_input_schema, right_input_types, right_deferred);
                if (std::holds_alternative<std::string>(right_result))
                    return std::get<std::string>(right_result);
                auto rr = extractChildResult(std::move(right_result));

                Schema output_schema = lr.output_schema;
                output_schema.insert(output_schema.end(), rr.output_schema.begin(), rr.output_schema.end());
                auto output_types = lr.output_types;
                output_types.insert(output_types.end(), rr.output_types.begin(), rr.output_types.end());

                // Output layout = concat of children's slot_layouts. We
                // must inherit the children's actual output slots — Project
                // rewrites raise `WITH a` from source slot to object slot
                // (covering), so rebuilding from var_slots here would
                // produce a stale slot for "a" and downstream refs (which
                // point at the object slot) would fail column resolution.
                TupleSlotLayout xprod_layout;
                xprod_layout.merge(lr.slot_layout);
                xprod_layout.merge(rr.slot_layout);

                if (chosen_tag == optimizer::PhysicalOpTag::HashJoin) {
                    auto hash_join = planHonoredHashJoin(v, lr, rr, ctx, attr_it->second.build_left);
                    if (std::holds_alternative<std::string>(hash_join))
                        return std::get<std::string>(hash_join);
                    return std::get<PlanOperatorResult>(std::move(hash_join));
                }
                std::unique_ptr<PhysicalOperator> result_op;
                if (chosen_tag == optimizer::PhysicalOpTag::CorrelatedVertexProbe) {
                    const auto* label_scan = std::get_if<binder::BoundLabelScanOp>(&v.right);
                    if (label_scan == nullptr)
                        return std::string("CorrelatedVertexProbe: right input is not a label scan");
                    // The edge variable is part of the optimizer's
                    // annotation, not re-derived here.
                    int edge_col = -1;
                    for (size_t i = 0; i < lr.output_schema.size(); ++i) {
                        if (lr.output_schema[i] == v.endpoint_probe_edge_var) {
                            edge_col = static_cast<int>(i);
                            break;
                        }
                    }
                    int vertex_col = -1;
                    for (size_t i = 0; i < rr.output_schema.size(); ++i) {
                        if (rr.output_schema[i] == label_scan->variable) {
                            vertex_col = static_cast<int>(i);
                            break;
                        }
                    }
                    if (edge_col < 0 || vertex_col < 0)
                        return std::string("CorrelatedVertexProbe: cannot resolve edge/vertex columns");
                    result_op = std::make_unique<CorrelatedVertexProbePhysicalOp>(
                        std::move(lr.op), std::move(rr.op), static_cast<uint32_t>(edge_col),
                        static_cast<uint32_t>(vertex_col), Schema(lr.output_schema), Schema(rr.output_schema),
                        std::vector<binder::BoundType>(output_types));
                }
                if (!result_op) {
                    result_op = std::make_unique<CrossProductPhysicalOp>(
                        std::move(lr.op), std::move(rr.op), std::move(lr.output_schema), std::move(rr.output_schema),
                        std::vector<binder::BoundType>(output_types));
                }
                auto result = std::move(result_op);
                result->setEvalContext(ctx.eval_ctx);
                PlanOperatorResult plan_result{std::move(result), std::move(output_schema), std::move(output_types),
                                               std::move(xprod_layout)};
                if (!cvp_deferred_specific.empty())
                    plan_result = materializeDeferred(std::move(plan_result), ctx, cvp_deferred_specific, store,
                                                      /*as_late_materialize=*/false);
                return plan_result;

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                auto left_result = planBoundOperator(v.left, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(left_result))
                    return std::get<std::string>(left_result);
                auto lr = extractChildResult(std::move(left_result));
                ensureSlotLayout(lr, ctx);

                Schema right_input_schema;
                std::vector<binder::BoundType> right_input_types;
                // Correlated sub-plans have their own demand model: an
                // outer filter-boundary decision ("this column is only
                // needed above the filter") does not hold inside the
                // sub-plan, which may need the materialized representation
                // for its pattern. Keep the outer set for the left/outer
                // stream, but plan the correlated side without it.
                const DeferredSlotSet* right_deferred = nullptr;
                if (auto it = ctx.split_pe_plans.left_join_suppressed_pe.find(&v);
                    it != ctx.split_pe_plans.left_join_suppressed_pe.end() && !it->second.empty()) {
                    right_deferred = &it->second;
                }
                auto right_result =
                    planBoundOperator(v.right, store, meta, ctx, right_input_schema, right_input_types, right_deferred);
                if (std::holds_alternative<std::string>(right_result))
                    return std::get<std::string>(right_result);
                auto rr = extractChildResult(std::move(right_result));

                Schema output_schema = lr.output_schema;
                output_schema.insert(output_schema.end(), rr.output_schema.begin(), rr.output_schema.end());
                auto output_types = lr.output_types;
                output_types.insert(output_types.end(), rr.output_types.begin(), rr.output_types.end());

                // Find CorrelatedSourcePhysicalOp in right sub-plan (if correlated)
                CorrelatedSourcePhysicalOp* correlated = nullptr;
                if (!v.correlation.empty()) {
                    std::function<CorrelatedSourcePhysicalOp*(PhysicalOperator*)> findCorrelatedSource =
                        [&](PhysicalOperator* node) -> CorrelatedSourcePhysicalOp* {
                        if (auto* cs = dynamic_cast<CorrelatedSourcePhysicalOp*>(node))
                            return cs;
                        for (auto* child : node->children()) {
                            if (auto* cs = findCorrelatedSource(const_cast<PhysicalOperator*>(child)))
                                return cs;
                        }
                        return nullptr;
                    };
                    correlated = findCorrelatedSource(rr.op.get());
                    if (!correlated)
                        return std::string("LeftJoin: CorrelatedSourcePhysicalOp not found in right sub-plan");
                }

                std::vector<uint32_t> left_corr_cols;
                left_corr_cols.reserve(v.correlation.size());
                for (const auto& corr : v.correlation) {
                    // Prefer the binder column when it still points at the
                    // same variable. PE may append an object column and a
                    // name-based slot can resolve to that object instead
                    // of the raw topology column CorrelatedSource needs.
                    int pos = static_cast<int>(corr.left_column);
                    if (pos < 0 || static_cast<size_t>(pos) >= lr.output_schema.size() ||
                        lr.output_schema[pos] != corr.left_var)
                        pos = lr.slot_layout.getColumnIndex(corr.left_slot);
                    if (pos < 0 || static_cast<size_t>(pos) >= lr.output_schema.size())
                        pos = findColumn(lr.output_schema, corr.left_var);
                    if (pos < 0) {
                        return std::string("LeftJoin: correlation for '" + corr.left_var +
                                           "' not found in left output (slot " + std::to_string(corr.left_slot) +
                                           ", col " + std::to_string(corr.left_column) + ")");
                    }
                    left_corr_cols.push_back(static_cast<uint32_t>(pos));
                }

                std::vector<uint32_t> right_corr_cols;
                for (const auto& corr : v.correlation) {
                    int pos = findColumn(rr.output_schema, corr.left_var);
                    if (pos < 0) {
                        right_corr_cols.clear();
                        break;
                    }
                    right_corr_cols.push_back(static_cast<uint32_t>(pos));
                }

                // Output layout = concat of children's slot_layouts (see
                // BinaryJoin note on why we must inherit, not rebuild).
                TupleSlotLayout ljoin_layout;
                ljoin_layout.merge(lr.slot_layout);
                ljoin_layout.merge(rr.slot_layout);

                auto result = std::make_unique<LeftJoinPhysicalOp>(
                    std::move(lr.op), std::move(rr.op), correlated, std::move(left_corr_cols),
                    std::move(right_corr_cols), std::move(rr.output_types));
                return PlanOperatorResult{std::move(result), std::move(output_schema), std::move(output_types),
                                          std::move(ljoin_layout)};

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSemiJoinOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                auto left_result = planBoundOperator(v.left, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(left_result))
                    return std::get<std::string>(left_result);
                auto lr = extractChildResult(std::move(left_result));
                ensureSlotLayout(lr, ctx);

                Schema right_input_schema;
                std::vector<binder::BoundType> right_input_types;
                // Correlated sub-plans have their own demand model: an
                // outer filter-boundary decision ("this column is only
                // needed above the filter") does not hold inside the
                // sub-plan, which may need the materialized representation
                // for its pattern. Keep the outer set for the left/outer
                // stream, but plan the correlated side without it.
                auto right_result =
                    planBoundOperator(v.right, store, meta, ctx, right_input_schema, right_input_types, nullptr);
                if (std::holds_alternative<std::string>(right_result))
                    return std::get<std::string>(right_result);
                auto rr = extractChildResult(std::move(right_result));

                // Non-correlated EXISTS: the right sub-plan has no correlation
                // to the left. Use a cross-product with right limited to 1
                // row: if right produces any row, left rows pass through;
                // if right produces no rows, the cross product is empty.
                if (v.correlation.empty()) {
                    auto limit =
                        std::make_unique<LimitPhysicalOp>(std::optional<int64_t>(1), std::nullopt, std::move(rr.op));
                    limit->setEvalContext(ctx.eval_ctx);

                    TupleSlotLayout layout = lr.slot_layout;
                    layout.merge(rr.slot_layout);

                    auto cross = std::make_unique<CrossProductPhysicalOp>(
                        std::move(lr.op), std::move(limit), std::move(lr.output_schema), std::move(rr.output_schema),
                        std::move(lr.output_types));
                    cross->setEvalContext(ctx.eval_ctx);

                    return PlanOperatorResult{std::move(cross), std::move(lr.output_schema), std::move(lr.output_types),
                                              std::move(layout)};
                }

                // Correlated EXISTS: find CorrelatedSourcePhysicalOp in right sub-plan.
                std::function<CorrelatedSourcePhysicalOp*(PhysicalOperator*)> findCorrelatedSource =
                    [&](PhysicalOperator* node) -> CorrelatedSourcePhysicalOp* {
                    if (auto* cs = dynamic_cast<CorrelatedSourcePhysicalOp*>(node))
                        return cs;
                    for (auto* child : node->children()) {
                        if (auto* cs = findCorrelatedSource(const_cast<PhysicalOperator*>(child)))
                            return cs;
                    }
                    return nullptr;
                };

                CorrelatedSourcePhysicalOp* correlated = findCorrelatedSource(rr.op.get());
                if (!correlated)
                    return std::string("SemiJoin: CorrelatedSourcePhysicalOp not found in right sub-plan");

                // Resolve each left slot_id to its physical column position
                // in the left's TupleSlotLayout. SlotIds are used (not
                // column_index) because ProjectionExtract may have appended
                // columns, breaking the column_index == physical position
                // assumption.
                std::vector<uint32_t> left_corr_cols;
                left_corr_cols.reserve(v.correlation.size());
                for (const auto& [left_slot, _] : v.correlation) {
                    int pos = lr.slot_layout.getColumnIndex(left_slot);
                    if (pos < 0) {
                        std::string have;
                        for (auto s : lr.slot_layout.slots())
                            have += " " + std::to_string(s);
                        return std::string("SemiJoin: left slot " + std::to_string(left_slot) +
                                           " not found in left slot layout (size " +
                                           std::to_string(lr.slot_layout.size()) + ":" + have + ")");
                    }
                    left_corr_cols.push_back(static_cast<uint32_t>(pos));
                }

                // Batch the correlated right sub-plan for vertex-typed
                // correlations (one execution per chunk instead of per
                // left row).  Requires the right schema to carry the
                // correlation columns back from CorrelatedSource.
                ensureSlotLayout(rr, ctx);
                std::vector<uint32_t> right_corr_cols;
                std::vector<binder::BoundType> right_corr_types;
                for (const auto& [left_slot, right_slot] : v.correlation) {
                    (void)left_slot;
                    int pos = rr.slot_layout.getColumnIndex(right_slot);
                    if (pos < 0 || static_cast<size_t>(pos) >= rr.output_types.size()) {
                        right_corr_cols.clear();
                        right_corr_types.clear();
                        break;
                    }
                    right_corr_cols.push_back(static_cast<uint32_t>(pos));
                    right_corr_types.push_back(rr.output_types[static_cast<size_t>(pos)]);
                }
                // EXISTS probe is an optimizer decision (ImplExistsProbeRule +
                // chosen descriptor); lowering only forwards it.
                std::optional<ExistsProbeSpec> exists_probe;
                if (auto it = ctx.chosen_exists_probes.find(&v); it != ctx.chosen_exists_probes.end()) {
                    exists_probe = ExistsProbeSpec{it->second.edge_label, it->second.dst_labels, it->second.direction};
                }
                auto result = std::make_unique<SemiJoinPhysicalOp>(
                    std::move(lr.op), std::move(rr.op), correlated, std::move(left_corr_cols),
                    std::move(right_corr_cols), std::move(right_corr_types), v.anti, &store, exists_probe,
                    ctx.read_only);
                return PlanOperatorResult{std::move(result), std::move(lr.output_schema), std::move(lr.output_types),
                                          std::move(lr.slot_layout)};

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexJoinOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                return asFamily(planIndexJoin(v, store, meta, ctx, input_schema, input_types, deferred));

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeJoinOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                return asFamily(planIndexProbeJoin(v, store, meta, ctx, input_schema, input_types, deferred));

            } else {
                return NotHandled{};
            }
        },
        op);
}

} // namespace compute
} // namespace eugraph
