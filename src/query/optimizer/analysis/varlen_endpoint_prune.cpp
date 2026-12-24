#include "query/optimizer/analysis/varlen_endpoint_prune.hpp"

#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/planner/bound_expression/bound_dynamic_property_ref.hpp"
#include "query/planner/bound_expression/bound_expression_walk.hpp"
#include "query/planner/bound_expression/bound_function_call.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/logical_plan/operator/bound_aggregate_op.hpp"
#include "query/planner/logical_plan/operator/bound_expand_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_varlen_expand_op.hpp"

#include <type_traits>
#include <vector>

namespace eugraph {
namespace optimizer {

namespace {

bool expressionHasVolatileFunction(const binder::BoundExpression& expr) {
    bool found = false;
    auto walk = [&](auto&& self, const binder::BoundExpression& node) -> void {
        if (found)
            return;
        std::visit(
            [&](const auto& val) {
                using T = std::decay_t<decltype(val)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                    if (!val)
                        return;
                    if (val->func_def && val->func_def->is_volatile)
                        found = true;
                    for (const auto& arg : val->args)
                        self(self, arg);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                    if (val)
                        self(self, val->object);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>>) {
                    if (val)
                        self(self, val->object);
                } else {
                    binder::forEachSubExpr(node, [&](const binder::BoundExpression& child) { self(self, child); });
                }
            },
            node);
    };
    walk(walk, expr);
    return found;
}

/// An Aggregate can ignore duplicate input rows only when every aggregate item
/// is DISTINCT. Deterministic group keys and aggregate arguments make the
/// duplicate rows identical on every observed column once the unobserved
/// path/edge columns are removed.
bool aggregateIgnoresDuplicateRows(const binder::BoundAggregateOp& agg) {
    if (agg.aggregates.empty())
        return false;
    for (const auto& item : agg.aggregates) {
        if (!item.distinct)
            return false;
        for (const auto& arg : item.arguments) {
            if (expressionHasVolatileFunction(arg))
                return false;
        }
    }
    for (const auto& key : agg.group_keys) {
        if (expressionHasVolatileFunction(key))
            return false;
    }
    return true;
}

bool varlenCanPruneUniqueEndpoints(const binder::BoundVarLenExpandOp& op, const PlanRefIndex& refs) {
    // Bounded multi-hop traversals with no path predicate / bound-edge-list /
    // OR-filter / inline edge-property filter. These are deliberate guards
    // keeping the pruning DFS semantically equivalent.
    if (op.min_hops < 1 || op.max_hops < 2 || op.max_hops > 64 || op.min_hops > op.max_hops)
        return false;
    if (op.shortest_path || op.all_shortest_paths || op.dst_label_missing || op.bound_edge_list ||
        !op.edge_prop_filters.empty() || !op.edge_prop_filter_exprs.empty() || !op.prev_edge_var.empty() ||
        op.src_filter_index_id != 0 || op.dst_filter_index_id != 0)
        return false;
    if (op.anchor_at_destination && (!op.path_variable.empty() || !op.edge_variable.empty()))
        return false;

    const auto refsZero = [&](const std::string& name) {
        if (name.empty())
            return true;
        if (refs.correlation_refs.count(name) != 0)
            return false;
        const auto it = refs.expr_refs.find(name);
        return it == refs.expr_refs.end() || it->second == 0;
    };
    if (!op.path_variable.empty()) {
        if (!op.path_handled_by_varlen || !refsZero(op.path_variable))
            return false;
    }
    if (!op.edge_variable.empty() && !refsZero(op.edge_variable))
        return false;
    return true;
}

/// Walk from the VLE's parent up to the result. Only deterministic operators
/// that preserve every row may sit between the VLE and the aggregate that
/// collapses its duplicate rows. The first Aggregate is the boundary: if it
/// does not ignore duplicates, a higher aggregate only sees the wrong
/// multiplicity.
bool duplicatesUnobservableAbove(const std::vector<const binder::BoundLogicalOperator*>& ancestors) {
    for (auto it = ancestors.rbegin(); it != ancestors.rend(); ++it) {
        const binder::BoundLogicalOperator& op = **it;
        if (const auto* agg = std::get_if<std::unique_ptr<binder::BoundAggregateOp>>(&op); agg && *agg)
            return aggregateIgnoresDuplicateRows(**agg);
        if (const auto* project = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&op); project && *project) {
            for (const auto& item : (*project)->items) {
                if (expressionHasVolatileFunction(item.expr))
                    return false;
            }
            continue;
        }
        if (const auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&op); filter && *filter) {
            if (expressionHasVolatileFunction((*filter)->predicate))
                return false;
            continue;
        }
        if (const auto* expand = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(&op); expand && *expand)
            continue;
        return false;
    }
    return false;
}

void collectEligibleVarlens(const binder::BoundLogicalOperator& node,
                            std::vector<const binder::BoundLogicalOperator*>& ancestors, const PlanRefIndex& refs,
                            VarlenEndpointPruneFact& fact) {
    if (const auto* holder = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&node); holder && *holder) {
        if (varlenCanPruneUniqueEndpoints(**holder, refs) && duplicatesUnobservableAbove(ancestors))
            fact.varlens.insert(holder->get());
    }
    forEachLogicalChild(node, [&](const binder::BoundLogicalOperator& child) {
        ancestors.push_back(&node);
        collectEligibleVarlens(child, ancestors, refs, fact);
        ancestors.pop_back();
    });
}

} // namespace

VarlenEndpointPruneFact analyzeVarlenEndpointPrune(const binder::BoundLogicalOperator& root, const PlanRefIndex& refs) {
    VarlenEndpointPruneFact fact;
    if (!refs.complete)
        return fact;
    std::vector<const binder::BoundLogicalOperator*> ancestors;
    collectEligibleVarlens(root, ancestors, refs, fact);
    return fact;
}

} // namespace optimizer
} // namespace eugraph
