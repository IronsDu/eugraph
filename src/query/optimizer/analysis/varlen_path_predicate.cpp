#include "query/optimizer/analysis/varlen_path_predicate.hpp"

#include "query/optimizer/analysis/plan_refs.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/planner/bound_expression/bound_expression.hpp"
#include "query/planner/bound_expression/bound_expression_walk.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_varlen_expand_op.hpp"

#include <type_traits>

namespace eugraph {
namespace optimizer {

namespace {

bool isDirectVariableRef(const binder::BoundExpression& expr, const std::string& variable) {
    return !variable.empty() && bareRefName(expr) == variable;
}

std::optional<int64_t> integerConstant(const binder::BoundExpression& expr) {
    if (const auto* lit = std::get_if<binder::BoundLiteral>(&expr)) {
        if (const auto* value = std::get_if<int64_t>(&lit->value))
            return *value;
        return std::nullopt;
    }
    if (const auto* unary = std::get_if<std::unique_ptr<binder::BoundUnaryOp>>(&expr)) {
        if (unary && *unary && (*unary)->op == cypher::UnaryOperator::NEGATE) {
            if (const auto value = integerConstant((*unary)->operand))
                return -*value;
        }
    }
    return std::nullopt;
}

bool loopVarUsesOnlyTopologySafeData(const binder::BoundExpression& expr, const std::string& variable) {
    auto visit = [&](auto&& self, const binder::BoundExpression& node) -> bool {
        return std::visit(
            [&](const auto& value) -> bool {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, binder::BoundColumnRef> ||
                              std::is_same_v<T, binder::BoundVariableRef>) {
                    return value.name != variable;
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                    if (!value)
                        return true;
                    if (isDirectVariableRef(value->object, variable))
                        return true;
                    return self(self, value->object);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>>) {
                    if (!value)
                        return true;
                    return self(self, value->object);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLabelCast>>) {
                    if (!value)
                        return true;
                    return self(self, value->object);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                    if (!value)
                        return true;
                    const std::string name = value->func_def ? value->func_def->name : std::string{};
                    if ((name == "id" || name == "elementId" || name == "element_id") && value->args.size() == 1 &&
                        isDirectVariableRef(value->args.front(), variable))
                        return true;
                    for (const auto& arg : value->args)
                        if (!self(self, arg))
                            return false;
                    return true;
                } else if constexpr (std::is_same_v<T, binder::BoundPatternComprehension>) {
                    return false;
                } else {
                    bool safe = true;
                    binder::forEachSubExpr(node, [&](const binder::BoundExpression& child) {
                        if (safe && !self(self, child))
                            safe = false;
                    });
                    return safe;
                }
            },
            node);
    };
    return visit(visit, expr);
}

/// The pushdown evaluator only builds a one-column chunk for the loop variable.
/// Any outer column reference would be unbound, so keep this increment to
/// self-contained per-node predicates.
bool usesOnlyLoopVariableColumns(const binder::BoundExpression& expr, const std::string& variable,
                                 uint32_t loop_column_index) {
    auto visit = [&](auto&& self, const binder::BoundExpression& node) -> bool {
        return std::visit(
            [&](const auto& value) -> bool {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, binder::BoundColumnRef>) {
                    return value.name == variable && value.column_index == loop_column_index;
                } else if constexpr (std::is_same_v<T, binder::BoundVariableRef>) {
                    return false;
                } else if constexpr (std::is_same_v<T, binder::BoundLiteral> ||
                                     std::is_same_v<T, binder::BoundParameter>) {
                    return true;
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                    if (!value)
                        return true;
                    return self(self, value->object);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>>) {
                    if (!value)
                        return true;
                    return self(self, value->object);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLabelCast>>) {
                    if (!value)
                        return true;
                    return self(self, value->object);
                } else {
                    bool ok = true;
                    binder::forEachSubExpr(node, [&](const binder::BoundExpression& child) {
                        if (ok && !self(self, child))
                            ok = false;
                    });
                    return ok;
                }
            },
            node);
    };
    return visit(visit, expr);
}

/// The VLE caches the predicate result per vertex. Non-constant scalar functions
/// would make that cache observable (the original Filter evaluates per path
/// occurrence), so keep those predicates on the generic Filter path.
bool hasVolatileFunction(const binder::BoundExpression& expr) {
    bool found = false;
    std::visit(
        [&](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                if (!value || !value->func_def || value->func_def->is_volatile)
                    found = true;
            }
        },
        expr);
    if (!found)
        binder::forEachSubExpr(expr, [&](const binder::BoundExpression& child) {
            if (!found && hasVolatileFunction(child))
                found = true;
        });
    return found;
}

bool quantifierScope(const binder::BoundExpression& list_expr, VarlenPathNodeFilter::Scope& scope) {
    if (const auto* call = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&list_expr)) {
        if (!*call || !(*call)->func_def || (*call)->func_def->name != "nodes")
            return false;
        scope = VarlenPathNodeFilter::Scope::AllNodes;
        return true;
    }
    if (const auto* slice = std::get_if<std::unique_ptr<binder::BoundSlice>>(&list_expr)) {
        if (!slice || !*slice || !(*slice)->from || !(*slice)->to)
            return false;
        const auto from = integerConstant(*(*slice)->from);
        const auto to = integerConstant(*(*slice)->to);
        if (!from || !to || *from != 1 || *to != -1)
            return false;
        scope = VarlenPathNodeFilter::Scope::IntermediateNodes;
        return true;
    }
    return false;
}

} // namespace

bool nodesPathVariable(const binder::BoundExpression& expr, std::string& path_var) {
    if (const auto* call = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&expr)) {
        if (!*call || !(*call)->func_def || (*call)->func_def->name != "nodes" || (*call)->args.size() != 1)
            return false;
        const std::string name = bareRefName((*call)->args.front());
        if (name.empty())
            return false;
        path_var = name;
        return true;
    }
    if (const auto* slice = std::get_if<std::unique_ptr<binder::BoundSlice>>(&expr)) {
        if (slice && *slice)
            return nodesPathVariable((*slice)->list, path_var);
    }
    return false;
}

bool safeNodesQuantifierPath(const binder::BoundExpression& expr, std::string& path_var) {
    return std::visit(
        [&](const auto& value) -> bool {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAllExpr>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundAnyExpr>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundNoneExpr>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundSingleExpr>>) {
                if (!value)
                    return false;
                std::string path;
                if (!nodesPathVariable(value->list_expr, path))
                    return false;
                if (value->where_pred && !loopVarUsesOnlyTopologySafeData(*value->where_pred, value->variable))
                    return false;
                path_var = std::move(path);
                return true;
            }
            return false;
        },
        expr);
}

std::optional<VarlenPathNodeFilter> extractVarlenPathNodeFilter(const binder::BoundFilterOp& filter,
                                                                const binder::BoundVarLenExpandOp& vle) {
    // Only a topology-safe path can be consumed by this descriptor: the
    // physical VLE is also the producer of the path and must not start
    // materialising full PathValue just for the pushed predicate.
    if (vle.path_variable.empty() || !vle.path_handled_by_varlen || !vle.path_topology_only ||
        vle.anchor_at_destination || vle.prune_unique_endpoints || vle.min_hops < 1 || vle.shortest_path ||
        vle.all_shortest_paths || vle.path_node_predicate)
        return std::nullopt;

    const auto* all = std::get_if<std::unique_ptr<binder::BoundAllExpr>>(&filter.predicate);
    if (!all || !*all || !(*all)->where_pred)
        return std::nullopt;

    std::string path_var;
    if (!nodesPathVariable((*all)->list_expr, path_var) || path_var != vle.path_variable)
        return std::nullopt;

    VarlenPathNodeFilter::Scope scope = VarlenPathNodeFilter::Scope::AllNodes;
    if (!quantifierScope((*all)->list_expr, scope))
        return std::nullopt;

    if (!loopVarUsesOnlyTopologySafeData(*(*all)->where_pred, (*all)->variable) ||
        !usesOnlyLoopVariableColumns(*(*all)->where_pred, (*all)->variable, (*all)->loop_column_index) ||
        hasVolatileFunction(*(*all)->where_pred))
        return std::nullopt;

    VarlenPathNodeFilter fact;
    fact.predicate = std::make_shared<binder::BoundExpression>(cloneBoundExpression(*(*all)->where_pred));
    fact.loop_column_index = (*all)->loop_column_index;
    fact.scope = scope;
    return fact;
}

} // namespace optimizer
} // namespace eugraph
