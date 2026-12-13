#include "query/optimizer/analysis/endpoint_ref.hpp"

#include "query/catalog/catalog.hpp"
#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_dynamic_property_ref.hpp"
#include "query/planner/bound_expression/bound_expression_walk.hpp"
#include "query/planner/bound_expression/bound_function_call.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/bound_expression/bound_variable_ref.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"

#include <functional>
#include <unordered_map>

namespace eugraph {
namespace optimizer {

namespace {

void noteEndpoint(EndpointRefFact& fact, const EndpointCallInfo& call) {
    if (fact.edge_variable.empty()) {
        fact.edge_variable = call.edge_variable;
        fact.edge_slot = call.edge_slot;
        fact.edge_type = binder::BoundType::clone(call.edge_type);
        return;
    }
    if (fact.edge_variable != call.edge_variable) {
        fact.valid = false;
        return;
    }
    if (fact.edge_slot == binder::INVALID_SLOT_ID)
        fact.edge_slot = call.edge_slot;
}

void addProperty(EndpointRefFact& fact, const EndpointCallInfo& call, const binder::BoundPropertyRef& ref) {
    // Phase 1 only handles an unambiguous single-label property. Multi-label
    // weak/coalesce stays on the existing prefetch path until the PE plan can
    // publish the coalesced slot for an endpoint column.
    if (ref.candidates.size() != 1)
        return;
    const auto& candidate = ref.candidates.front();
    if (candidate.label_id == INVALID_LABEL_ID)
        return;
    for (const auto& existing : fact.properties) {
        if (existing.start == call.start && existing.property_name == ref.property_name)
            return;
    }
    EndpointRefPropertyFact property;
    property.start = call.start;
    property.property_name = ref.property_name;
    property.label_id = candidate.label_id;
    property.prop_id = candidate.prop_id;
    property.type = binder::BoundType::clone(ref.result_type);
    fact.properties.push_back(std::move(property));
}

void addDynamicProperty(EndpointRefFact& fact, const EndpointCallInfo& call, const std::string& property_name,
                        const catalog::Catalog* catalog) {
    if (catalog == nullptr || property_name.empty())
        return;
    for (const auto& existing : fact.properties) {
        if (existing.start == call.start && existing.property_name == property_name)
            return;
    }
    LabelIdSet all_labels;
    for (const auto& [lid, _] : catalog->allLabels())
        all_labels.insert(lid);
    auto candidates = catalog->lookupPropertyAcrossLabels(all_labels, property_name);
    // A unique declaring label keeps the property flat and typed. Multi-label
    // weak resolution stays on the existing prefetch path for now.
    if (candidates.size() != 1 || candidates.front().first == INVALID_LABEL_ID)
        return;
    EndpointRefPropertyFact property;
    property.start = call.start;
    property.dynamic = true;
    property.property_name = property_name;
    property.label_id = candidates.front().first;
    property.prop_id = candidates.front().second->id;
    property.type = binder::BoundType::Any();
    fact.properties.push_back(std::move(property));
}

/// Scan one expression. Returns true when it uses an endpoint reference.
bool scanExpression(const binder::BoundExpression& expr, EndpointRefFact& fact, const catalog::Catalog* catalog) {
    if (const auto* prop = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&expr)) {
        if (prop == nullptr || !*prop)
            return false;
        EndpointCallInfo call;
        if (endpointCallInfo((*prop)->object, call)) {
            noteEndpoint(fact, call);
            addProperty(fact, call, **prop);
            return true;
        }
        return scanExpression((*prop)->object, fact, catalog);
    }
    if (const auto* dyn = std::get_if<std::unique_ptr<binder::BoundDynamicPropertyRef>>(&expr)) {
        if (dyn == nullptr || !*dyn)
            return false;
        EndpointCallInfo call;
        if (endpointCallInfo((*dyn)->object, call)) {
            noteEndpoint(fact, call);
            addDynamicProperty(fact, call, (*dyn)->property, catalog);
            return true;
        }
        return scanExpression((*dyn)->object, fact, catalog);
    }

    bool found = false;
    binder::forEachSubExpr(expr, [&](const binder::BoundExpression& child) {
        if (scanExpression(child, fact, catalog))
            found = true;
    });
    return found;
}

void visit(const binder::BoundLogicalOperator& op,
           std::unordered_map<const binder::BoundLogicalOperator*, EndpointRefFact>& facts,
           const catalog::Catalog* catalog) {
    if (const auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&op); filter != nullptr && *filter) {
        auto& fact = facts[&op];
        fact.consumer = &op;
        scanExpression((*filter)->predicate, fact, catalog);
    } else if (const auto* project = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&op);
               project != nullptr && *project) {
        auto& fact = facts[&op];
        fact.consumer = &op;
        for (const auto& item : (*project)->items)
            scanExpression(item.expr, fact, catalog);
    }
    forEachLogicalChild(op, [&](const binder::BoundLogicalOperator& child) { visit(child, facts, catalog); });
}

} // namespace

bool endpointCallInfo(const binder::BoundExpression& expr, EndpointCallInfo& out) {
    const auto* fn = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&expr);
    if (fn == nullptr || !*fn || !(*fn)->func_def || (*fn)->args.size() != 1)
        return false;
    const std::string& name = (*fn)->func_def->name;
    if (name != "startNode" && name != "endNode")
        return false;
    out.start = (name == "startNode");
    const auto& arg = (*fn)->args[0];
    if (const auto* cref = std::get_if<binder::BoundColumnRef>(&arg)) {
        out.edge_variable = cref->name;
        out.edge_slot = cref->slot_id;
        out.edge_type = binder::BoundType::clone(cref->type);
        return true;
    }
    if (const auto* vref = std::get_if<binder::BoundVariableRef>(&arg)) {
        out.edge_variable = vref->name;
        out.edge_type = binder::BoundType::clone(vref->type);
        return true;
    }
    return false;
}

std::vector<EndpointRefFact> collectEndpointRefFacts(const binder::BoundLogicalOperator& root,
                                                     const catalog::Catalog* catalog) {
    std::unordered_map<const binder::BoundLogicalOperator*, EndpointRefFact> facts;
    visit(root, facts, catalog);

    std::vector<EndpointRefFact> result;
    result.reserve(facts.size());
    for (auto& [_, fact] : facts) {
        if (!fact.valid || fact.edge_variable.empty())
            continue;
        const bool has_work = !fact.properties.empty();
        if (!has_work)
            continue;
        if (fact.edge_type.kind == binder::BoundTypeKind::ANY)
            fact.edge_type = binder::BoundType::Edge();
        result.push_back(std::move(fact));
    }
    return result;
}

} // namespace optimizer
} // namespace eugraph
