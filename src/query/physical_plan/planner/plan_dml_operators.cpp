#include "query/physical_plan/planner/physical_planner.hpp"

#include "query/physical_plan/planner/plan_internal.hpp"

namespace eugraph {
namespace compute {

FamilyResult PhysicalPlanner::planDmlOperator(binder::BoundLogicalOperator& op, IAsyncGraphDataStore& store,
                                              IAsyncGraphMetaStore& meta, PlanContext& ctx, const Schema& input_schema,
                                              const std::vector<binder::BoundType>& input_types,
                                              const DeferredSlotSet* deferred) {
    const LabelId anon_id = resolveAnonLabelId(ctx);
    return std::visit(
        [&](auto& val) -> FamilyResult {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                spdlog::info("[Planner] BoundCreateNodeOp: var='{}', label_ids.size()={}, "
                             "label_names.size()={}, pending_props.size()={}",
                             v.variable, v.label_ids.size(), v.label_names.size(), v.pending_props.size());
                std::vector<LabelId> label_ids = v.label_ids;
                // Pass BoundExpressions to the operator for runtime evaluation.
                std::vector<std::pair<LabelId, std::vector<std::pair<uint16_t, binder::BoundExpression>>>>
                    label_prop_exprs;
                for (auto& [lid, props_vec] : v.label_properties) {
                    std::vector<std::pair<uint16_t, binder::BoundExpression>> exprs;
                    for (auto& [pid, expr] : props_vec) {
                        exprs.emplace_back(pid, std::move(expr));
                    }
                    label_prop_exprs.emplace_back(lid, std::move(exprs));
                }

                std::unique_ptr<PhysicalOperator> child;
                Schema child_schema;
                std::vector<binder::BoundType> child_types;
                TupleSlotLayout child_layout;
                if (v.child) {
                    auto child_result =
                        planBoundOperator(*v.child, store, meta, ctx, input_schema, input_types, deferred);
                    if (std::holds_alternative<std::string>(child_result))
                        return std::get<std::string>(child_result);
                    auto cr = extractChildResult(std::move(child_result));
                    child = std::move(cr.op);
                    child_schema = std::move(cr.output_schema);
                    child_types = std::move(cr.output_types);
                    child_layout = std::move(cr.slot_layout);
                }

                // No AlterVertexLabelPhysicalOp — pending_props go to __anon__ via CreateNodePhysicalOp

                auto result = std::make_unique<CreateNodePhysicalOp>(
                    v.variable, std::move(label_ids), std::move(label_prop_exprs), store, meta, std::move(child),
                    *ctx.mutable_label_defs, std::move(v.pending_props), std::move(v.label_names));
                result->setEvalContext(ctx.eval_ctx);
                // Output schema: child columns + vertex column
                Schema node_schema = child_schema;
                std::vector<binder::BoundType> output_types = child_types;
                if (!v.variable.empty()) {
                    node_schema.push_back(v.variable);
                    output_types.push_back(binder::BoundType::Vertex());
                }
                // Inherit child slot layout so upstream Project's slot remapping
                // (e.g. alias → object_slot_id) stays consistent. Only append the
                // new vertex column's slot. Using makeSlotLayout here would re-resolve
                // names via var_slots and lose any alias/internal-slot remapping.
                TupleSlotLayout node_layout = std::move(child_layout);
                if (!v.variable.empty())
                    node_layout.append(userSlotForColumn(ctx, v.variable));
                return PlanOperatorResult{std::move(result), std::move(node_schema), std::move(output_types),
                                          std::move(node_layout)};

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                auto child_result = planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                auto child_cr = extractChildResult(std::move(child_result));
                auto child_op = std::move(child_cr.op);
                auto child_schema = std::move(child_cr.output_schema);
                auto child_types = std::move(child_cr.output_types);

                // Extract property (name, type) from pending_props for schema registration
                std::vector<std::pair<std::string, PropertyType>> pending_prop_defs;
                for (const auto& [name, expr] : v.pending_props) {
                    pending_prop_defs.emplace_back(name, boundExprToPropertyType(expr));
                }

                if (v.label_name.has_value()) {
                    child_op = std::make_unique<CreateEdgeLabelPhysicalOp>(
                        *v.label_name, std::move(pending_prop_defs), meta, store, ctx.edge_label_name_to_id,
                        *ctx.mutable_edge_label_defs, std::move(child_op));
                } else if (v.label_id.has_value() && !v.pending_props.empty()) {
                    auto def_it = ctx.edge_label_defs.find(*v.label_id);
                    if (def_it != ctx.edge_label_defs.end()) {
                        child_op = std::make_unique<AlterEdgeLabelPhysicalOp>(
                            def_it->second.name, std::move(pending_prop_defs), meta, *ctx.mutable_edge_label_defs,
                            std::move(child_op));
                    }
                }

                // Find src/dst column indices from child schema
                size_t src_col = SIZE_MAX, dst_col = SIZE_MAX;
                for (size_t i = 0; i < child_schema.size(); ++i) {
                    if (child_schema[i] == v.src_variable)
                        src_col = i;
                    if (child_schema[i] == v.dst_variable)
                        dst_col = i;
                }

                // Pass BoundExpressions for runtime evaluation.
                std::vector<std::pair<uint16_t, binder::BoundExpression>> prop_exprs;
                for (auto& [pid, expr] : v.properties) {
                    prop_exprs.emplace_back(pid, std::move(expr));
                }

                auto result = std::make_unique<CreateEdgePhysicalOp>(
                    v.variable, src_col, dst_col, v.label_id, std::move(prop_exprs), store, meta,
                    *ctx.mutable_edge_label_defs, v.label_name, ctx.edge_label_name_to_id, std::move(v.pending_props),
                    std::move(child_op));
                result->setEvalContext(ctx.eval_ctx);
                // Output schema: child columns + edge column
                Schema edge_schema = child_schema;
                std::vector<binder::BoundType> edge_types = child_types;
                if (!v.variable.empty()) {
                    edge_schema.push_back(v.variable);
                    edge_types.push_back(binder::BoundType::Edge());
                }
                // Inherit child slot layout (see CreateNode branch for rationale).
                TupleSlotLayout edge_layout = std::move(child_cr.slot_layout);
                if (!v.variable.empty())
                    edge_layout.append(userSlotForColumn(ctx, v.variable));
                return PlanOperatorResult{std::move(result), std::move(edge_schema), std::move(edge_types),
                                          std::move(edge_layout)};

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                auto child_result = planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                auto cr = extractChildResult(std::move(child_result));
                cr = extractChildResult(
                    dispatchProjectionExtract(PlanOperatorResult{std::move(cr.op), std::move(cr.output_schema),
                                                                 std::move(cr.output_types), std::move(cr.slot_layout)},
                                              store, ctx, false, deferred));

                std::vector<SetPhysicalOp::BoundSetItem> items;
                for (auto& si : v.items) {
                    SetPhysicalOp::BoundSetItem bsi;
                    switch (si.kind) {
                    case binder::BoundSetOp::ItemKind::SET_PROPERTY:
                        bsi.kind = cypher::SetItemKind::SET_PROPERTY;
                        break;
                    case binder::BoundSetOp::ItemKind::SET_PROPERTIES:
                        bsi.kind = cypher::SetItemKind::SET_PROPERTIES;
                        break;
                    case binder::BoundSetOp::ItemKind::SET_LABELS:
                        bsi.kind = cypher::SetItemKind::SET_LABELS;
                        break;
                    }
                    bsi.var_name = si.target_variable;
                    bsi.object_col = resolveMutationColumn(ctx, cr.slot_layout, si.target_slot, si.target_variable);
                    bsi.prop_name = si.prop_name;
                    bsi.strong_mode = si.strong_mode;
                    bsi.is_add_assign = si.is_add_assign;
                    bsi.resolved_label_id = si.label_id;
                    bsi.resolved_prop_id = si.prop_id;
                    bsi.label = si.label;
                    if (bsi.label.empty() && si.label_id) {
                        for (auto& [name, id] : ctx.label_name_to_id) {
                            if (id == *si.label_id) {
                                bsi.label = name;
                                break;
                            }
                        }
                    }
                    if (si.value_expr)
                        bsi.value = std::move(si.value_expr);
                    items.push_back(std::move(bsi));
                }

                auto result = std::make_unique<SetPhysicalOp>(std::move(items), cr.output_schema, store, meta,
                                                              *ctx.mutable_label_defs, *ctx.mutable_edge_label_defs,
                                                              ctx.label_name_to_id, anon_id, std::move(cr.op));
                result->setEvalContext(ctx.eval_ctx);
                return PlanOperatorResult{std::move(result), std::move(cr.output_schema), std::move(cr.output_types),
                                          std::move(cr.slot_layout)};

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundRemoveOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                auto child_result = planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                auto cr = extractChildResult(std::move(child_result));
                cr = extractChildResult(
                    dispatchProjectionExtract(PlanOperatorResult{std::move(cr.op), std::move(cr.output_schema),
                                                                 std::move(cr.output_types), std::move(cr.slot_layout)},
                                              store, ctx, false, deferred));

                std::vector<RemovePhysicalOp::BoundRemoveItem> items;
                for (auto& ri : v.items) {
                    RemovePhysicalOp::BoundRemoveItem bri;
                    bri.kind = (ri.kind == binder::BoundRemoveOp::ItemKind::REMOVE_LABEL)
                                   ? RemovePhysicalOp::BoundRemoveItem::Kind::LABEL
                                   : RemovePhysicalOp::BoundRemoveItem::Kind::PROPERTY;
                    bri.var_name = ri.target_variable;
                    bri.object_col = resolveMutationColumn(ctx, cr.slot_layout, ri.target_slot, ri.target_variable);
                    bri.name = ri.prop_name;
                    bri.strong_mode = ri.strong_mode;
                    bri.resolved_label_id = ri.label_id;
                    bri.resolved_prop_id = ri.prop_id;
                    items.push_back(std::move(bri));
                }

                auto result = std::make_unique<RemovePhysicalOp>(std::move(items), cr.output_schema, store, meta,
                                                                 ctx.label_defs, ctx.label_name_to_id, anon_id,
                                                                 ctx.edge_label_defs, std::move(cr.op));
                return PlanOperatorResult{std::move(result), std::move(cr.output_schema), std::move(cr.output_types),
                                          std::move(cr.slot_layout)};

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                auto child_result = planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                auto cr = extractChildResult(std::move(child_result));
                cr = extractChildResult(
                    dispatchProjectionExtract(PlanOperatorResult{std::move(cr.op), std::move(cr.output_schema),
                                                                 std::move(cr.output_types), std::move(cr.slot_layout)},
                                              store, ctx, false, deferred));

                std::vector<DeletePhysicalOp::DeleteTarget> targets;
                for (auto& dt : v.targets) {
                    DeletePhysicalOp::DeleteTarget target;
                    if (dt.kind) {
                        target.kind = (*dt.kind == binder::BoundDeleteOp::TargetKind::VERTEX)
                                          ? DeletePhysicalOp::TargetKind::VERTEX
                                          : DeletePhysicalOp::TargetKind::EDGE;
                        target.var_name = dt.variable_name;
                        target.object_col =
                            resolveMutationColumn(ctx, cr.slot_layout, dt.variable_slot, dt.variable_name);
                    } else {
                        target.expr = std::move(dt.expr);
                    }
                    targets.push_back(std::move(target));
                }

                LabelId anon_label_id = INVALID_LABEL_ID;
                for (const auto& [lid, ldef] : ctx.label_defs) {
                    if (ldef.name == kAnonLabelName) {
                        anon_label_id = lid;
                        break;
                    }
                }
                auto result = std::make_unique<DeletePhysicalOp>(std::move(targets), v.detach, cr.output_schema, store,
                                                                 ctx.label_defs, ctx.edge_label_defs, anon_label_id,
                                                                 std::move(cr.op));
                return PlanOperatorResult{std::move(result), std::move(cr.output_schema), std::move(cr.output_types),
                                          std::move(cr.slot_layout)};

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                auto child_result = planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                auto cr = extractChildResult(std::move(child_result));
                // Insert PE so mutation ops receive ConstructVertex/Edge
                // columns for graph variables upstream.
                cr = extractChildResult(
                    dispatchProjectionExtract(PlanOperatorResult{std::move(cr.op), std::move(cr.output_schema),
                                                                 std::move(cr.output_types), std::move(cr.slot_layout)},
                                              store, ctx, false, deferred));
                auto child_op = std::move(cr.op);
                auto child_schema = std::move(cr.output_schema);
                auto output_types = std::move(cr.output_types);

                auto convertItems = [&](std::vector<binder::BoundSetOp::SetItem>& src) {
                    std::vector<SetPhysicalOp::BoundSetItem> result;
                    for (auto& si : src) {
                        SetPhysicalOp::BoundSetItem bsi;
                        switch (si.kind) {
                        case binder::BoundSetOp::ItemKind::SET_PROPERTY:
                            bsi.kind = cypher::SetItemKind::SET_PROPERTY;
                            break;
                        case binder::BoundSetOp::ItemKind::SET_PROPERTIES:
                            bsi.kind = cypher::SetItemKind::SET_PROPERTIES;
                            break;
                        case binder::BoundSetOp::ItemKind::SET_LABELS:
                            bsi.kind = cypher::SetItemKind::SET_LABELS;
                            break;
                        }
                        bsi.var_name = si.target_variable;
                        bsi.object_col = resolveMutationColumn(ctx, cr.slot_layout, si.target_slot, si.target_variable);
                        bsi.prop_name = si.prop_name;
                        bsi.strong_mode = si.strong_mode;
                        bsi.is_add_assign = si.is_add_assign;
                        bsi.resolved_label_id = si.label_id;
                        bsi.resolved_prop_id = si.prop_id;
                        bsi.label = si.label;
                        if (bsi.label.empty() && si.label_id) {
                            for (auto& [name, id] : ctx.label_name_to_id) {
                                if (id == *si.label_id) {
                                    bsi.label = name;
                                    break;
                                }
                            }
                        }
                        if (si.value_expr)
                            bsi.value = std::move(si.value_expr);
                        result.push_back(std::move(bsi));
                    }
                    return result;
                };

                auto on_create = convertItems(v.on_create_items);
                auto on_match = convertItems(v.on_match_items);

                Schema output_schema = child_schema;

                if (!v.start_pre_bound) {
                    output_schema.push_back(v.start_var);
                    output_types.push_back(binder::BoundType::Vertex());
                }
                if (v.has_relationship) {
                    if (!v.end_pre_bound) {
                        output_schema.push_back(v.end_var);
                        output_types.push_back(binder::BoundType::Vertex());
                    }
                    if (!v.edge_var.empty()) {
                        output_schema.push_back(v.edge_var);
                        output_types.push_back(binder::BoundType::Edge());
                    }
                }
                if (v.path_variable) {
                    output_schema.push_back(*v.path_variable);
                    output_types.push_back(binder::BoundType::Path());
                }

                auto result = std::make_unique<MergePhysicalOp>(
                    v.start_var, v.start_pre_bound, std::move(v.start_labels), std::move(v.start_prop_filters),
                    std::move(v.start_pending_props), v.has_relationship, v.edge_var, v.edge_label_id,
                    v.edge_label_name, v.direction, std::move(v.edge_prop_filters), std::move(v.edge_pending_props),
                    v.end_var, v.end_pre_bound, std::move(v.end_labels), std::move(v.end_prop_filters),
                    std::move(v.end_pending_props), v.path_variable, std::move(on_create), std::move(on_match), store,
                    meta, *ctx.mutable_label_defs, ctx.label_name_to_id, *ctx.mutable_edge_label_defs,
                    ctx.edge_label_name_to_id, std::move(child_op));
                result->setEvalContext(ctx.eval_ctx);
                // Append-only layout: the Merge passes its child columns through
                // (including PE object/property columns appended below) and adds
                // the variables it introduces. Rebuilding it from the output
                // names (makeSlotLayout) would re-key `a` to its user slot and
                // drop the PE object column that `a.id` reads.
                TupleSlotLayout merge_layout = cr.slot_layout;
                if (merge_layout.size() != child_schema.size())
                    merge_layout = makeSlotLayout(child_schema, ctx);
                auto appendVar = [&](const std::string& var) {
                    if (!var.empty())
                        merge_layout.append(userSlotForColumn(ctx, var));
                };
                if (!v.start_pre_bound)
                    appendVar(v.start_var);
                if (v.has_relationship) {
                    if (!v.end_pre_bound)
                        appendVar(v.end_var);
                    appendVar(v.edge_var);
                }
                if (v.path_variable)
                    appendVar(*v.path_variable);
                return PlanOperatorResult{std::move(result), std::move(output_schema), std::move(output_types),
                                          std::move(merge_layout)};

            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>>) {
                if (!val)
                    return std::string("internal error: null operator in plan");
                auto& v = *val;

                // Input rows come from the preceding clause.
                auto child_result = planBoundOperator(v.child, store, meta, ctx, input_schema, input_types, deferred);
                if (std::holds_alternative<std::string>(child_result))
                    return std::get<std::string>(child_result);
                auto cr = extractChildResult(std::move(child_result));
                cr = maybeWrapEndpointRef(std::move(cr), op, store, ctx);

                // The body is a correlated sub-plan: its only input is the
                // CorrelatedSource leaf, so it is planned against an empty input
                // schema (same recipe as the EXISTS / comprehension sub-plans).
                Schema body_input_schema;
                std::vector<binder::BoundType> body_input_types;
                auto body_result =
                    planBoundOperator(v.body, store, meta, ctx, body_input_schema, body_input_types, deferred);
                if (std::holds_alternative<std::string>(body_result))
                    return std::get<std::string>(body_result);
                auto br = extractChildResult(std::move(body_result));

                std::function<CorrelatedSourcePhysicalOp*(PhysicalOperator*)> findCorrelatedSource =
                    [&](PhysicalOperator* node) -> CorrelatedSourcePhysicalOp* {
                    if (auto* cs = dynamic_cast<CorrelatedSourcePhysicalOp*>(node))
                        return cs;
                    for (auto* child : node->children())
                        if (auto* cs = findCorrelatedSource(const_cast<PhysicalOperator*>(child)))
                            return cs;
                    return nullptr;
                };
                CorrelatedSourcePhysicalOp* correlated = findCorrelatedSource(br.op.get());
                if (!correlated)
                    return std::string("FOREACH: CorrelatedSourcePhysicalOp not found in the body sub-plan");

                auto result = std::make_unique<ForeachPhysicalOp>(std::move(v.list_expr), std::move(v.input_columns),
                                                                  v.element_column, std::move(br.op), correlated,
                                                                  std::move(cr.op));
                result->setEvalContext(ctx.eval_ctx);
                result->setVariable(v.variable);

                // FOREACH hands its input rows through untouched: the output
                // schema / types / layout are exactly the child's.
                return PlanOperatorResult{std::move(result), std::move(cr.output_schema), std::move(cr.output_types),
                                          std::move(cr.slot_layout)};

            } else {
                return NotHandled{};
            }
        },
        op);
}

} // namespace compute
} // namespace eugraph
