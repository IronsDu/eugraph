#include "query/optimizer/analysis/topn_boundary.hpp"

#include "common/config/env_vars.hpp"
#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/optimizer/analysis/topn_boundary_capability.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/bound_expression/bound_variable_ref.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_sort_op.hpp"

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <unordered_map>
#include <utility>

namespace eugraph {
namespace optimizer {

namespace {

/// Derive the static requirement from the fused TopN. Only the first key is
/// used; the producer capability decides whether it can enforce it.
std::optional<TopKBoundaryRequirement> makeTopKBoundaryRequirement(const binder::BoundSortOp& sort) {
    if (!sort.top_n.has_value() || sort.top_n->capacity == 0 || sort.items.empty())
        return std::nullopt;
    // A streaming Sort (child already provides the order) does not retain a
    // heap, so there is no boundary to publish.
    if (sort.input_ordered)
        return std::nullopt;

    const auto* property = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&sort.items.front().expr);
    if (property == nullptr || !*property)
        return std::nullopt;

    std::string variable;
    binder::SlotId slot = binder::INVALID_SLOT_ID;
    if (const auto* ref = std::get_if<binder::BoundColumnRef>(&(*property)->object)) {
        variable = ref->name;
        slot = ref->slot_id;
    } else if (const auto* ref = std::get_if<binder::BoundVariableRef>(&(*property)->object)) {
        variable = ref->name;
    }
    if (variable.empty())
        return std::nullopt;

    TopKBoundaryRequirement requirement;
    requirement.variable = std::move(variable);
    requirement.slot = slot;
    requirement.property = property->get();
    requirement.ascending = sort.items.front().direction == cypher::OrderBy::Direction::ASC;
    requirement.capacity = sort.top_n->capacity;
    return requirement;
}

/// Policy/cost decision, separate from the producer capability. v1 only
/// accepts capabilities that reuse an already-paid property read; a future
/// extra-read capability must pass a budget here (not in the capability).
bool shouldEnforceTopKBoundary(const TopKBoundaryCapabilityResult& capability,
                               const TopKBoundaryRequirement& requirement) {
    if (requirement.capacity == 0)
        return false;
    return capability.access == TopKBoundaryPropertyAccess::SharedWithPushedPredicate;
}

std::optional<TopNBoundaryPlan> analyzeSortNode(const binder::BoundLogicalOperator& sort_node,
                                                const binder::BoundSortOp& sort, const TopKBoundaryContext& context) {
    auto requirement = makeTopKBoundaryRequirement(sort);
    if (!requirement)
        return std::nullopt;

    // Only row-preserving Filters may sit between the TopN and the producer;
    // anything that changes the key/binding (Project/Aggregate/Join/...) is out
    // of scope for v1.
    const binder::BoundLogicalOperator* producer = &sort.child;
    while (true) {
        const auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(producer);
        if (filter == nullptr)
            break;
        if (!*filter)
            return std::nullopt;
        producer = &(*filter)->child;
    }

    auto capability = tryEnforceTopKBoundary(*producer, *requirement, context);
    if (!capability.has_value() || !shouldEnforceTopKBoundary(*capability, *requirement))
        return std::nullopt;

    TopNBoundaryPlan plan;
    plan.sort_node = &sort_node;
    plan.producer_node = producer;
    plan.producer = capability->producer;
    plan.dst_slot = capability->dst_slot;
    plan.property_name = requirement->property->property_name;
    plan.ascending = requirement->ascending;
    plan.capacity = requirement->capacity;
    return plan;
}

} // namespace

std::vector<TopNBoundaryPlan> analyzeTopNBoundaryPushdown(const binder::BoundLogicalOperator& root,
                                                          const ExpandPushedPredicateMap& pushed_predicates,
                                                          bool read_only) {
    static const bool disabled = std::getenv(config::kEnvTopNBoundaryOff) != nullptr;
    if (disabled || !read_only)
        return {};

    std::vector<TopNBoundaryPlan> plans;
    const TopKBoundaryContext context{pushed_predicates};

    auto collect = [&](const auto& self, const binder::BoundLogicalOperator& op) -> void {
        if (const auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&op); sort != nullptr && *sort) {
            if (auto plan = analyzeSortNode(op, **sort, context))
                plans.push_back(std::move(*plan));
        }
        forEachLogicalChild(op, [&](const auto& child) { self(self, child); });
    };
    collect(collect, root);

    if (plans.empty())
        return plans;

    // The producer must be consumed only by this TopN path. The materialized
    // chosen plan is a tree, but a shared group could in principle be referenced
    // twice; count the producer node before enabling the runtime filter.
    std::unordered_map<const binder::BoundLogicalOperator*, size_t> producer_counts;
    forEachPlanNode(root, [&](const binder::BoundLogicalOperator& node) { ++producer_counts[&node]; });
    plans.erase(std::remove_if(plans.begin(), plans.end(),
                               [&](const TopNBoundaryPlan& plan) {
                                   auto it = producer_counts.find(plan.producer_node);
                                   return it == producer_counts.end() || it->second != 1;
                               }),
                plans.end());
    return plans;
}

} // namespace optimizer
} // namespace eugraph
