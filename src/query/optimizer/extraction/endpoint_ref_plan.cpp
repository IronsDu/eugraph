#include "query/optimizer/extraction/endpoint_ref_plan.hpp"

#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_dynamic_property_ref.hpp"
#include "query/planner/bound_expression/bound_expression_walk.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/logical_plan/operator/bound_aggregate_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_foreach_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_sort_op.hpp"
#include "query/planner/logical_plan/operator/bound_unwind_op.hpp"
#include "query/planner/logical_plan/operator/bound_varlen_expand_op.hpp"

#include <map>
#include <utility>

namespace eugraph {
namespace optimizer {

namespace {

const EndpointRefPropertyFact* findProperty(const EndpointRefPlan& plan, bool start, const std::string& property_name) {
    for (const auto& property : plan.properties) {
        if (property.start == start && property.property_name == property_name)
            return &property;
    }
    return nullptr;
}

bool rewriteExpression(binder::BoundExpression& expr, const EndpointRefPlan& plan) {
    if (auto* prop = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&expr)) {
        if (prop == nullptr || !*prop)
            return false;
        EndpointCallInfo call;
        if (endpointCallInfo((*prop)->object, call) && call.edge_variable == plan.edge_variable) {
            if (const auto* fact = findProperty(plan, call.start, (*prop)->property_name); fact != nullptr) {
                binder::SlotId slot = call.start ? plan.start_ref_slot : plan.end_ref_slot;
                const std::string& name = call.start ? plan.start_ref_name : plan.end_ref_name;
                if (slot != binder::INVALID_SLOT_ID) {
                    (*prop)->object =
                        binder::BoundExpression(binder::BoundColumnRef(0, binder::BoundType::VertexRef(), name, slot));
                    (*prop)->candidates.clear();
                    for (const auto& candidate : fact->candidates) {
                        binder::BoundPropertyRef::ResolvedProperty resolved;
                        resolved.label_id = candidate.first;
                        resolved.prop_id = candidate.second;
                        resolved.type = binder::BoundType::clone(fact->type);
                        (*prop)->candidates.push_back(std::move(resolved));
                    }
                    (*prop)->result_type = binder::BoundType::clone(fact->type);
                    return true;
                }
            }
        }
        return rewriteExpression((*prop)->object, plan);
    }
    if (auto* dyn = std::get_if<std::unique_ptr<binder::BoundDynamicPropertyRef>>(&expr)) {
        if (dyn == nullptr || !*dyn)
            return false;
        EndpointCallInfo call;
        if (endpointCallInfo((*dyn)->object, call) && call.edge_variable == plan.edge_variable) {
            if (const auto* fact = findProperty(plan, call.start, (*dyn)->property); fact != nullptr) {
                binder::SlotId slot = call.start ? plan.start_ref_slot : plan.end_ref_slot;
                const std::string& name = call.start ? plan.start_ref_name : plan.end_ref_name;
                if (slot != binder::INVALID_SLOT_ID) {
                    auto prop = std::make_unique<binder::BoundPropertyRef>();
                    prop->object =
                        binder::BoundExpression(binder::BoundColumnRef(0, binder::BoundType::VertexRef(), name, slot));
                    prop->property_name = fact->property_name;
                    prop->result_type = binder::BoundType::clone(fact->type);
                    for (const auto& candidate : fact->candidates) {
                        binder::BoundPropertyRef::ResolvedProperty resolved;
                        resolved.label_id = candidate.first;
                        resolved.prop_id = candidate.second;
                        resolved.type = binder::BoundType::clone(fact->type);
                        prop->candidates.push_back(std::move(resolved));
                    }
                    expr = binder::BoundExpression(std::move(prop));
                    return true;
                }
            }
        }
        return rewriteExpression((*dyn)->object, plan);
    }

    bool changed = false;
    binder::forEachSubExpr(expr, [&](binder::BoundExpression& child) {
        if (rewriteExpression(child, plan))
            changed = true;
    });
    return changed;
}

void visit(binder::BoundLogicalOperator& op, const EndpointRefPlans& plans) {
    auto it = plans.find(&op);
    if (it != plans.end()) {
        const EndpointRefPlan& plan = it->second;
        if (auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&op); filter != nullptr && *filter) {
            rewriteExpression((*filter)->predicate, plan);
        } else if (auto* project = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&op);
                   project != nullptr && *project) {
            for (auto& item : (*project)->items)
                rewriteExpression(item.expr, plan);
        } else if (auto* aggregate = std::get_if<std::unique_ptr<binder::BoundAggregateOp>>(&op);
                   aggregate != nullptr && *aggregate) {
            for (auto& key : (*aggregate)->group_keys)
                rewriteExpression(key, plan);
            for (auto& agg : (*aggregate)->aggregates) {
                for (auto& arg : agg.arguments)
                    rewriteExpression(arg, plan);
            }
        } else if (auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&op); sort != nullptr && *sort) {
            for (auto& item : (*sort)->items)
                rewriteExpression(item.expr, plan);
        } else if (auto* unwind = std::get_if<std::unique_ptr<binder::BoundUnwindOp>>(&op);
                   unwind != nullptr && *unwind) {
            rewriteExpression((*unwind)->list_expr, plan);
        } else if (auto* vle = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&op);
                   vle != nullptr && *vle && !(*vle)->anchor_at_destination) {
            for (auto& [_, exprs] : (*vle)->edge_prop_filter_exprs) {
                for (auto& entry : exprs) {
                    if (entry.second)
                        rewriteExpression(*entry.second, plan);
                }
            }
        } else if (auto* foreach = std::get_if<std::unique_ptr<binder::BoundForeachOp>>(&op);
                   foreach != nullptr && *foreach) {
            rewriteExpression((*foreach)->list_expr, plan);
        }
    }
    forEachLogicalChild(op, [&](binder::BoundLogicalOperator& child) { visit(child, plans); });
}

} // namespace

EndpointRefPlans buildEndpointRefPlans(std::vector<EndpointRefFact> facts, binder::SlotAllocator& alloc) {
    EndpointRefPlans plans;
    // Reuse one endpoint column per (edge binding, endpoint) across consumers.
    // A Sort and its parent Project commonly reference the same endpoint
    // property; sharing the slot lets the lower PE column flow through and
    // avoids a second Project/PE pair.
    std::map<std::string, std::pair<binder::SlotId, std::string>> ref_slots;
    auto refKey = [](const EndpointRefFact& fact, bool start) {
        return fact.edge_variable + "#" + std::to_string(fact.edge_slot) + (start ? ":S" : ":E");
    };
    for (auto& fact : facts) {
        if (fact.consumer == nullptr || !fact.valid)
            continue;
        EndpointRefPlan plan;
        plan.consumer = fact.consumer;
        plan.edge_variable = std::move(fact.edge_variable);
        plan.edge_slot = fact.edge_slot;
        plan.edge_type = std::move(fact.edge_type);
        plan.properties = std::move(fact.properties);

        bool need_start_ref = false;
        bool need_end_ref = false;
        for (const auto& property : plan.properties) {
            if (property.start)
                need_start_ref = true;
            else
                need_end_ref = true;
        }
        if (need_start_ref) {
            auto& entry = ref_slots[refKey(fact, true)];
            if (entry.first == binder::INVALID_SLOT_ID) {
                entry.first = alloc.nextInternal();
                entry.second = "__endpoint_start_ref_" + std::to_string(entry.first);
            }
            plan.start_ref_slot = entry.first;
            plan.start_ref_name = entry.second;
        }
        if (need_end_ref) {
            auto& entry = ref_slots[refKey(fact, false)];
            if (entry.first == binder::INVALID_SLOT_ID) {
                entry.first = alloc.nextInternal();
                entry.second = "__endpoint_end_ref_" + std::to_string(entry.first);
            }
            plan.end_ref_slot = entry.first;
            plan.end_ref_name = entry.second;
        }
        plans.emplace(plan.consumer, std::move(plan));
    }
    return plans;
}

void rewriteEndpointRefs(binder::BoundLogicalOperator& root, const EndpointRefPlans& plans) {
    if (!plans.empty())
        visit(root, plans);
}

} // namespace optimizer
} // namespace eugraph
