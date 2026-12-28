#include "query/physical_plan/planner/physical_planner.hpp"

#include "query/physical_plan/planner/plan_internal.hpp"

namespace eugraph {
namespace compute {

FamilyResult PhysicalPlanner::planExpandOperator(binder::BoundLogicalOperator& op, IAsyncGraphDataStore& store,
                                                 IAsyncGraphMetaStore& meta, PlanContext& ctx,
                                                 const Schema& input_schema,
                                                 const std::vector<binder::BoundType>& input_types,
                                                 const DeferredSlotSet* deferred) {
    return std::visit(
        [&](auto& val) -> FamilyResult {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                // Full-edge-scan strategy is decided by optimizer/analysis.
                // The access path replaces the child scan entirely: instantiate
                // a childless Expand, so no dead AllNodeScan appears in EXPLAIN
                // and no work is planned for a subtree that will not run.
                if (auto full = ctx.expand_strategy.full_edge_scan_labels.find(&v);
                    full != ctx.expand_strategy.full_edge_scan_labels.end()) {
                    Schema output_schema{v.src_variable, v.edge_variable, v.dst_variable};
                    std::vector<binder::BoundType> output_types{
                        binder::BoundType::VertexRef(), binder::BoundType::EdgeKey(), binder::BoundType::VertexRef()};
                    uint64_t dst_label_fetch_budget = optimizer::kUnknownDstLabelFetchBudget;
                    if (auto it = ctx.expand_strategy.dst_label_fetch_budget.find(&v);
                        it != ctx.expand_strategy.dst_label_fetch_budget.end())
                        dst_label_fetch_budget = it->second;
                    auto result = std::make_unique<ExpandPhysicalOp>(
                        v.src_variable, v.dst_variable, v.edge_variable, std::nullopt, v.direction, store, Schema{},
                        std::move(output_types), nullptr, std::unordered_map<LabelId, std::vector<uint16_t>>{},
                        std::vector<uint16_t>{}, v.dst_label_ids, false, false, -1, -1, full->second, true, false,
                        v.all_edge_labels, false, dst_label_fetch_budget, ctx.read_only);
                    result->setEvalContext(ctx.eval_ctx);
                    // Schema is [src, edge, dst]; publish the binder slots that
                    // correspond to those three bindings (the leaf has no child
                    // layout to inherit).
                    TupleSlotLayout full_layout;
                    full_layout.append(v.src_slot_id != binder::INVALID_SLOT_ID
                                           ? v.src_slot_id
                                           : userSlotForColumn(ctx, v.src_variable));
                    if (!v.edge_variable.empty())
                        full_layout.append(v.edge_slot_id != binder::INVALID_SLOT_ID
                                               ? v.edge_slot_id
                                               : userSlotForColumn(ctx, v.edge_variable));
                    full_layout.append(v.dst_slot_id != binder::INVALID_SLOT_ID
                                           ? v.dst_slot_id
                                           : userSlotForColumn(ctx, v.dst_variable));
                    auto plan_result = PlanOperatorResult{
                        std::move(result), std::move(output_schema),
                        std::vector<binder::BoundType>{binder::BoundType::VertexRef(), binder::BoundType::EdgeKey(),
                                                       binder::BoundType::VertexRef()},
                        std::move(full_layout)};
                    return dispatchProjectionExtract(std::move(plan_result), store, ctx, false, deferred);
                }

                auto child_result = planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                auto cr = extractChildResult(std::move(child_result));
                cr = maybeWrapEndpointRef(std::move(cr), op, store, ctx);
                auto child_op = std::move(cr.op);
                auto child_schema = std::move(cr.output_schema);
                auto output_types = std::move(cr.output_types);

                std::optional<std::vector<EdgeLabelId>> label_filters;
                if (!v.all_edge_labels)
                    label_filters = v.edge_label_ids;

                int edge_existing = v.edge_variable.empty() ? -1 : findColumn(child_schema, v.edge_variable);
                int dst_existing = v.dst_variable.empty() ? -1 : findColumn(child_schema, v.dst_variable);
                bool edge_bound = edge_existing >= 0;
                bool dst_bound = dst_existing >= 0;
                if (v.all_edge_labels && dst_bound && !label_filters.has_value()) {
                    // Undirected same-endpoint patterns need the exact
                    // {src}{dir}{label}{neighbor} seek to preserve self-loop
                    // semantics. Expand's generic unlabelled scan would
                    // visit OUT and IN separately without that dedup.
                    std::vector<EdgeLabelId> labels;
                    labels.reserve(ctx.edge_label_defs.size());
                    for (const auto& [lid, def] : ctx.edge_label_defs)
                        labels.push_back(lid);
                    label_filters = std::move(labels);
                }

                Schema output_schema = child_schema;
                if (!v.edge_variable.empty() && !edge_bound) {
                    output_schema.push_back(v.edge_variable);
                    output_types.push_back(binder::BoundType::EdgeKey());
                }
                if (!v.dst_variable.empty() && !dst_bound) {
                    output_schema.push_back(v.dst_variable);
                    output_types.push_back(binder::BoundType::VertexRef());
                }

                // Append-only layout: child slots + the columns this Expand
                // introduces, in schema order (edge then dst). The slots are
                // binder-owned; resolving them by name would pick the *other*
                // binding when the same variable name is shadowed.
                TupleSlotLayout expand_layout = cr.slot_layout;
                if (expand_layout.size() != child_schema.size())
                    expand_layout = makeSlotLayout(child_schema, ctx);
                if (!v.edge_variable.empty() && !edge_bound) {
                    expand_layout.append(v.edge_slot_id != binder::INVALID_SLOT_ID
                                             ? v.edge_slot_id
                                             : userSlotForColumn(ctx, v.edge_variable));
                }
                if (!v.dst_variable.empty() && !dst_bound) {
                    expand_layout.append(v.dst_slot_id != binder::INVALID_SLOT_ID
                                             ? v.dst_slot_id
                                             : userSlotForColumn(ctx, v.dst_variable));
                }
                const bool all_edge_labels = v.all_edge_labels;
                // Neighbor-cache and destination-label strategies are
                // decided by optimizer/analysis (`analyzeExpandStrategy`);
                // lowering only forwards them.
                const bool cache_neighbors = ctx.expand_strategy.neighbor_cache.contains(&v);
                uint64_t dst_label_fetch_budget = optimizer::kUnknownDstLabelFetchBudget;
                if (auto it = ctx.expand_strategy.dst_label_fetch_budget.find(&v);
                    it != ctx.expand_strategy.dst_label_fetch_budget.end())
                    dst_label_fetch_budget = it->second;
                auto result = std::make_unique<ExpandPhysicalOp>(
                    v.src_variable, v.dst_variable, v.edge_variable, std::move(label_filters), v.direction, store,
                    std::move(child_schema), std::vector<binder::BoundType>(output_types), std::move(child_op),
                    std::unordered_map<LabelId, std::vector<uint16_t>>{}, std::vector<uint16_t>{}, v.dst_label_ids,
                    dst_bound, edge_bound, dst_existing, edge_existing, std::vector<EdgeLabelId>{}, false,
                    cache_neighbors, all_edge_labels, v.probe_bound_dst, dst_label_fetch_budget, ctx.read_only);
                ExpandPhysicalOp* expand_op = result.get();
                if (!dst_bound) {
                    // Destination-property pre-filter descriptor. The Filter
                    // and its property demand are untouched (Phase 1); the
                    // operator executes the already-decided comparison.
                    bool pushed_attached = false;
                    if (auto pushed = ctx.expand_strategy.pushed_predicates.find(&v);
                        pushed != ctx.expand_strategy.pushed_predicates.end()) {
                        result->setPushedPredicate(pushed->second);
                        pushed_attached = true;
                    }
                    // P9a: the dynamic TopN boundary shares the same property
                    // read as the pushed predicate; only attach when that
                    // predicate is actually active on this Expand.
                    if (pushed_attached) {
                        if (auto boundary = ctx.topn_boundary_by_producer.find(&op);
                            boundary != ctx.topn_boundary_by_producer.end() &&
                            boundary->second.producer_kind == optimizer::TopKBoundaryProducerKind::Expand)
                            result->setTopNBoundary(boundary->second.state);
                    }
                }
                // Input index for a PE directly above this Expand.
                int expand_dst_col = -1;
                for (size_t ci = 0; ci < output_schema.size(); ++ci) {
                    if (output_schema[ci] == v.dst_variable) {
                        expand_dst_col = static_cast<int>(ci);
                        break;
                    }
                }
                result->setEvalContext(ctx.eval_ctx);
                auto plan_result = PlanOperatorResult{std::move(result), std::move(output_schema),
                                                      std::move(output_types), std::move(expand_layout)};
                plan_result = dispatchProjectionExtract(std::move(plan_result), store, ctx, false, deferred);
                // Deferred destination-label check: when the PE directly above
                // this Expand materialises the dst vertex through a coalesce
                // spec, it can load labels in the same prefix scan and drop
                // non-matching rows. Whether the label set is broad enough is
                // optimizer/analysis's call; lowering only checks that the PE
                // is directly above and can attach the filter (P2 will move
                // that boundary itself into the plan).
                if (ctx.expand_strategy.defer_dst_label_filter.contains(&v) && !dst_bound && expand_dst_col >= 0) {
                    bool attached = false;
                    auto* pe = dynamic_cast<ProjectionExtractPhysicalOp*>(plan_result.op.get());
                    if (pe)
                        attached = pe->setRequiredLabels(static_cast<size_t>(expand_dst_col), v.dst_label_ids);
                    if (attached)
                        expand_op->clearDstLabelFilter();
                }
                return plan_result;

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                auto child_result = planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                auto cr = extractChildResult(std::move(child_result));
                if (!v.anchor_at_destination)
                    cr = maybeWrapEndpointRef(std::move(cr), op, store, ctx);
                auto child_op = std::move(cr.op);
                auto child_schema = std::move(cr.output_schema);
                auto output_types = std::move(cr.output_types);

                std::optional<std::vector<EdgeLabelId>> label_filters;
                if (!v.all_edge_labels)
                    label_filters = v.edge_label_ids;

                if (v.anchor_at_destination) {
                    // Optimizer descriptor (docs: varlen-direction-cbo-design.md):
                    // the child binds the pattern destination and the traversal
                    // starts there. Emit the canonical schema [src, dst] so
                    // parents keep binder column positions without a Project.
                    if (child_schema.size() != 1 || child_schema[0] != v.src_variable)
                        return std::string("VarLenExpand: anchored child must bind exactly the anchor variable '" +
                                           v.src_variable + "'");
                    if (!v.path_variable.empty() || !v.edge_variable.empty() || v.bound_edge_list)
                        return std::string("VarLenExpand: anchored direction does not support path/edge outputs");

                    // Canonical binder order: [reached (pattern src), anchor (pattern dst)].
                    Schema anchored_schema{v.dst_variable, v.src_variable};
                    std::vector<binder::BoundType> anchored_types{binder::BoundType::VertexRef(),
                                                                  binder::BoundType::VertexRef()};
                    TupleSlotLayout anchored_layout;
                    anchored_layout.append(v.dst_slot_id != binder::INVALID_SLOT_ID
                                               ? v.dst_slot_id
                                               : userSlotForColumn(ctx, v.dst_variable));
                    anchored_layout.append(v.src_slot_id != binder::INVALID_SLOT_ID
                                               ? v.src_slot_id
                                               : userSlotForColumn(ctx, v.src_variable));
                    auto result = std::make_unique<VarLenExpandPhysicalOp>(
                        v.src_variable, // traversal start = the bound anchor (pattern dst)
                        v.dst_variable, // reached endpoint = pattern src (introduced here)
                        std::move(label_filters),
                        v.direction, // the rule already wrote the reverse traversal direction
                        v.min_hops, v.max_hops, store, std::move(child_schema), std::move(anchored_types),
                        std::move(child_op), std::unordered_map<LabelId, std::vector<uint16_t>>{}, std::string{},
                        std::string{}, v.edge_prop_filters, v.edge_prop_filter_exprs, v.dst_label_ids,
                        /*dst_bound=*/false, /*dst_col_idx=*/-1, /*edge_list_bound=*/false,
                        /*edge_list_col_idx=*/-1, std::string{}, /*prev_edge_col_idx=*/-1,
                        /*dst_label_missing=*/false, /*src_filter_index_id=*/0, PropertyValue{},
                        /*dst_filter_index_id=*/0, PropertyValue{}, /*anchored_output=*/true, ctx.schema,
                        /*path_topology_only=*/false, /*edge_list_unused=*/false, v.prune_unique_endpoints,
                        v.path_node_predicate, v.path_node_loop_column, v.path_node_intermediate_only, ctx.read_only);
                    result->setEvalContext(ctx.eval_ctx);
                    auto plan_result = PlanOperatorResult{
                        std::move(result), std::move(anchored_schema),
                        std::vector<binder::BoundType>{binder::BoundType::VertexRef(), binder::BoundType::VertexRef()},
                        std::move(anchored_layout)};
                    plan_result = dispatchProjectionExtract(std::move(plan_result), store, ctx, false, deferred);
                    return plan_result;
                }

                int dst_existing = v.dst_variable.empty() ? -1 : findColumn(child_schema, v.dst_variable);
                bool dst_bound = dst_existing >= 0;
                if (v.all_edge_labels && dst_bound && !label_filters.has_value()) {
                    std::vector<EdgeLabelId> labels;
                    labels.reserve(ctx.edge_label_defs.size());
                    for (const auto& [lid, def] : ctx.edge_label_defs)
                        labels.push_back(lid);
                    label_filters = std::move(labels);
                }

                int edge_list_existing = -1;
                if (v.bound_edge_list) {
                    edge_list_existing = findColumn(child_schema, v.edge_variable);
                    if (edge_list_existing < 0) {
                        return std::string("VarLenExpand: bound edge list '" + v.edge_variable +
                                           "' not found in child schema");
                    }
                }

                Schema output_schema = child_schema;
                if (!dst_bound) {
                    output_schema.push_back(v.dst_variable);
                    output_types.push_back(binder::BoundType::VertexRef());
                }

                // P1: add PATH column if path variable is set
                if (!v.path_variable.empty()) {
                    output_schema.push_back(v.path_variable);
                    output_types.push_back(v.path_topology_only ? binder::BoundType::PathTopology()
                                                                : binder::BoundType::Path());
                }
                // P2: add LIST<EDGE> column unless the edge variable is a
                // bound input list (already present in child schema).
                if (!v.edge_variable.empty() && !v.bound_edge_list) {
                    output_schema.push_back(v.edge_variable);
                    output_types.push_back(binder::BoundType::List(binder::BoundType::Edge()));
                }

                int prev_edge_existing = -1;
                if (!v.prev_edge_var.empty()) {
                    prev_edge_existing = findColumn(child_schema, v.prev_edge_var);
                    if (prev_edge_existing < 0)
                        return std::string("VarLenExpand: previous edge '" + v.prev_edge_var +
                                           "' not found in child schema");
                }

                if (v.shortest_path || v.all_shortest_paths) {
                    // The batch strategy is a ChosenPlan attribute produced by
                    // ImplVarLenExpandRule; lowering only forwards it (RBO has
                    // no chosen plan and therefore keeps the per-row default).
                    bool batch_shortest_path = false;
                    if (auto it = ctx.chosen_varlen_batch.find(&v); it != ctx.chosen_varlen_batch.end())
                        batch_shortest_path = it->second;
                    // Publish the same append-only layout as the generic VLE:
                    // child slots + dst (if introduced here) + path. Leaving it
                    // empty made ExpressionCompiler fall back to the global
                    // name map for every downstream reference.
                    TupleSlotLayout sp_layout = cr.slot_layout;
                    if (sp_layout.size() != child_schema.size())
                        sp_layout = makeSlotLayout(child_schema, ctx);
                    if (!dst_bound) {
                        sp_layout.append(v.dst_slot_id != binder::INVALID_SLOT_ID
                                             ? v.dst_slot_id
                                             : userSlotForColumn(ctx, v.dst_variable));
                    }
                    if (!v.path_variable.empty()) {
                        sp_layout.append(v.path_slot_id != binder::INVALID_SLOT_ID
                                             ? v.path_slot_id
                                             : userSlotForColumn(ctx, v.path_variable));
                    }
                    auto result = std::make_unique<ShortestPathPhysicalOp>(
                        v.src_variable, v.dst_variable, std::move(label_filters), v.direction, v.min_hops, v.max_hops,
                        store, std::move(child_schema), std::move(child_op), v.path_variable, v.path_slot_id,
                        v.all_shortest_paths, v.dst_label_ids, v.dst_label_missing, v.src_filter_index_id,
                        v.src_filter_value, v.dst_filter_index_id, v.dst_filter_value, batch_shortest_path, ctx.schema);
                    auto plan_result = PlanOperatorResult{std::move(result), std::move(output_schema),
                                                          std::move(output_types), std::move(sp_layout)};
                    plan_result = dispatchProjectionExtract(std::move(plan_result), store, ctx, false, deferred);
                    return plan_result;
                }

                // Append-only layout in the same order as output_schema:
                // child columns, then dst (if introduced here), then path,
                // then the edge list. Each appended column's SlotId is
                // binder-owned; a name lookup would re-key a shadowed name.
                TupleSlotLayout vle_layout = cr.slot_layout;
                if (vle_layout.size() != child_schema.size())
                    vle_layout = makeSlotLayout(child_schema, ctx);
                if (!dst_bound) {
                    vle_layout.append(v.dst_slot_id != binder::INVALID_SLOT_ID
                                          ? v.dst_slot_id
                                          : userSlotForColumn(ctx, v.dst_variable));
                }
                if (!v.path_variable.empty()) {
                    vle_layout.append(v.path_slot_id != binder::INVALID_SLOT_ID
                                          ? v.path_slot_id
                                          : userSlotForColumn(ctx, v.path_variable));
                }
                if (!v.edge_variable.empty() && !v.bound_edge_list) {
                    vle_layout.append(v.edge_slot_id != binder::INVALID_SLOT_ID
                                          ? v.edge_slot_id
                                          : userSlotForColumn(ctx, v.edge_variable));
                }
                auto result = std::make_unique<VarLenExpandPhysicalOp>(
                    v.src_variable, v.dst_variable, std::move(label_filters), v.direction, v.min_hops, v.max_hops,
                    store, std::move(child_schema), std::vector<binder::BoundType>(output_types), std::move(child_op),
                    std::unordered_map<LabelId, std::vector<uint16_t>>{}, v.path_variable, v.edge_variable,
                    v.edge_prop_filters, v.edge_prop_filter_exprs, v.dst_label_ids, dst_bound, dst_existing,
                    v.bound_edge_list, edge_list_existing, v.prev_edge_var, prev_edge_existing, v.dst_label_missing,
                    v.src_filter_index_id, v.src_filter_value, v.dst_filter_index_id, v.dst_filter_value,
                    /*anchored_output=*/false, ctx.schema, v.path_topology_only, v.edge_list_unused,
                    v.prune_unique_endpoints, v.path_node_predicate, v.path_node_loop_column,
                    v.path_node_intermediate_only, ctx.read_only);
                result->setEvalContext(ctx.eval_ctx);
                auto plan_result = PlanOperatorResult{std::move(result), std::move(output_schema),
                                                      std::move(output_types), std::move(vle_layout)};
                // Phase D: VarLenExpand outputs VertexRef for dst; ProjectionExtract
                // upgrades it (or appends property columns) per downstream requirements.
                plan_result = dispatchProjectionExtract(std::move(plan_result), store, ctx, false, deferred);
                return plan_result;

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPathBuildOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                auto child_result = planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                auto cr = extractChildResult(std::move(child_result));
                auto child_op = std::move(cr.op);
                auto child_schema = std::move(cr.output_schema);
                auto output_types = std::move(cr.output_types);

                Schema output_schema = child_schema;
                output_schema.push_back(v.path_variable);
                output_types.push_back(binder::BoundType::PathTopology());

                auto result = std::make_unique<PathBuildPhysicalOp>(
                    v.path_variable, v.element_variables, std::move(child_schema),
                    std::vector<binder::BoundType>(output_types), std::move(child_op));
                TupleSlotLayout path_layout = makeSlotLayout(output_schema, ctx);
                auto plan_result = PlanOperatorResult{std::move(result), std::move(output_schema),
                                                      std::move(output_types), std::move(path_layout)};
                // Phase D: PathBuild produces PathTopology; upgrade to PathValue for RETURN output.
                plan_result = wrapPathElementPropertyRead(std::move(plan_result), v.path_variable, store);
                return plan_result;

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPathCountOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                auto child_result = planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                auto cr = extractChildResult(std::move(child_result));
                ensureSlotLayout(cr, ctx);
                int src_col = findColumn(cr.output_schema, v.source_variable);
                bool cols_ok = src_col >= 0;
                std::vector<uint32_t> prev_cols;
                for (const auto& name : v.previous_edge_variables) {
                    int c = findColumn(cr.output_schema, name);
                    if (c < 0) {
                        cols_ok = false;
                        break;
                    }
                    prev_cols.push_back(static_cast<uint32_t>(c));
                }
                if (!cols_ok)
                    return std::string("PathCount: unresolved source/edge column");
                Schema output_schema{v.output_name};
                std::vector<binder::BoundType> output_types{binder::BoundType::Int64()};
                TupleSlotLayout layout = makeSlotLayout(output_schema, ctx);
                std::vector<std::string> dst_label_names;
                dst_label_names.reserve(v.dst_label_ids.size());
                for (LabelId label : v.dst_label_ids) {
                    auto it = ctx.label_defs.find(label);
                    dst_label_names.push_back(it != ctx.label_defs.end() ? it->second.name : std::to_string(label));
                }
                auto op = std::make_unique<PathCountPhysicalOp>(
                    std::move(cr.op), store, static_cast<uint32_t>(src_col), std::move(prev_cols), v.edge_label_ids,
                    v.direction, v.dst_label_ids, std::move(dst_label_names), v.edge_reuse_impossible);
                op->setEvalContext(ctx.eval_ctx);
                op->setOutputSchema(output_schema, output_types);
                op->setSlotLayout(layout);
                return PlanOperatorResult{std::move(op), std::move(output_schema), std::move(output_types),
                                          std::move(layout)};

            } else {
                return NotHandled{};
            }
        },
        op);
}

} // namespace compute
} // namespace eugraph
