#include "query/optimizer/analysis/endpoint_ref.hpp"

#include "query/catalog/catalog.hpp"
#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_dynamic_property_ref.hpp"
#include "query/planner/bound_expression/bound_expression_walk.hpp"
#include "query/planner/bound_expression/bound_function_call.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/bound_expression/bound_subscript.hpp"
#include "query/planner/bound_expression/bound_variable_ref.hpp"
#include "query/planner/logical_plan/operator/bound_aggregate_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_foreach_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_apply_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_fork_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_sort_op.hpp"
#include "query/planner/logical_plan/operator/bound_unwind_op.hpp"
#include "query/planner/logical_plan/operator/bound_varlen_expand_op.hpp"

#include <functional>
#include <unordered_map>

namespace eugraph {
namespace optimizer {

namespace {

std::string edgeArgName(const binder::BoundExpression& expr) {
    if (const auto* cref = std::get_if<binder::BoundColumnRef>(&expr))
        return cref->name;
    if (const auto* vref = std::get_if<binder::BoundVariableRef>(&expr))
        return vref->name;
    if (const auto* sub = std::get_if<std::unique_ptr<binder::BoundSubscript>>(&expr); sub && *sub)
        return edgeArgName((*sub)->list);
    return {};
}

void noteEndpoint(EndpointRefFact& fact, const EndpointCallInfo& call) {
    if (fact.edge_variable.empty()) {
        fact.edge_variable = call.edge_variable;
        fact.edge_slot = call.edge_slot;
        fact.edge_type = binder::BoundType::clone(call.edge_type);
    } else if (fact.edge_variable != call.edge_variable) {
        fact.valid = false;
        return;
    }
    if (fact.edge_slot == binder::INVALID_SLOT_ID)
        fact.edge_slot = call.edge_slot;
    // Start and end may index the same list at different positions; store the
    // expressions per endpoint, not just for the first call.
    if (call.list_expr) {
        if (call.start) {
            fact.start_list_expr = call.list_expr;
            fact.start_index_expr = call.index_expr;
        } else {
            fact.end_list_expr = call.list_expr;
            fact.end_index_expr = call.index_expr;
        }
    }
}

void addProperty(EndpointRefFact& fact, const EndpointCallInfo& call, const binder::BoundPropertyRef& ref) {
    if (ref.candidates.empty() || ref.property_name.empty())
        return;
    for (const auto& existing : fact.properties) {
        if (existing.start == call.start && existing.property_name == ref.property_name)
            return;
    }
    EndpointRefPropertyFact property;
    property.start = call.start;
    property.property_name = ref.property_name;
    for (const auto& candidate : ref.candidates) {
        if (candidate.label_id == INVALID_LABEL_ID)
            continue;
        property.candidates.emplace_back(candidate.label_id, candidate.prop_id);
    }
    if (property.candidates.empty())
        return;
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
    EndpointRefPropertyFact property;
    property.start = call.start;
    property.dynamic = true;
    property.property_name = property_name;
    for (const auto& [lid, def] : candidates) {
        if (lid == INVALID_LABEL_ID || def == nullptr)
            continue;
        property.candidates.emplace_back(lid, def->id);
    }
    if (property.candidates.empty())
        return;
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
    // Pattern-comprehension / correlated subplans have their own endpoint-id
    // hoisting and correlation columns. The generic endpoint projection cannot
    // publish its PE column across that boundary yet; leave those subplans on
    // the existing path instead of rewriting them.
    if (std::holds_alternative<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(op) ||
        std::holds_alternative<std::unique_ptr<binder::BoundPatternComprehensionForkOp>>(op))
        return;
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
    } else if (const auto* aggregate = std::get_if<std::unique_ptr<binder::BoundAggregateOp>>(&op);
               aggregate != nullptr && *aggregate) {
        auto& fact = facts[&op];
        fact.consumer = &op;
        for (const auto& key : (*aggregate)->group_keys)
            scanExpression(key, fact, catalog);
        for (const auto& agg : (*aggregate)->aggregates) {
            for (const auto& arg : agg.arguments)
                scanExpression(arg, fact, catalog);
        }
    } else if (const auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&op); sort != nullptr && *sort) {
        auto& fact = facts[&op];
        fact.consumer = &op;
        for (const auto& item : (*sort)->items)
            scanExpression(item.expr, fact, catalog);
    } else if (const auto* unwind = std::get_if<std::unique_ptr<binder::BoundUnwindOp>>(&op);
               unwind != nullptr && *unwind) {
        auto& fact = facts[&op];
        fact.consumer = &op;
        scanExpression((*unwind)->list_expr, fact, catalog);
    } else if (const auto* vle = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&op);
               vle != nullptr && *vle && !(*vle)->anchor_at_destination) {
        auto& fact = facts[&op];
        fact.consumer = &op;
        for (const auto& [_, exprs] : (*vle)->edge_prop_filter_exprs) {
            for (const auto& entry : exprs) {
                if (entry.second)
                    scanExpression(*entry.second, fact, catalog);
            }
        }
    } else if (const auto* foreach = std::get_if<std::unique_ptr<binder::BoundForeachOp>>(&op);
               foreach != nullptr && *foreach) {
        auto& fact = facts[&op];
        fact.consumer = &op;
        scanExpression((*foreach)->list_expr, fact, catalog);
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
    if (const auto* sub = std::get_if<std::unique_ptr<binder::BoundSubscript>>(&arg); sub && *sub) {
        out.edge_variable = edgeArgName((*sub)->list);
        out.edge_type = binder::BoundType::Edge();
        out.list_expr = std::make_shared<binder::BoundExpression>(optimizer::cloneBoundExpression((*sub)->list));
        out.index_expr = std::make_shared<binder::BoundExpression>(optimizer::cloneBoundExpression((*sub)->index));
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
