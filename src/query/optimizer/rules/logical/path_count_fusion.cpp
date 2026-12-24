#include "query/optimizer/rules/logical/path_count_fusion.hpp"

#include "common/config/env_vars.hpp"
#include "query/dataset/row.hpp"
#include "query/optimizer/analysis/fixed_path_count.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/planner/bound_expression/bound_function_call.hpp"
#include "query/planner/bound_expression/bound_variable_ref.hpp"
#include "query/planner/bound_logical_plan.hpp"
#include "query/planner/logical_plan/operator/bound_expand_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_path_count_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"

#include <algorithm>
#include <cstdlib>
#include <vector>

namespace eugraph {
namespace optimizer {

namespace {

std::string argName(const binder::BoundExpression& expr) {
    if (auto* ref = std::get_if<binder::BoundColumnRef>(&expr))
        return ref->name;
    if (auto* ref = std::get_if<binder::BoundVariableRef>(&expr))
        return ref->name;
    return {};
}

const binder::BoundFunctionCall* edgeUniqueCall(const binder::BoundFilterOp& filter) {
    auto* call = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&filter.predicate);
    if (!call || !*call || !(*call)->func_def || (*call)->func_def->name != "__edge_unique")
        return nullptr;
    return call->get();
}

bool countAcceptsPath(const binder::BoundAggregateOp::AggregateItem& agg, const std::string& final_dst) {
    if (agg.arguments.empty())
        return true; // count(*)
    if (agg.arguments.size() != 1)
        return false;
    const auto& arg = agg.arguments[0];
    if (argName(arg) == final_dst)
        return true;
    auto* lit = std::get_if<binder::BoundLiteral>(&arg);
    return lit != nullptr && !isNull(lit->value); // count(1), count('x'), ...
}

/// Collect the `__edge_uniqueness` Filter candidates below an Aggregate.
/// A destination-anchored fixed chain wraps its Filter in a schema-restoring
/// pass-through Projection (the chain candidate restores binder column order);
/// looking through that Projection lets the same PathCount candidate compete
/// on the reverse plan as well. Any other Projection is not transparent and is
/// ignored.
void collectFilterExpressions(Memo& memo, GroupId group_id, std::vector<GroupExpr*>& out, int depth = 0) {
    if (depth > 2)
        return;
    Group& group = memo.getGroup(group_id);
    for (ExprId expr_id : group.logical_exprs) {
        GroupExpr& expr = memo.getExpr(expr_id);
        if (std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&expr.op) != nullptr) {
            out.push_back(&expr);
            continue;
        }
        const auto* project = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&expr.op);
        const bool transparent = project != nullptr && *project && expr.child_groups.size() == 1 &&
                                 isTransparentPathCountProjection(**project);
        if (transparent) {
            collectFilterExpressions(memo, expr.child_groups[0], out, depth + 1);
        }
    }
}

bool hasSameShape(const std::vector<FixedPathCountFact>& shapes, const FixedPathCountFact& fact) {
    for (const auto& shape : shapes) {
        if (shape.final_expand == fact.final_expand && shape.final_direction == fact.final_direction &&
            shape.previous_edge_variables == fact.previous_edge_variables &&
            shape.final_dst_label_ids == fact.final_dst_label_ids)
            return true;
    }
    return false;
}

/// Collect every child alternative that has the fuseable shape. Forward and
/// destination-anchored alternatives can both live in the same memo group;
/// return all of them so CBO can price the forward and reversed PathCount
/// candidates instead of depending on traversal order.
void collectShapes(GroupExpr& expr, Memo& memo, const binder::BoundAggregateOp::AggregateItem& item,
                   std::vector<FixedPathCountFact>& shapes) {
    if (expr.child_groups.size() != 1)
        return;
    std::vector<GroupExpr*> filter_exprs;
    collectFilterExpressions(memo, expr.child_groups[0], filter_exprs);
    for (GroupExpr* filter_expr_ptr : filter_exprs) {
        GroupExpr& filter_expr = *filter_expr_ptr;
        auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&filter_expr.op);
        if (!filter || !*filter || filter_expr.child_groups.size() != 1 ||
            (*filter)->uniqueness_scope == binder::BoundFilterOp::UniquenessScope::CorrelatedSubplan)
            continue;
        const binder::BoundFunctionCall* unique = edgeUniqueCall(**filter);
        if (!unique || unique->args.size() < 2)
            continue;

        Group& expand_group = memo.getGroup(filter_expr.child_groups[0]);
        for (ExprId expand_eid : expand_group.logical_exprs) {
            GroupExpr& expand_expr = memo.getExpr(expand_eid);
            auto* expand = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(&expand_expr.op);
            if (!expand || !*expand || expand_expr.child_groups.size() != 1)
                continue;
            const auto& final = **expand;
            if (!countAcceptsPath(item, final.dst_variable))
                continue;

            // A destination or edge variable already produced by the child
            // (bound by a previous MATCH/WITH) is not a free final hop: the
            // Expand must join against that specific vertex/edge, so counting
            // the source's outdegree would ignore the equality constraint
            // (issue #405). Keep this in sync with the documented precondition
            // in docs/query/engine/operators/misc-operators.md and the physical
            // planner's dst_bound/edge_bound detection via child schema.
            const LogProp& child_lp = memo.getGroup(expand_expr.child_groups[0]).getLogProp(memo, memo.getCatalog());
            auto bound_in_child = [&](const std::string& variable) {
                return !variable.empty() &&
                       std::any_of(child_lp.columns.begin(), child_lp.columns.end(),
                                   [&](const ColumnInfo& column) { return column.variable == variable; });
            };
            if (bound_in_child(final.dst_variable) || bound_in_child(final.edge_variable))
                continue;

            std::vector<std::string> edge_names;
            for (const auto& arg : unique->args)
                edge_names.push_back(argName(arg));
            if (edge_names.size() < 2)
                continue;

            if (!final.dst_label_ids.empty() && std::getenv(config::kEnvPathCountLabeledOff) != nullptr)
                continue;
            auto fact = analyzeFixedPathCount(memo, expand_expr, edge_names);
            if (!fact)
                continue;

            // For N>2 the final Expand's child carries a prefix uniqueness
            // Filter for the first N-1 edges. The reversed shape is only
            // supported for 2-hop chains (analysis rejects longer reverse
            // chains), so this forward-order check stays as-is.
            if (edge_names.size() > 2) {
                bool prefix_ok = false;
                Group& prefix_group = memo.getGroup(expand_expr.child_groups[0]);
                for (ExprId prefix_eid : prefix_group.logical_exprs) {
                    GroupExpr& prefix_expr = memo.getExpr(prefix_eid);
                    auto* prefix_filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&prefix_expr.op);
                    if (!prefix_filter || !*prefix_filter)
                        continue;
                    const binder::BoundFunctionCall* prefix = edgeUniqueCall(**prefix_filter);
                    if (!prefix || prefix->args.size() != edge_names.size() - 1)
                        continue;
                    bool matches = true;
                    for (size_t i = 0; i + 1 < edge_names.size(); ++i) {
                        if (argName(prefix->args[i]) != edge_names[i]) {
                            matches = false;
                            break;
                        }
                    }
                    if (matches) {
                        prefix_ok = true;
                        break;
                    }
                }
                if (!prefix_ok)
                    continue;
            }

            if (hasSameShape(shapes, *fact))
                continue;
            shapes.push_back(std::move(*fact));
        }
    }
}

} // namespace

bool PathCountFusionRule::condition(GroupExpr& expr, Memo& memo) const {
    auto* agg = std::get_if<std::unique_ptr<binder::BoundAggregateOp>>(&expr.op);
    if (!agg || !*agg || !(*agg)->group_keys.empty() || (*agg)->aggregates.size() != 1 ||
        (*agg)->output_names.size() != 1)
        return false;
    const auto& item = (*agg)->aggregates[0];
    if (!item.func_def || item.func_def->name != "count" || item.distinct || item.is_internal)
        return false;
    std::vector<FixedPathCountFact> shapes;
    collectShapes(expr, memo, item, shapes);
    return !shapes.empty();
}

std::vector<std::unique_ptr<GroupExpr>> PathCountFusionRule::substitute(GroupExpr& expr, Memo& memo) const {
    auto* agg = std::get_if<std::unique_ptr<binder::BoundAggregateOp>>(&expr.op);
    if (!agg || !*agg || (*agg)->aggregates.size() != 1 || (*agg)->output_names.size() != 1)
        return {};
    const auto& item = (*agg)->aggregates[0];
    std::vector<FixedPathCountFact> shapes;
    collectShapes(expr, memo, item, shapes);
    if (shapes.empty())
        return {};

    std::vector<std::unique_ptr<GroupExpr>> result;
    result.reserve(shapes.size());
    for (const auto& shape : shapes) {
        if (!shape.final_expand)
            continue;
        auto path_count = std::make_unique<binder::BoundPathCountOp>();
        path_count->source_variable = shape.final_expand->src_variable;
        path_count->dst_variable = shape.final_expand->dst_variable;
        path_count->previous_edge_variables = shape.previous_edge_variables;
        path_count->edge_label_ids = shape.final_edge_label_ids;
        path_count->dst_label_ids = shape.final_dst_label_ids;
        path_count->edge_reuse_impossible = shape.edge_reuse_impossible;
        path_count->direction = shape.final_direction;
        path_count->output_name = (*agg)->output_names[0];
        result.push_back(std::make_unique<GroupExpr>(INVALID_EXPR_ID, expr.group_id,
                                                     binder::BoundLogicalOperator(std::move(path_count)),
                                                     std::vector<GroupId>{shape.prefix_group}));
    }
    return result;
}

} // namespace optimizer
} // namespace eugraph
