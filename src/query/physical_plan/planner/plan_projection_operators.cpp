#include "query/physical_plan/planner/physical_planner.hpp"

#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/physical_plan/planner/plan_internal.hpp"

#include <algorithm>
#include <limits>

namespace eugraph {
namespace compute {

namespace {

/// Locate the `BoundCorrelatedSourceOp` leaf a fork anchor/branch consumes.
/// The shared-prefix rule re-roots every branch on an (initially empty)
/// correlated source; lowering fills in the anchor's schema before planning the
/// branch so downstream operators resolve their columns through slots.
binder::BoundCorrelatedSourceOp* findForkBranchSource(binder::BoundLogicalOperator& op) {
    if (auto* cs = std::get_if<binder::BoundCorrelatedSourceOp>(&op))
        return cs;
    binder::BoundCorrelatedSourceOp* found = nullptr;
    optimizer::forEachLogicalChild(op, [&found](binder::BoundLogicalOperator& child) {
        if (!found)
            found = findForkBranchSource(child);
    });
    return found;
}

CorrelatedSourcePhysicalOp* findPhysicalCorrelatedSource(PhysicalOperator* node) {
    if (auto* cs = dynamic_cast<CorrelatedSourcePhysicalOp*>(node))
        return cs;
    for (auto* child : node->children()) {
        if (auto* cs = findPhysicalCorrelatedSource(const_cast<PhysicalOperator*>(child)))
            return cs;
    }
    return nullptr;
}

} // namespace

FamilyResult PhysicalPlanner::planProjectionOperator(binder::BoundLogicalOperator& op, IAsyncGraphDataStore& store,
                                                     IAsyncGraphMetaStore& meta, PlanContext& ctx,
                                                     const Schema& input_schema,
                                                     const std::vector<binder::BoundType>& input_types,
                                                     const DeferredSlotSet* deferred) {
    return std::visit(
        [&](auto& val) -> FamilyResult {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                // Filter boundary: keep output-only PE columns out of the
                // rows the Filter rejects. Which columns is the optimizer's
                // per-boundary decision; lowering only looks it up and
                // instantiates the materialisation point.
                const auto filter_defer_it = ctx.split_pe_plans.filter_deferrals.find(&v);
                const std::unordered_set<binder::SlotId> filter_deferred =
                    filter_defer_it == ctx.split_pe_plans.filter_deferrals.end() ? std::unordered_set<binder::SlotId>{}
                                                                                 : filter_defer_it->second;
                const DeferredSlotSet* child_deferred = deferred;
                std::unordered_set<binder::SlotId> combined;
                if (!filter_deferred.empty()) {
                    if (deferred != nullptr)
                        combined = *deferred;
                    combined.insert(filter_deferred.begin(), filter_deferred.end());
                    child_deferred = &combined;
                }
                auto child_result =
                    planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, child_deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                auto cr = extractChildResult(std::move(child_result));
                cr = maybeWrapEndpointRef(std::move(cr), op, store, ctx);

                // A filter directly above a CrossProduct may be a
                // cross-scope equality filter whose anonymous right refs
                // carry binder-local column indices. Offset them by the
                // physical left output width (PE may have appended object
                // columns after binding).
                if (auto* cp = dynamic_cast<const CrossProductPhysicalOp*>(cr.op.get()))
                    offsetAnonymousColumnRefs(v.predicate, static_cast<uint32_t>(cp->leftColumnCount()));

                auto result =
                    std::make_unique<FilterPhysicalOp>(std::move(v.predicate), cr.output_schema, std::move(cr.op));
                result->setEvalContext(ctx.eval_ctx);
                PlanOperatorResult filter_result{std::move(result), std::move(cr.output_schema),
                                                 std::move(cr.output_types), std::move(cr.slot_layout)};
                if (!filter_deferred.empty())
                    filter_result = materializeDeferred(std::move(filter_result), ctx, filter_deferred, store,
                                                        /*as_late_materialize=*/false);
                return filter_result;

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                auto child_result = planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                // Endpoint references in Project items are materialised below
                // the Project: Project(endpoint VertexRef) -> PE(load=[p]).
                auto cr = extractChildResult(std::move(child_result));
                cr = maybeWrapEndpointRef(std::move(cr), op, store, ctx);
                // Note: we deliberately do NOT run dispatchProjectionExtract
                // after Project. Pre-Project PE already appended Construct /
                // property columns against the topology source; Project's
                // items reference those object slots directly, so the alias
                // output column carries the constructed VertexValue / EdgeValue.
                // Re-running PE here would re-emit Construct for the alias
                // and produce duplicate output columns.
                return planProjectOperator(v, std::move(cr), ctx);

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                // Aggregate boundary: flat properties of a group key that the
                // aggregate does not read are materialised above it, once per
                // group, instead of on every input row.
                const auto agg_defer_it = ctx.split_pe_plans.aggregate_deferrals.find(&v);
                const std::unordered_set<binder::SlotId> agg_deferred =
                    agg_defer_it == ctx.split_pe_plans.aggregate_deferrals.end() ? std::unordered_set<binder::SlotId>{}
                                                                                 : agg_defer_it->second;
                std::unordered_set<binder::SlotId> agg_combined;
                const DeferredSlotSet* child_deferred = deferred;
                if (!agg_deferred.empty()) {
                    if (deferred != nullptr)
                        agg_combined = *deferred;
                    agg_combined.insert(agg_deferred.begin(), agg_deferred.end());
                    child_deferred = &agg_combined;
                }
                auto child_result =
                    planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, child_deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                auto cr = extractChildResult(std::move(child_result));
                cr = maybeWrapEndpointRef(std::move(cr), op, store, ctx);
                ensureSlotLayout(cr, ctx);
                auto child_op = std::move(cr.op);

                std::vector<AggregatePhysicalOp::GroupKey> group_keys;
                for (size_t i = 0; i < v.group_keys.size() && i < v.output_names.size(); ++i) {
                    AggregatePhysicalOp::GroupKey gk;
                    gk.expr = std::move(v.group_keys[i]);
                    gk.name = v.output_names[i];
                    group_keys.push_back(std::move(gk));
                }

                std::vector<AggregatePhysicalOp::AggregateExpr> aggregates;
                for (size_t i = 0; i < v.aggregates.size(); ++i) {
                    auto& ai = v.aggregates[i];
                    AggregatePhysicalOp::AggregateExpr ae;
                    ae.func_def = ai.func_def;
                    ae.arguments = std::move(ai.arguments);
                    ae.distinct = ai.distinct;
                    ae.is_internal = ai.is_internal;
                    // keeps_nulls is a binder/stage decision: normal collect(x)
                    // filters nulls (TCK Aggregation5), while the internal
                    // collect used by pattern/list comprehension sets this flag
                    // explicitly to preserve null projections.
                    ae.keeps_nulls = ai.keeps_nulls;
                    if (v.group_keys.size() + i < v.output_names.size())
                        ae.name = v.output_names[v.group_keys.size() + i];
                    ae.argument_storage_hints.reserve(ae.arguments.size());
                    for (const auto& arg : ae.arguments) {
                        binder::BoundTypeKind kind = getBoundExprType(arg).kind;
                        if (binder::isSemanticGraphKind(kind) || binder::isTopologyKind(kind)) {
                            // Entity arguments must match the child's actual
                            // output column representation; leave unresolved or
                            // mismatched ones on ANY.
                            kind = binder::BoundTypeKind::ANY;
                            const binder::SlotId ref_slot = directRefSlot(arg, ctx);
                            if (ref_slot != binder::INVALID_SLOT_ID) {
                                if (auto rep = ctx.slot_representations.find(ref_slot);
                                    rep != ctx.slot_representations.end()) {
                                    int col_idx = cr.slot_layout.getColumnIndex(ref_slot);
                                    if (col_idx < 0) {
                                        if (const auto* ref = std::get_if<binder::BoundColumnRef>(&arg);
                                            ref != nullptr && !ref->name.empty())
                                            col_idx = findColumn(cr.output_schema, ref->name);
                                    }
                                    if (col_idx >= 0 && static_cast<size_t>(col_idx) < cr.output_types.size() &&
                                        cr.output_types[col_idx].kind == rep->second.kind) {
                                        kind = rep->second.kind;
                                    }
                                }
                            }
                        }
                        ae.argument_storage_hints.push_back(kind);
                    }
                    aggregates.push_back(std::move(ae));
                }

                Schema output_schema(v.output_names.begin(), v.output_names.end());
                std::vector<binder::BoundType> output_types;
                std::vector<binder::BoundTypeKind> output_type_kinds;
                for (size_t i = 0; i < group_keys.size(); ++i) {
                    auto gk_type = getBoundExprType(group_keys[i].expr);
                    // A group key that is still a topology ref must keep a
                    // ref/ANY column kind; declaring VERTEX would make
                    // AggregatePhysicalOp store a VertexRef into a
                    // VertexValue column and silently drop the key.
                    const binder::SlotId ref_slot = directRefSlot(group_keys[i].expr, ctx);
                    if (binder::isSemanticGraphKind(gk_type.kind)) {
                        if (auto rep = ctx.slot_representations.find(ref_slot); rep != ctx.slot_representations.end())
                            gk_type = rep->second;
                    }
                    output_types.push_back(gk_type);
                    output_type_kinds.push_back(gk_type.kind);
                }
                for (const auto& ae : aggregates) {
                    if (ae.is_internal)
                        continue;
                    if (ae.func_def) {
                        output_types.push_back(ae.func_def->return_type);
                        output_type_kinds.push_back(ae.func_def->return_type.kind);
                    } else {
                        output_types.push_back(binder::BoundType::Any());
                        output_type_kinds.push_back(binder::BoundTypeKind::ANY);
                    }
                }
                // Pattern comprehension's collect() is_internal aggregate
                // emits a column consumed by the Apply op directly. Keep
                // output_types aligned with output_schema so downstream
                // passes (PE dispatch) can index by column position.
                while (output_types.size() < output_schema.size())
                    output_types.push_back(binder::BoundType::Any());

                auto result = std::make_unique<AggregatePhysicalOp>(std::move(group_keys), std::move(aggregates),
                                                                    std::move(child_op), std::move(output_type_kinds),
                                                                    Schema(cr.output_schema));
                result->setEvalContext(ctx.eval_ctx);
                TupleSlotLayout agg_layout = makeSlotLayout(output_schema, ctx);
                auto plan_result = PlanOperatorResult{std::move(result), std::move(output_schema),
                                                      std::move(output_types), std::move(agg_layout)};
                // PE after Aggregate: group-key variables that downstream
                // inspects (e.g. RETURN x after WITH ... GROUP BY) need
                // PE columns built against Aggregate's output schema. When an
                // aggregate boundary deferred flat properties, keep them out
                // of this dispatch and materialise exactly that subset above.
                plan_result = dispatchProjectionExtract(std::move(plan_result), store, ctx, false,
                                                        agg_deferred.empty() ? deferred : &agg_combined);
                if (!agg_deferred.empty())
                    plan_result = materializeDeferred(std::move(plan_result), ctx, agg_deferred, store,
                                                      /*as_late_materialize=*/false);
                return plan_result;

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                auto child_result = planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                auto cr = extractChildResult(std::move(child_result));
                cr = maybeWrapEndpointRef(std::move(cr), op, store, ctx);

                // ChosenPlan says the child already produces the requested
                // order (index cursor order): no heap/full sort is needed.
                // Enforce the Top-N window as a streaming Skip+Limit instead.
                if (v.input_ordered) {
                    if (!v.top_n.has_value())
                        return cr; // order already provided; Sort is a no-op
                    const uint64_t offset = v.top_n->offset;
                    const uint64_t limit_rows = v.top_n->capacity - offset;
                    std::unique_ptr<PhysicalOperator> child = std::move(cr.op);
                    if (offset > 0) {
                        child = std::make_unique<SkipPhysicalOp>(static_cast<int64_t>(offset), std::nullopt,
                                                                 std::move(child));
                    }
                    auto result = std::make_unique<LimitPhysicalOp>(static_cast<int64_t>(limit_rows), std::nullopt,
                                                                    std::move(child));
                    result->setEvalContext(ctx.eval_ctx);
                    return PlanOperatorResult{std::move(result), std::move(cr.output_schema),
                                              std::move(cr.output_types), std::move(cr.slot_layout)};
                }

                std::vector<SortPhysicalOp::SortItem> sort_items;
                for (auto& si : v.items) {
                    SortPhysicalOp::SortItem item;
                    item.expr = std::move(si.expr);
                    item.ascending = (si.direction == cypher::OrderBy::Direction::ASC);
                    sort_items.push_back(std::move(item));
                }

                // Top-N annotation (optimizer/normalization): the constant
                // LIMIT/SKIP window was fused into the Sort before CBO and the
                // window nodes were removed from the logical tree. Lowering only
                // instantiates the bounded operator; it never infers the window
                // from the surrounding plan shape.
                if (v.top_n.has_value()) {
                    std::vector<TopNPhysicalOp::SortItem> topn_items;
                    topn_items.reserve(sort_items.size());
                    for (auto& item : sort_items)
                        topn_items.push_back(TopNPhysicalOp::SortItem{std::move(item.expr), item.ascending});
                    const auto limit_rows = static_cast<size_t>(
                        std::min<uint64_t>(v.top_n->capacity - v.top_n->offset, std::numeric_limits<size_t>::max()));
                    const auto skip_rows =
                        static_cast<size_t>(std::min<uint64_t>(v.top_n->offset, std::numeric_limits<size_t>::max()));
                    auto result = std::make_unique<TopNPhysicalOp>(std::move(topn_items), limit_rows, skip_rows,
                                                                   std::move(cr.op), v.input_ordered_prefix);
                    // P9a: optimizer/analysis decided a dynamic boundary for
                    // this TopN; lowering only wires the shared runtime state.
                    if (auto boundary = ctx.topn_boundary_by_sort.find(&op);
                        boundary != ctx.topn_boundary_by_sort.end())
                        result->setTopNBoundary(boundary->second.state);
                    result->setEvalContext(ctx.eval_ctx);
                    return PlanOperatorResult{std::move(result), std::move(cr.output_schema),
                                              std::move(cr.output_types), std::move(cr.slot_layout)};
                }

                auto result = std::make_unique<SortPhysicalOp>(std::move(sort_items), std::move(cr.op));
                result->setEvalContext(ctx.eval_ctx);
                return PlanOperatorResult{std::move(result), std::move(cr.output_schema), std::move(cr.output_types),
                                          std::move(cr.slot_layout)};

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSkipOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                // Absorbed by the Top-N annotation (normalization): the bounded
                // operator applies the offset while emitting, so lowering must
                // not skip again.
                if (v.absorbed_by_top_n)
                    return asFamily(planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred));

                auto child_result = planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                auto cr = extractChildResult(std::move(child_result));
                auto result = std::make_unique<SkipPhysicalOp>(v.constant, std::move(v.expr), std::move(cr.op));
                return PlanOperatorResult{std::move(result), std::move(cr.output_schema), std::move(cr.output_types),
                                          std::move(cr.slot_layout)};

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLimitOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                // The Top-N annotation already enforces LIMIT (+SKIP) at the
                // Sort boundary; the LIMIT node is not instantiated.
                const bool topn_absorbed = v.absorbed_by_top_n;

                // LIMIT-boundary split:
                //   LIMIT(Project(Sort/Filter(...)))
                //   -> Project(LateMaterialize(LIMIT(Sort/Filter(...))))
                // The Project only reshapes rows (no row-count effect), so
                // moving it above LIMIT is semantics-preserving. Columns
                // consumed only by the Project (content/imageFile/names, …)
                // are deferred and materialized for the surviving rows only.
                if (auto* pp = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&v.child); pp && *pp) {
                    auto& project = **pp;
                    // The per-LIMIT split is computed by
                    // optimizer::buildExtractionPlans; lowering only looks
                    // the boundary up (late-materialization design,
                    // Ownership invariant).
                    const auto defer_it = ctx.split_pe_plans.limit_deferrals.find(&v);
                    const std::unordered_set<binder::SlotId> limit_deferred =
                        defer_it == ctx.split_pe_plans.limit_deferrals.end() ? std::unordered_set<binder::SlotId>{}
                                                                             : defer_it->second;
                    if (!limit_deferred.empty()) {
                        auto child_result = planBoundOperator(project.child, store, meta, ctx, input_schema,
                                                              input_types, &limit_deferred);
                        if (std::holds_alternative<std::string>(child_result))
                            return std::get<std::string>(child_result);
                        auto cr = extractChildResult(std::move(child_result));
                        if (!topn_absorbed) {
                            auto limit_op =
                                std::make_unique<LimitPhysicalOp>(v.constant, std::move(v.expr), std::move(cr.op));
                            cr = extractChildResult(PlanOperatorResult{std::move(limit_op), std::move(cr.output_schema),
                                                                       std::move(cr.output_types),
                                                                       std::move(cr.slot_layout)});
                        }
                        auto lm_result = materializeDeferredAfterLimit(std::move(cr), ctx, limit_deferred, store);
                        auto lm_cr = extractChildResult(std::move(lm_result));
                        lm_cr = maybeWrapEndpointRef(std::move(lm_cr), v.child, store, ctx);
                        return planProjectOperator(project, std::move(lm_cr), ctx);
                    }
                }
                if (topn_absorbed)
                    return asFamily(planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred));
                auto child_result = planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                auto cr = extractChildResult(std::move(child_result));
                auto result = std::make_unique<LimitPhysicalOp>(v.constant, std::move(v.expr), std::move(cr.op));
                return PlanOperatorResult{std::move(result), std::move(cr.output_schema), std::move(cr.output_types),
                                          std::move(cr.slot_layout)};

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDistinctOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                auto child_result = planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                auto cr = extractChildResult(std::move(child_result));
                auto result = std::make_unique<DistinctPhysicalOp>(std::move(cr.op));
                return PlanOperatorResult{std::move(result), std::move(cr.output_schema), std::move(cr.output_types),
                                          std::move(cr.slot_layout)};

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnionOp>>) {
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
                auto right_result =
                    planBoundOperator(v.right, store, meta, ctx, right_input_schema, right_input_types, deferred);
                if (std::holds_alternative<std::string>(right_result))
                    return std::get<std::string>(right_result);
                auto rr = extractChildResult(std::move(right_result));

                // Both sides must have the same number of columns
                if (lr.output_schema.size() != rr.output_schema.size())
                    return std::string("UNION requires both sides to have the same number of columns");

                auto result = std::make_unique<UnionPhysicalOp>(v.all, std::move(lr.op), std::move(rr.op));
                auto output_types = lr.output_types;

                if (!v.all) {
                    // UNION (without ALL) requires deduplication
                    auto distinct = std::make_unique<DistinctPhysicalOp>(std::move(result));
                    return PlanOperatorResult{std::move(distinct), std::move(lr.output_schema), std::move(output_types),
                                              std::move(lr.slot_layout)};
                }

                return PlanOperatorResult{std::move(result), std::move(lr.output_schema), std::move(output_types),
                                          std::move(lr.slot_layout)};

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                auto child_result = planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                auto cr = extractChildResult(std::move(child_result));
                cr = maybeWrapEndpointRef(std::move(cr), op, store, ctx);
                auto child_op = std::move(cr.op);
                auto child_schema = std::move(cr.output_schema);
                auto output_types = std::move(cr.output_types);

                // The unwind variable is appended AFTER all child columns
                // (which may include PE-appended columns not present at
                // bind time). The binder's variable_column_index is stale
                // in the presence of PE — use the actual child column count
                // as the new column's physical index.
                uint32_t unwind_col_index = static_cast<uint32_t>(child_schema.size());

                Schema output_schema = child_schema;
                output_schema.push_back(v.variable);

                // Type the element column when the list's element type is a
                // representation-stable scalar. This lets downstream operators
                // (aggregates, filters, projections) stay on typed kernels for
                // e.g. UNWIND range(...) instead of falling back to Value reads.
                // DOUBLE stays ANY: merge(INT64, DOUBLE) binds a mixed literal
                // as DOUBLE while its elements keep their int/double variants,
                // and coercion here would change those values.
                binder::BoundType unwind_elem_type = binder::BoundType::Any();
                const auto& unwind_list_type = getBoundExprType(v.list_expr);
                if (unwind_list_type.kind == binder::BoundTypeKind::LIST && unwind_list_type.element_type) {
                    const auto elem_kind = unwind_list_type.element_type->kind;
                    if (elem_kind == binder::BoundTypeKind::INT64 || elem_kind == binder::BoundTypeKind::BOOL ||
                        elem_kind == binder::BoundTypeKind::STRING)
                        unwind_elem_type = binder::BoundType::clone(*unwind_list_type.element_type);
                }
                output_types.push_back(unwind_elem_type);

                std::vector<binder::BoundType> unwind_types = output_types;
                auto result = std::make_unique<UnwindPhysicalOp>(std::move(v.list_expr), unwind_col_index,
                                                                 std::move(unwind_elem_type), std::move(child_schema),
                                                                 std::move(unwind_types), std::move(child_op));
                result->setEvalContext(ctx.eval_ctx);
                TupleSlotLayout unwind_layout = cr.slot_layout;
                if (v.variable_slot_id != binder::INVALID_SLOT_ID)
                    unwind_layout.append(v.variable_slot_id);
                else
                    unwind_layout.append(userSlotForColumn(ctx, v.variable));
                return PlanOperatorResult{std::move(result), std::move(output_schema), std::move(output_types),
                                          std::move(unwind_layout)};

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>) {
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

                if (v.correlation.empty())
                    return std::string("PatternComprehensionApply: empty correlation is unsupported (requires at "
                                       "least one outer variable)");

                // Locate the CorrelatedSourcePhysicalOp leaf in the right sub-plan.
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
                    return std::string(
                        "PatternComprehensionApply: CorrelatedSourcePhysicalOp not found in right sub-plan");

                // Resolve left side correlation slots to physical column positions.
                std::vector<uint32_t> left_corr_cols;
                left_corr_cols.reserve(v.correlation.size());
                for (size_t ci = 0; ci < v.correlation.size(); ++ci) {
                    const auto& corr = v.correlation[ci];
                    int pos = static_cast<int>(corr.left_column);
                    if (pos < 0 || static_cast<size_t>(pos) >= lr.output_schema.size() ||
                        lr.output_schema[pos] != corr.left_var)
                        pos = lr.slot_layout.getColumnIndex(corr.left_slot);
                    if (pos < 0 && ci < lr.output_schema.size())
                        pos = static_cast<int>(ci);
                    if (pos < 0 || static_cast<size_t>(pos) >= lr.output_schema.size()) {
                        return std::string("PatternComprehensionApply: left slot " + std::to_string(corr.left_slot) +
                                           " not found in left slot layout (size " +
                                           std::to_string(lr.slot_layout.size()) + ")");
                    }
                    left_corr_cols.push_back(static_cast<uint32_t>(pos));
                }
                // Output schema: left columns + one LIST column per output.
                std::vector<binder::BoundType> list_elem_types;
                list_elem_types.reserve(v.outputs.size());
                Schema output_schema = lr.output_schema;
                std::vector<binder::BoundType> output_types = lr.output_types;
                TupleSlotLayout out_layout = lr.slot_layout;
                for (auto& out : v.outputs) {
                    binder::BoundType list_t = binder::BoundType::List(out.element_type);
                    output_schema.push_back(out.name);
                    output_types.push_back(list_t);
                    list_elem_types.push_back(out.element_type);
                    out_layout.append(out.slot_id);
                }

                std::vector<binder::SlotId> output_slots;
                output_slots.reserve(v.outputs.size());
                for (const auto& out : v.outputs)
                    output_slots.push_back(out.slot_id);
                int batch_column = v.batch_enabled ? findColumn(rr.output_schema, v.batch_var) : -1;
                // "binder puts the batch key first" only holds when the right
                // side actually emits a batch column plus a list column. An
                // outer list-comprehension collect collapses the batch key
                // (groupBy=[]), leaving a single list column; treating that
                // column as the batch key made the list column index 1 and the
                // whole comprehension read past the schema (silently empty).
                if (v.batch_enabled && batch_column < 0 && rr.output_schema.size() >= 2)
                    batch_column = 0;
                const bool batch = batch_column >= 0 && !v.existence_only;
                const size_t list_column_start = batch_column >= 0 ? static_cast<size_t>(batch_column) + 1 : 0;
                auto result = std::make_unique<PatternComprehensionApplyPhysicalOp>(
                    std::move(lr.op), std::move(rr.op), correlated, std::move(left_corr_cols),
                    std::move(list_elem_types), batch, static_cast<size_t>(batch_column >= 0 ? batch_column : 0),
                    list_column_start);
                result->setOutputSlots(std::move(output_slots));
                // Existence-derived comprehensions (`NOT (a)-[:R]-(b)`,
                // `EXISTS { ... }`, `WHERE (a)-->(b)`) are consumed only as
                // `size(list) > 0`, so the operator may stop at the first
                // correlated match instead of collecting every one of them.
                result->setExistenceOnly(v.existence_only);
                result->setEvalContext(ctx.eval_ctx);
                return PlanOperatorResult{std::move(result), std::move(output_schema), std::move(output_types),
                                          std::move(out_layout)};

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionForkOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                auto left_result = planBoundOperator(v.left, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(left_result))
                    return std::get<std::string>(left_result);
                auto lr = extractChildResult(std::move(left_result));
                ensureSlotLayout(lr, ctx);

                // The anchor and the branch tails are lateral correlated
                // sub-plans: each is planned with its own demand model, exactly
                // like the right side of a PatternComprehensionApply.
                Schema sub_input_schema;
                std::vector<binder::BoundType> sub_input_types;
                auto anchor_result =
                    planBoundOperator(v.anchor, store, meta, ctx, sub_input_schema, sub_input_types, nullptr);
                if (std::holds_alternative<std::string>(anchor_result))
                    return std::get<std::string>(anchor_result);
                auto ar = extractChildResult(std::move(anchor_result));

                if (v.correlation.empty())
                    return std::string("PatternComprehensionFork: empty correlation is unsupported");
                if (v.branches.size() != v.outputs.size())
                    return std::string("PatternComprehensionFork: branch/output count mismatch");

                CorrelatedSourcePhysicalOp* anchor_source = findPhysicalCorrelatedSource(ar.op.get());
                if (anchor_source == nullptr)
                    return std::string("PatternComprehensionFork: no CorrelatedSource in anchor sub-plan");
                auto* anchor_leaf = findForkBranchSource(v.anchor);
                if (anchor_leaf == nullptr)
                    return std::string("PatternComprehensionFork: no correlated source in anchor sub-plan");

                // The anchor's injected-value plan comes from the anchor
                // sub-plan's own source schema: every correlated-source column
                // is either fed by a left output column (resolved by
                // name/slot) or is the batch key (-1). Deriving it from the
                // schema means the column order cannot drift from what the
                // anchor pipeline expects.
                std::vector<int32_t> anchor_value_columns;
                anchor_value_columns.reserve(anchor_leaf->variables.size());
                for (const auto& var : anchor_leaf->variables) {
                    if (!v.batch_var.empty() && var == v.batch_var) {
                        anchor_value_columns.push_back(-1); // batch index
                        continue;
                    }
                    int pos = -1;
                    for (const auto& corr : v.correlation) {
                        if (corr.left_var != var)
                            continue;
                        pos = static_cast<int>(corr.left_column);
                        if (pos < 0 || static_cast<size_t>(pos) >= lr.output_schema.size() ||
                            lr.output_schema[pos] != corr.left_var)
                            pos = lr.slot_layout.getColumnIndex(corr.left_slot);
                        if (pos < 0)
                            pos = findColumn(lr.output_schema, corr.left_var);
                        break;
                    }
                    if (pos < 0)
                        pos = findColumn(lr.output_schema, var);
                    if (pos < 0)
                        return std::string("PatternComprehensionFork: anchor source column '" + var +
                                           "' is not correlated from the left input");
                    anchor_value_columns.push_back(pos);
                }

                // Plan every branch against the anchor's output schema. The
                // branch leaf was planned with an empty schema; filling it in
                // here lets the branch's filter/project/collect resolve the
                // replayed columns through their SlotIds.
                std::vector<std::unique_ptr<PhysicalOperator>> branch_ops;
                std::vector<CorrelatedSourcePhysicalOp*> branch_sources;
                std::vector<int> branch_batch_cols;
                std::vector<size_t> branch_list_cols;
                branch_ops.reserve(v.branches.size());
                branch_sources.reserve(v.branches.size());
                branch_batch_cols.reserve(v.branches.size());
                branch_list_cols.reserve(v.branches.size());
                for (auto& branch : v.branches) {
                    auto* leaf = findForkBranchSource(branch);
                    if (leaf == nullptr)
                        return std::string("PatternComprehensionFork: branch has no correlated source leaf");
                    leaf->variables = ar.output_schema;
                    leaf->types = ar.output_types;
                    leaf->column_indices.resize(ar.output_schema.size());
                    for (size_t i = 0; i < leaf->column_indices.size(); ++i)
                        leaf->column_indices[i] = static_cast<uint32_t>(i);
                    leaf->slot_ids.clear();
                    leaf->slot_ids.reserve(ar.output_schema.size());
                    for (size_t i = 0; i < ar.output_schema.size(); ++i)
                        leaf->slot_ids.push_back(ar.slot_layout.slotAt(i));

                    auto branch_result =
                        planBoundOperator(branch, store, meta, ctx, sub_input_schema, sub_input_types, nullptr);
                    if (std::holds_alternative<std::string>(branch_result))
                        return std::get<std::string>(branch_result);
                    auto br = extractChildResult(std::move(branch_result));
                    CorrelatedSourcePhysicalOp* branch_source = findPhysicalCorrelatedSource(br.op.get());
                    if (branch_source == nullptr)
                        return std::string("PatternComprehensionFork: branch has no correlated source");
                    int batch_col = v.batch_enabled ? findColumn(br.output_schema, v.batch_var) : -1;
                    size_t list_col = batch_col >= 0 ? static_cast<size_t>(batch_col) + 1 : 0;
                    if (list_col >= br.output_schema.size())
                        list_col = br.output_schema.empty() ? 0 : br.output_schema.size() - 1;
                    branch_sources.push_back(branch_source);
                    branch_batch_cols.push_back(batch_col);
                    branch_list_cols.push_back(list_col);
                    branch_ops.push_back(std::move(br.op));
                }

                // Output schema: left columns + one LIST column per branch.
                std::vector<binder::BoundType> list_elem_types;
                list_elem_types.reserve(v.outputs.size());
                Schema output_schema = lr.output_schema;
                std::vector<binder::BoundType> output_types = lr.output_types;
                TupleSlotLayout out_layout = lr.slot_layout;
                std::vector<binder::SlotId> output_slots;
                output_slots.reserve(v.outputs.size());
                for (auto& out : v.outputs) {
                    output_schema.push_back(out.name);
                    output_types.push_back(binder::BoundType::List(out.element_type));
                    list_elem_types.push_back(out.element_type);
                    out_layout.append(out.slot_id);
                    output_slots.push_back(out.slot_id);
                }

                auto result = std::make_unique<PatternComprehensionForkPhysicalOp>(
                    std::move(lr.op), std::move(ar.op), anchor_source, std::move(branch_ops), std::move(branch_sources),
                    std::move(anchor_value_columns), std::move(list_elem_types), std::move(branch_batch_cols),
                    std::move(branch_list_cols));
                result->setOutputSlots(std::move(output_slots));
                result->setEvalContext(ctx.eval_ctx);
                return PlanOperatorResult{std::move(result), std::move(output_schema), std::move(output_types),
                                          std::move(out_layout)};

            } else {
                return NotHandled{};
            }
        },
        op);
}

} // namespace compute
} // namespace eugraph
