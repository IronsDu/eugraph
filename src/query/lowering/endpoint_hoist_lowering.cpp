#include "query/lowering/endpoint_hoist_lowering.hpp"

#include "query/optimizer/analysis/endpoint_hoist.hpp"
#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/planner/bound_expression/bound_binary_op.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_dynamic_property_ref.hpp"
#include "query/planner/bound_expression/bound_expression_walk.hpp"
#include "query/planner/bound_expression/bound_function_call.hpp"
#include "query/planner/logical_plan/operator/bound_correlated_source_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_apply_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_fork_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_unwind_op.hpp"

#include <functional>
#include <utility>

namespace eugraph {
namespace lowering {

namespace {

binder::BoundLogicalOperator* findMutableNode(binder::BoundLogicalOperator& root,
                                              const binder::BoundLogicalOperator* target) {
    if (&root == target)
        return &root;
    binder::BoundLogicalOperator* found = nullptr;
    optimizer::forEachLogicalChild(root, [&](binder::BoundLogicalOperator& child) {
        if (found == nullptr)
            found = findMutableNode(child, target);
    });
    return found;
}

binder::BoundCorrelatedSourceOp* findMutableSource(binder::BoundLogicalOperator& root,
                                                   const binder::BoundCorrelatedSourceOp* target) {
    if (auto* source = std::get_if<binder::BoundCorrelatedSourceOp>(&root))
        return source == target ? source : nullptr;
    binder::BoundCorrelatedSourceOp* found = nullptr;
    optimizer::forEachLogicalChild(root, [&](binder::BoundLogicalOperator& child) {
        if (found == nullptr)
            found = findMutableSource(child, target);
    });
    return found;
}

template <typename Visit> void forEachFilter(binder::BoundLogicalOperator& root, Visit&& visit) {
    if (std::holds_alternative<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(root))
        return;
    if (auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&root); filter != nullptr && *filter)
        visit(**filter);
    optimizer::forEachLogicalChild(root, [&](binder::BoundLogicalOperator& child) { forEachFilter(child, visit); });
}

/// Replace `startNode(r).id` / `endNode(r).id` with the hoisted column.
size_t substituteEndpointIds(binder::BoundExpression& expr, const std::string& variable, binder::SlotId start_slot,
                             const std::string& start_name, const binder::BoundType& start_type,
                             binder::SlotId end_slot, const std::string& end_name, const binder::BoundType& end_type) {
    std::string fn;
    const auto* arg = optimizer::endpointCallArg(expr, fn, nullptr);
    if (arg != nullptr && arg->name == variable) {
        if (fn == "startNode")
            expr = binder::BoundExpression(
                binder::BoundColumnRef(0, binder::BoundType::clone(start_type), start_name, start_slot));
        else
            expr = binder::BoundExpression(
                binder::BoundColumnRef(0, binder::BoundType::clone(end_type), end_name, end_slot));
        return 1;
    }
    size_t replaced = 0;
    binder::forEachSubExpr(expr, [&](binder::BoundExpression& child) {
        replaced +=
            substituteEndpointIds(child, variable, start_slot, start_name, start_type, end_slot, end_name, end_type);
    });
    return replaced;
}

} // namespace

void lowerEndpointHoists(binder::BoundLogicalOperator& root, optimizer::EndpointHoistPlans plans,
                         optimizer::NameSlotMap& name_to_slot) {
    for (auto& plan : plans) {
        auto* container = findMutableNode(root, plan.container);
        if (container == nullptr)
            continue;

        binder::BoundLogicalOperator* driving = nullptr;
        binder::BoundLogicalOperator* pattern_root = nullptr;
        std::vector<binder::BoundPatternComprehensionApplyOp::Correlation>* correlation = nullptr;
        if (auto* apply = std::get_if<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(container);
            apply != nullptr && *apply) {
            driving = &(*apply)->left;
            pattern_root = &(*apply)->right;
            correlation = &(*apply)->correlation;
        } else if (auto* fork = std::get_if<std::unique_ptr<binder::BoundPatternComprehensionForkOp>>(container);
                   fork != nullptr && *fork) {
            driving = &(*fork)->left;
            pattern_root = &(*fork)->anchor;
            correlation = &(*fork)->correlation;
        }
        if (driving == nullptr)
            continue;

        auto* unwind = std::get_if<std::unique_ptr<binder::BoundUnwindOp>>(driving);
        if (unwind == nullptr || !*unwind || unwind->get() != plan.unwind)
            continue;
        auto* driving_source = std::get_if<binder::BoundCorrelatedSourceOp>(&(*unwind)->child);
        if (driving_source == nullptr)
            continue;
        auto* pattern_source = findMutableSource(*pattern_root, plan.pattern_source);
        if (pattern_source == nullptr)
            continue;

        auto project = std::make_unique<binder::BoundProjectOp>();
        uint32_t column = 0;
        for (size_t i = 0; i < driving_source->variables.size(); ++i) {
            binder::BoundProjectOp::ProjectItem item;
            item.expr = binder::BoundExpression(binder::BoundColumnRef(
                column, driving_source->types[i], driving_source->variables[i], driving_source->slot_ids[i]));
            item.alias = driving_source->variables[i];
            item.result_type = driving_source->types[i];
            item.slot = driving_source->slot_ids[i];
            project->items.push_back(std::move(item));
            ++column;
        }
        {
            binder::BoundProjectOp::ProjectItem item;
            item.expr = binder::BoundExpression(
                binder::BoundColumnRef(column, plan.unwind_type, (*unwind)->variable, plan.variable_slot));
            item.alias = (*unwind)->variable;
            item.result_type = plan.unwind_type;
            item.slot = plan.variable_slot;
            project->items.push_back(std::move(item));
            ++column;
        }
        const uint32_t start_column = column;
        auto add_hoisted = [&](optimizer::EndpointHoistColumnPlan& source) {
            binder::BoundProjectOp::ProjectItem item;
            item.expr = std::move(source.expr);
            item.alias = source.name;
            item.result_type = binder::BoundType::clone(source.type);
            item.slot = source.slot;
            project->items.push_back(std::move(item));
            return column++;
        };
        add_hoisted(plan.start);
        const uint32_t end_column = add_hoisted(plan.end);

        project->child = std::move(*driving);
        *driving = binder::BoundLogicalOperator(std::move(project));

        for (auto* hoist : {&plan.start, &plan.end}) {
            binder::BoundPatternComprehensionApplyOp::Correlation entry;
            entry.left_slot = hoist->slot;
            entry.left_column = hoist == &plan.start ? start_column : end_column;
            entry.left_var = hoist->name;
            entry.right_slot = hoist->slot;
            correlation->push_back(std::move(entry));
        }

        auto insertSource = [&](size_t index, const std::string& name, const binder::BoundType& type,
                                binder::SlotId slot) {
            pattern_source->variables.insert(pattern_source->variables.begin() + static_cast<ptrdiff_t>(index), name);
            pattern_source->types.insert(pattern_source->types.begin() + static_cast<ptrdiff_t>(index),
                                         binder::BoundType::clone(type));
            pattern_source->slot_ids.insert(pattern_source->slot_ids.begin() + static_cast<ptrdiff_t>(index), slot);
        };
        insertSource(plan.batch_index, plan.start.name, plan.start.type, plan.start.slot);
        insertSource(plan.batch_index + 1, plan.end.name, plan.end.type, plan.end.slot);
        pattern_source->column_indices.resize(pattern_source->variables.size());
        for (size_t i = 0; i < pattern_source->column_indices.size(); ++i)
            pattern_source->column_indices[i] = static_cast<uint32_t>(i);

        forEachFilter(*pattern_root, [&](binder::BoundFilterOp& filter) {
            substituteEndpointIds(filter.predicate, plan.variable, plan.start.slot, plan.start.name, plan.start.type,
                                  plan.end.slot, plan.end.name, plan.end.type);
        });

        // Register the internal names so PE layout rebuilds (passthrough
        // columns resolved by name) keep the allocated SlotIds.
        name_to_slot[plan.start.name] = plan.start.slot;
        name_to_slot[plan.end.name] = plan.end.slot;
    }
}

} // namespace lowering
} // namespace eugraph
