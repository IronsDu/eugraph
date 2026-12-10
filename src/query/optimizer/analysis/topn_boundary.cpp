#include "query/optimizer/analysis/topn_boundary.hpp"

#include "common/config/env_vars.hpp"
#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/bound_expression/bound_variable_ref.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <set>
#include <unordered_map>
#include <utility>

namespace eugraph {
namespace optimizer {

namespace {

using CandidateSet = std::set<std::pair<LabelId, uint16_t>>;

/// The pushed predicate resolved the same property candidates as the sort key.
bool sameCandidates(const binder::BoundPropertyRef& property,
                    const std::vector<std::pair<LabelId, uint16_t>>& pushed_candidates) {
    if (property.candidates.empty() || pushed_candidates.empty())
        return false;
    CandidateSet key_candidates;
    for (const auto& candidate : property.candidates) {
        if (candidate.label_id == INVALID_LABEL_ID)
            return false;
        key_candidates.emplace(candidate.label_id, candidate.prop_id);
    }
    CandidateSet pushed(pushed_candidates.begin(), pushed_candidates.end());
    return key_candidates == pushed;
}

} // namespace

std::vector<TopNBoundaryPlan> analyzeTopNBoundaryPushdown(const binder::BoundLogicalOperator& root,
                                                          const ExpandPushedPredicateMap& pushed_predicates,
                                                          bool read_only) {
    static const bool disabled = std::getenv(config::kEnvTopNBoundaryOff) != nullptr;
    if (disabled || !read_only)
        return {};

    std::vector<TopNBoundaryPlan> plans;

    auto analyze_sort = [&](const binder::BoundSortOp& sort) -> std::optional<TopNBoundaryPlan> {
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

        // Only row-preserving Filters may sit between the TopN and the producer;
        // anything that changes the key/binding (Project/Aggregate/Join/...) is
        // out of scope for v1.
        const binder::BoundLogicalOperator* child = &sort.child;
        while (true) {
            const auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(child);
            if (filter == nullptr)
                break;
            if (!*filter)
                return std::nullopt;
            child = &(*filter)->child;
        }

        const auto* expand_ptr = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(child);
        if (expand_ptr == nullptr || !*expand_ptr)
            return std::nullopt;
        const binder::BoundExpandOp& expand = **expand_ptr;
        if (expand.dst_variable != variable)
            return std::nullopt;
        if (expand.dst_slot_id != binder::INVALID_SLOT_ID && slot != binder::INVALID_SLOT_ID &&
            expand.dst_slot_id != slot)
            return std::nullopt;
        if (expand.probe_bound_dst)
            return std::nullopt;

        auto pushed = pushed_predicates.find(&expand);
        if (pushed == pushed_predicates.end())
            return std::nullopt;
        const ExpandPushedPredicate& descriptor = pushed->second;
        if (descriptor.comparisons.empty() || descriptor.candidates.empty())
            return std::nullopt;
        if (descriptor.dst_slot != binder::INVALID_SLOT_ID && expand.dst_slot_id != binder::INVALID_SLOT_ID &&
            descriptor.dst_slot != expand.dst_slot_id)
            return std::nullopt;
        if (descriptor.property_name != (*property)->property_name)
            return std::nullopt;
        if (!sameCandidates(**property, descriptor.candidates))
            return std::nullopt;

        TopNBoundaryPlan plan;
        plan.sort = &sort;
        plan.producer = &expand;
        plan.dst_slot = expand.dst_slot_id;
        plan.property_name = (*property)->property_name;
        plan.ascending = sort.items.front().direction == cypher::OrderBy::Direction::ASC;
        plan.capacity = sort.top_n->capacity;
        return plan;
    };

    auto collect = [&](const auto& self, const binder::BoundLogicalOperator& op) -> void {
        if (const auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&op); sort != nullptr && *sort) {
            if (auto plan = analyze_sort(**sort))
                plans.push_back(std::move(*plan));
        }
        forEachLogicalChild(op, [&](const auto& child) { self(self, child); });
    };
    collect(collect, root);

    if (plans.empty())
        return plans;

    // The producer must be consumed only by this TopN path. The materialized
    // chosen plan is a tree, but a shared group could in principle be referenced
    // twice; count the producer pointer before enabling the runtime filter.
    std::unordered_map<const binder::BoundExpandOp*, size_t> producer_counts;
    forEachPlanNode(root, [&](const binder::BoundLogicalOperator& node) {
        const auto* expand = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(&node);
        if (expand != nullptr && *expand)
            ++producer_counts[expand->get()];
    });
    plans.erase(std::remove_if(plans.begin(), plans.end(),
                               [&](const TopNBoundaryPlan& plan) {
                                   auto it = producer_counts.find(plan.producer);
                                   return it == producer_counts.end() || it->second != 1;
                               }),
                plans.end());
    return plans;
}

} // namespace optimizer
} // namespace eugraph
