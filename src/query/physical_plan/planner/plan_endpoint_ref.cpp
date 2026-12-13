#include "query/physical_plan/planner/plan_internal.hpp"

#include "query/function/scalar/endpoint_ref_function.hpp"
#include "query/physical_plan/operator/project_physical_op.hpp"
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
    for (const auto& property : plan.properties) {
        const binder::SlotId ref_slot = property.start ? plan.start_ref_slot : plan.end_ref_slot;
        if (ref_slot == binder::INVALID_SLOT_ID || child.slot_layout.getColumnIndex(ref_slot) < 0)
            return false;
        auto it = ctx.extraction_info.find(ref_slot);
        if (it == ctx.extraction_info.end())
            return false;
        const optimizer::PEPlan& pi = it->second;
        if (property.candidates.size() == 1) {
            const auto& candidate = property.candidates.front();
            binder::SlotId prop_slot = binder::INVALID_SLOT_ID;
            for (size_t i = 0; i < pi.prop_order.size() && i < pi.prop_slot_ids.size(); ++i) {
                if (pi.prop_order[i].first == candidate.first && pi.prop_order[i].second == candidate.second) {
                    prop_slot = pi.prop_slot_ids[i];
                    break;
                }
            }
            if (prop_slot == binder::INVALID_SLOT_ID || child.slot_layout.getColumnIndex(prop_slot) < 0)
                return false;
        } else {
            auto co = pi.coalesce_vertices.find(property.property_name);
            if (co == pi.coalesce_vertices.end() || child.slot_layout.getColumnIndex(co->second.slot_id) < 0)
                return false;
        }
    }
    return true;
}

} // namespace

PlanOperatorResult maybeWrapEndpointRef(PlanOperatorResult&& child, const binder::BoundLogicalOperator& op,
                                        IAsyncGraphDataStore& store, PlanContext& ctx) {
    auto plan_it = ctx.endpoint_ref_plans.find(&op);
    if (plan_it == ctx.endpoint_ref_plans.end())
        return std::move(child);
    // The endpoint columns may already be published by a lower consumer's PE
    // (Sort/TopN pass child columns through). Reusing them keeps one explicit
    // load instead of duplicating Project+PE above every consumer.
    if (endpointSlotsAvailable(child, plan_it->second, ctx))
        return std::move(child);
    return wrapEndpointRefPlan(std::move(child), plan_it->second, store, ctx);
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
        if (endpoint.slot == binder::INVALID_SLOT_ID)
            continue;
        auto plan_it = ctx.extraction_info.find(endpoint.slot);
        if (plan_it == ctx.extraction_info.end())
            continue;
        const optimizer::PEPlan& pi = plan_it->second;
        ColumnSpec spec;
        spec.source_col = endpoint.project_col;
        if (property.candidates.size() == 1) {
            const auto& candidate = property.candidates.front();
            binder::SlotId prop_slot = binder::INVALID_SLOT_ID;
            for (size_t i = 0; i < pi.prop_order.size() && i < pi.prop_slot_ids.size(); ++i) {
                if (pi.prop_order[i].first == candidate.first && pi.prop_order[i].second == candidate.second) {
                    prop_slot = pi.prop_slot_ids[i];
                    break;
                }
            }
            if (prop_slot == binder::INVALID_SLOT_ID)
                continue;
            spec.kind = ColumnSpec::Kind::LoadVertexProp;
            spec.output_name = "__pe_" + std::to_string(prop_slot);
            spec.output_type = binder::BoundType::clone(property.type);
            spec.slot_id = prop_slot;
            spec.label_id = candidate.first;
            spec.prop_id = candidate.second;
        } else {
            auto co = pi.coalesce_vertices.find(property.property_name);
            if (co == pi.coalesce_vertices.end())
                continue;
            spec.kind = ColumnSpec::Kind::LoadVertexPropCoalesce;
            spec.output_name = "__pe_" + std::to_string(co->second.slot_id);
            spec.output_type = binder::BoundType::Any();
            spec.slot_id = co->second.slot_id;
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
