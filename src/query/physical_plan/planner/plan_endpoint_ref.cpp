#include "query/physical_plan/planner/plan_internal.hpp"

#include "query/function/scalar/endpoint_ref_function.hpp"
#include "query/physical_plan/operator/project_physical_op.hpp"
#include "query/physical_plan/operator/synthesized_endpoint_read_physical_op.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_function_call.hpp"

namespace eugraph {
namespace compute {

namespace {

struct EndpointColumn {
    binder::SlotId slot = binder::INVALID_SLOT_ID;
    std::string name;
    size_t project_col = 0;
};

/// Append one Project item plus its output slot/layout entry.
size_t appendProjectItem(std::vector<ProjectPhysicalOp::ProjectItem>& items, Schema& schema,
                         std::vector<binder::BoundType>& types, TupleSlotLayout& layout, binder::BoundExpression expr,
                         std::string name, binder::BoundType type, binder::SlotId slot) {
    ProjectPhysicalOp::ProjectItem item;
    item.expr = std::move(expr);
    item.name = name;
    items.push_back(std::move(item));
    const size_t column = schema.size();
    schema.push_back(std::move(name));
    types.push_back(std::move(type));
    layout.append(slot);
    return column;
}

} // namespace

namespace {

bool endpointSlotsAvailable(const PlanOperatorResult& child, const optimizer::EndpointRefPlan& plan,
                            const PlanContext& ctx) {
    (void)ctx;
    for (const auto& property : plan.properties) {
        const binder::SlotId ref_slot = property.start ? plan.start_ref_slot : plan.end_ref_slot;
        if (ref_slot == binder::INVALID_SLOT_ID || child.slot_layout.getColumnIndex(ref_slot) < 0)
            return false;
        if (property.prop_slot == binder::INVALID_SLOT_ID || child.slot_layout.getColumnIndex(property.prop_slot) < 0)
            return false;
    }
    return true;
}

} // namespace

PlanOperatorResult wrapSynthesizedEndpointPlan(PlanOperatorResult&& child_result,
                                               const optimizer::EndpointRefPlan& plan, IAsyncGraphDataStore& store,
                                               PlanContext& ctx) {
    std::vector<SynthesizedEndpointReadPhysicalOp::Spec> specs;
    for (const auto& property : plan.properties) {
        const auto& list_expr = property.start ? plan.start_list_expr : plan.end_list_expr;
        const auto& index_expr = property.start ? plan.start_index_expr : plan.end_index_expr;
        if (list_expr == nullptr || index_expr == nullptr || property.prop_slot == binder::INVALID_SLOT_ID)
            continue;
        SynthesizedEndpointReadPhysicalOp::Spec spec;
        spec.list_expr = optimizer::cloneBoundExpression(*list_expr);
        spec.index_expr = optimizer::cloneBoundExpression(*index_expr);
        spec.start = property.start;
        spec.candidates = property.candidates;
        spec.property_name = property.property_name;
        spec.output_type =
            property.candidates.size() == 1 ? binder::BoundType::clone(property.type) : binder::BoundType::Any();
        spec.output_slot = property.prop_slot;
        spec.output_name = "__synthesized_endpoint_" + std::to_string(property.prop_slot);
        specs.push_back(std::move(spec));
    }
    if (specs.empty())
        return std::move(child_result);

    Schema output_schema = child_result.output_schema;
    std::vector<binder::BoundType> output_types = child_result.output_types;
    TupleSlotLayout output_layout = child_result.slot_layout;
    for (const auto& spec : specs) {
        output_schema.push_back(spec.output_name);
        output_types.push_back(binder::BoundType::clone(spec.output_type));
        output_layout.append(spec.output_slot);
    }

    auto op = std::make_unique<SynthesizedEndpointReadPhysicalOp>(
        std::move(specs), store, child_result.output_schema, child_result.output_types, child_result.slot_layout,
        output_schema, output_types, output_layout, std::move(child_result.op));
    op->setEvalContext(ctx.eval_ctx);
    op->setOutputSchema(output_schema, output_types);
    op->setSlotLayout(output_layout);
    op->compileExpressions(child_result.slot_layout);
    return PlanOperatorResult{std::move(op), std::move(output_schema), std::move(output_types),
                              std::move(output_layout)};
}

PlanOperatorResult maybeWrapEndpointRef(PlanOperatorResult&& child, const binder::BoundLogicalOperator& op,
                                        IAsyncGraphDataStore& store, PlanContext& ctx) {
    auto plan_it = ctx.endpoint_ref_plans.find(&op);
    if (plan_it == ctx.endpoint_ref_plans.end())
        return std::move(child);
    const auto& plan = plan_it->second;
    if (plan.start_list_expr || plan.end_list_expr)
        return wrapSynthesizedEndpointPlan(std::move(child), plan, store, ctx);
    // The endpoint columns may already be published by a lower consumer's PE
    // (Sort/TopN pass child columns through). Reusing them keeps one explicit
    // load instead of duplicating Project+PE above every consumer.
    if (endpointSlotsAvailable(child, plan, ctx))
        return std::move(child);
    return wrapEndpointRefPlan(std::move(child), plan, store, ctx);
}

PlanOperatorResult wrapEndpointRefPlan(PlanOperatorResult&& child, const optimizer::EndpointRefPlan& plan,
                                       IAsyncGraphDataStore& store, PlanContext& ctx) {
    // The endpoint projection needs the edge column from the child. The binder
    // slot is authoritative; the name is only a legacy fallback.
    int edge_col = -1;
    if (plan.edge_slot != binder::INVALID_SLOT_ID)
        edge_col = child.slot_layout.getColumnIndex(plan.edge_slot);
    if (edge_col < 0)
        edge_col = findColumn(child.output_schema, plan.edge_variable);
    if (edge_col < 0)
        return std::move(child);

    const Schema input_schema = child.output_schema;
    const std::vector<binder::BoundType> input_types = child.output_types;
    const TupleSlotLayout input_layout = child.slot_layout;

    std::vector<ProjectPhysicalOp::ProjectItem> project_items;
    Schema project_schema;
    std::vector<binder::BoundType> project_types;
    TupleSlotLayout project_layout;
    project_items.reserve(input_schema.size() + 4);
    project_schema.reserve(input_schema.size() + 4);
    project_types.reserve(input_types.size() + 4);

    for (size_t i = 0; i < input_schema.size(); ++i) {
        binder::SlotId slot = input_layout.slotAt(i);
        auto expr = binder::BoundExpression(binder::BoundColumnRef(
            static_cast<uint32_t>(i), binder::BoundType::clone(input_types[i]), input_schema[i], slot));
        appendProjectItem(project_items, project_schema, project_types, project_layout, std::move(expr),
                          input_schema[i], binder::BoundType::clone(input_types[i]), slot);
    }

    auto add_endpoint_column = [&](bool start) -> EndpointColumn {
        binder::SlotId slot = start ? plan.start_ref_slot : plan.end_ref_slot;
        const std::string& name = start ? plan.start_ref_name : plan.end_ref_name;
        if (slot == binder::INVALID_SLOT_ID)
            return {};

        auto call = std::make_unique<binder::BoundFunctionCall>();
        call->func_def = function::scalar::endpointRefDef(start);
        call->return_type = binder::BoundType::VertexRef();
        call->args.push_back(binder::BoundExpression(binder::BoundColumnRef(static_cast<uint32_t>(edge_col),
                                                                            binder::BoundType::clone(plan.edge_type),
                                                                            plan.edge_variable, plan.edge_slot)));
        binder::BoundType type = call->return_type;
        const size_t col = appendProjectItem(project_items, project_schema, project_types, project_layout,
                                             binder::BoundExpression(std::move(call)), name, std::move(type), slot);
        return EndpointColumn{slot, name, col};
    };

    EndpointColumn start_ref = add_endpoint_column(true);
    EndpointColumn end_ref = add_endpoint_column(false);

    auto project = std::make_unique<ProjectPhysicalOp>(std::move(project_items), input_schema, std::move(child.op));
    project->setEvalContext(ctx.eval_ctx);
    project->setOutputSchema(project_schema, project_types);
    project->setSlotLayout(project_layout);
    project->compileExpressions(input_layout);

    // PE loads every endpoint property from the projected VertexRef column.
    // It also passes through every projected column, including endpoint ids.
    std::vector<ColumnSpec> specs;
    Schema pe_schema = project_schema;
    std::vector<binder::BoundType> pe_types = project_types;
    TupleSlotLayout pe_layout = project_layout;
    specs.reserve(project_schema.size() + plan.properties.size());
    for (size_t i = 0; i < project_schema.size(); ++i) {
        ColumnSpec spec;
        spec.kind = ColumnSpec::Kind::Passthrough;
        spec.source_col = i;
        spec.output_name = project_schema[i];
        spec.output_type = binder::BoundType::clone(project_types[i]);
        spec.slot_id = project_layout.slotAt(i);
        specs.push_back(std::move(spec));
    }

    for (const auto& property : plan.properties) {
        const EndpointColumn& endpoint = property.start ? start_ref : end_ref;
        if (endpoint.slot == binder::INVALID_SLOT_ID || property.prop_slot == binder::INVALID_SLOT_ID)
            continue;
        ColumnSpec spec;
        spec.source_col = endpoint.project_col;
        spec.slot_id = property.prop_slot;
        spec.output_name = "__endpoint_prop_" + std::to_string(property.prop_slot);
        if (property.candidates.size() == 1) {
            const auto& candidate = property.candidates.front();
            spec.kind = ColumnSpec::Kind::LoadVertexProp;
            spec.output_type = binder::BoundType::clone(property.type);
            spec.label_id = candidate.first;
            spec.prop_id = candidate.second;
        } else {
            spec.kind = ColumnSpec::Kind::LoadVertexPropCoalesce;
            spec.output_type = binder::BoundType::Any();
            spec.coalesce_candidates = property.candidates;
            spec.property_name = property.property_name;
        }
        pe_schema.push_back(spec.output_name);
        pe_types.push_back(binder::BoundType::clone(spec.output_type));
        pe_layout.append(spec.slot_id);
        specs.push_back(std::move(spec));
    }

    std::unordered_map<LabelId, std::string> vertex_label_names;
    LabelId anon_label_id = resolveAnonLabelId(ctx);
    for (const auto& [lid, ldef] : ctx.label_defs) {
        if (ldef.name == kAnonLabelName)
            continue;
        vertex_label_names[lid] = ldef.name;
    }
    std::unordered_map<EdgeLabelId, std::string> edge_label_names;
    for (const auto& [elid, eldef] : ctx.edge_label_defs)
        edge_label_names[elid] = eldef.name;

    auto pe = std::make_unique<ProjectionExtractPhysicalOp>(
        std::move(specs), store, std::move(vertex_label_names), std::move(edge_label_names), project_schema, pe_types,
        std::move(project), anon_label_id, std::unordered_map<EdgeLabelId, std::size_t>{});
    pe->setEvalContext(ctx.eval_ctx);
    pe->setReadOnly(ctx.read_only);
    pe->setOutputSchema(pe_schema, pe_types);
    pe->setSlotLayout(pe_layout);
    return PlanOperatorResult{std::move(pe), std::move(pe_schema), std::move(pe_types), std::move(pe_layout)};
}

} // namespace compute
} // namespace eugraph
