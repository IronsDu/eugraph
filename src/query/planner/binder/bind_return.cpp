#include "query/planner/binder.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cctype>
#include <set>
#include <unordered_map>
#include <unordered_set>

namespace eugraph {
namespace binder {

// ==================== Helpers ====================

static cypher::Expression cloneAstExpression(const cypher::Expression& expr);

static cypher::PropertiesMap cloneProperties(const cypher::PropertiesMap& props) {
    cypher::PropertiesMap out;
    for (const auto& [name, value] : props.entries)
        out.entries.emplace_back(name, cloneAstExpression(value));
    return out;
}

static cypher::NodePattern cloneNodePattern(const cypher::NodePattern& node) {
    cypher::NodePattern out;
    out.variable = node.variable;
    out.labels = node.labels;
    if (node.properties)
        out.properties = cloneProperties(*node.properties);
    return out;
}

static cypher::RelationshipPattern cloneRelationshipPattern(const cypher::RelationshipPattern& rel) {
    cypher::RelationshipPattern out;
    out.variable = rel.variable;
    out.rel_types = rel.rel_types;
    if (rel.properties)
        out.properties = cloneProperties(*rel.properties);
    out.direction = rel.direction;
    if (rel.range) {
        cypher::Expression first = cloneAstExpression(rel.range->first);
        cypher::Expression second = cloneAstExpression(rel.range->second);
        out.range = std::make_pair(std::move(first), std::move(second));
    }
    return out;
}

static cypher::PatternPart clonePatternPart(const cypher::PatternPart& part) {
    cypher::PatternPart out;
    out.variable = part.variable;
    out.element.node = cloneNodePattern(part.element.node);
    for (const auto& [rel, node] : part.element.chain)
        out.element.chain.emplace_back(cloneRelationshipPattern(rel), cloneNodePattern(node));
    return out;
}

static cypher::Expression cloneAstExpression(const cypher::Expression& expr) {
    return std::visit(
        [](const auto& ptr) -> cypher::Expression {
            using T = std::decay_t<decltype(ptr)>;
            using Elem = typename T::element_type;
            if constexpr (std::is_same_v<Elem, cypher::Literal> || std::is_same_v<Elem, cypher::Variable> ||
                          std::is_same_v<Elem, cypher::Parameter>) {
                return std::make_unique<Elem>(*ptr);
            } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                auto out = std::make_unique<cypher::ParenExpr>();
                out->inner = cloneAstExpression(ptr->inner);
                return out;
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                auto out = std::make_unique<cypher::BinaryOp>();
                out->op = ptr->op;
                out->left = cloneAstExpression(ptr->left);
                out->right = cloneAstExpression(ptr->right);
                return out;
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                auto out = std::make_unique<cypher::UnaryOp>();
                out->op = ptr->op;
                out->operand = cloneAstExpression(ptr->operand);
                return out;
            } else if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                auto out = std::make_unique<cypher::FunctionCall>();
                out->name = ptr->name;
                out->distinct = ptr->distinct;
                for (const auto& arg : ptr->args)
                    out->args.push_back(cloneAstExpression(arg));
                return out;
            } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                auto out = std::make_unique<cypher::PropertyAccess>();
                out->object = cloneAstExpression(ptr->object);
                out->property = ptr->property;
                return out;
            } else if constexpr (std::is_same_v<Elem, cypher::LabelCastExpr>) {
                auto out = std::make_unique<cypher::LabelCastExpr>();
                out->object = cloneAstExpression(ptr->object);
                out->label = ptr->label;
                return out;
            } else if constexpr (std::is_same_v<Elem, cypher::ListExpr>) {
                auto out = std::make_unique<cypher::ListExpr>();
                for (const auto& elem : ptr->elements)
                    out->elements.push_back(cloneAstExpression(elem));
                return out;
            } else if constexpr (std::is_same_v<Elem, cypher::MapExpr>) {
                auto out = std::make_unique<cypher::MapExpr>();
                for (const auto& [key, value] : ptr->entries)
                    out->entries.emplace_back(key, cloneAstExpression(value));
                return out;
            } else if constexpr (std::is_same_v<Elem, cypher::CaseExpr>) {
                auto out = std::make_unique<cypher::CaseExpr>();
                if (ptr->subject)
                    out->subject = cloneAstExpression(*ptr->subject);
                for (const auto& [when, then] : ptr->when_thens)
                    out->when_thens.emplace_back(cloneAstExpression(when), cloneAstExpression(then));
                if (ptr->else_expr)
                    out->else_expr = cloneAstExpression(*ptr->else_expr);
                return out;
            } else if constexpr (std::is_same_v<Elem, cypher::SubscriptExpr>) {
                auto out = std::make_unique<cypher::SubscriptExpr>();
                out->list = cloneAstExpression(ptr->list);
                out->index = cloneAstExpression(ptr->index);
                return out;
            } else if constexpr (std::is_same_v<Elem, cypher::SliceExpr>) {
                auto out = std::make_unique<cypher::SliceExpr>();
                out->list = cloneAstExpression(ptr->list);
                if (ptr->from)
                    out->from = cloneAstExpression(*ptr->from);
                if (ptr->to)
                    out->to = cloneAstExpression(*ptr->to);
                return out;
            } else if constexpr (std::is_same_v<Elem, cypher::ListComprehension>) {
                auto out = std::make_unique<cypher::ListComprehension>();
                out->variable = ptr->variable;
                out->list_expr = cloneAstExpression(ptr->list_expr);
                if (ptr->where_pred)
                    out->where_pred = cloneAstExpression(*ptr->where_pred);
                if (ptr->projection)
                    out->projection = cloneAstExpression(*ptr->projection);
                return out;
            } else if constexpr (std::is_same_v<Elem, cypher::PatternComprehension>) {
                auto out = std::make_unique<cypher::PatternComprehension>();
                out->variable = ptr->variable;
                for (const auto& pattern : ptr->patterns)
                    out->patterns.push_back(clonePatternPart(pattern));
                if (ptr->where_pred)
                    out->where_pred = cloneAstExpression(*ptr->where_pred);
                if (ptr->projection)
                    out->projection = cloneAstExpression(*ptr->projection);
                return out;
            } else if constexpr (std::is_same_v<Elem, cypher::AllExpr> || std::is_same_v<Elem, cypher::AnyExpr> ||
                                 std::is_same_v<Elem, cypher::NoneExpr> || std::is_same_v<Elem, cypher::SingleExpr>) {
                auto out = std::make_unique<Elem>();
                out->variable = ptr->variable;
                out->list_expr = cloneAstExpression(ptr->list_expr);
                if (ptr->where_pred)
                    out->where_pred = cloneAstExpression(*ptr->where_pred);
                return out;
            } else if constexpr (std::is_same_v<Elem, cypher::ExistsExpr>) {
                // Full EXISTS subqueries are rejected outside WHERE, so the
                // full_query branch is intentionally not deep-cloned here.
                auto out = std::make_unique<cypher::ExistsExpr>();
                out->patterns.reserve(ptr->patterns.size());
                for (const auto& pattern : ptr->patterns)
                    out->patterns.push_back(clonePatternPart(pattern));
                if (ptr->where_pred)
                    out->where_pred = cloneAstExpression(*ptr->where_pred);
                out->is_bare_predicate = ptr->is_bare_predicate;
                return out;
            } else if constexpr (std::is_same_v<Elem, cypher::ReduceExpr>) {
                auto out = std::make_unique<cypher::ReduceExpr>();
                out->accumulator = ptr->accumulator;
                out->init = cloneAstExpression(ptr->init);
                out->variable = ptr->variable;
                out->list_expr = cloneAstExpression(ptr->list_expr);
                out->expr = cloneAstExpression(ptr->expr);
                return out;
            }
            return std::make_unique<cypher::Literal>();
        },
        expr);
}

static bool expressionReferencesVariableImpl(const cypher::Expression& expr, const std::string& name);

static bool expressionReferencesVariable(const cypher::Expression& expr, const std::string& name) {
    return expressionReferencesVariableImpl(expr, name);
}

/// True when any node or relationship in `patterns` is bound to `name`.
///
/// Used for the pattern variables of an EXISTS subquery: a bare-predicate
/// EXISTS is built from an outer-scope pattern, so its named nodes can be outer
/// references rather than subquery-local bindings. Missing them would let a
/// `WITH ... WHERE` be placed before the alias it depends on, which is the same
/// class of misplacement as the ParenExpr gap this traversal used to have.
static bool patternBindsVariable(const std::vector<cypher::PatternPart>& patterns, const std::string& name) {
    for (const auto& pp : patterns) {
        if (pp.variable && *pp.variable == name)
            return true;
        if (pp.element.node.variable && *pp.element.node.variable == name)
            return true;
        for (const auto& [rel, np] : pp.element.chain) {
            if (rel.variable && *rel.variable == name)
                return true;
            if (np.variable && *np.variable == name)
                return true;
        }
    }
    return false;
}

static bool expressionReferencesVariableImpl(const cypher::Expression& expr, const std::string& name) {
    return std::visit(
        [&](const auto& ptr) -> bool {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if constexpr (std::is_same_v<Elem, cypher::Variable>) {
                return ptr->name == name;
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                return expressionReferencesVariableImpl(ptr->left, name) ||
                       expressionReferencesVariableImpl(ptr->right, name);
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                return expressionReferencesVariableImpl(ptr->operand, name);
            } else if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                for (const auto& arg : ptr->args)
                    if (expressionReferencesVariableImpl(arg, name))
                        return true;
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                return expressionReferencesVariableImpl(ptr->object, name);
            } else if constexpr (std::is_same_v<Elem, cypher::SubscriptExpr>) {
                return expressionReferencesVariableImpl(ptr->list, name) ||
                       expressionReferencesVariableImpl(ptr->index, name);
            } else if constexpr (std::is_same_v<Elem, cypher::CaseExpr>) {
                if (ptr->subject && expressionReferencesVariableImpl(*ptr->subject, name))
                    return true;
                for (const auto& [cond, res] : ptr->when_thens) {
                    if (expressionReferencesVariableImpl(cond, name) || expressionReferencesVariableImpl(res, name))
                        return true;
                }
                if (ptr->else_expr && expressionReferencesVariableImpl(*ptr->else_expr, name))
                    return true;
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::ListExpr>) {
                for (const auto& elem : ptr->elements)
                    if (expressionReferencesVariableImpl(elem, name))
                        return true;
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::MapExpr>) {
                for (const auto& [k, v] : ptr->entries)
                    if (expressionReferencesVariableImpl(v, name))
                        return true;
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::ListComprehension>) {
                return expressionReferencesVariableImpl(ptr->list_expr, name) ||
                       (ptr->where_pred && expressionReferencesVariableImpl(*ptr->where_pred, name));
            } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                return expressionReferencesVariableImpl(ptr->inner, name);
            } else if constexpr (std::is_same_v<Elem, cypher::LabelCastExpr>) {
                return expressionReferencesVariableImpl(ptr->object, name);
            } else if constexpr (std::is_same_v<Elem, cypher::SliceExpr>) {
                if (expressionReferencesVariableImpl(ptr->list, name))
                    return true;
                if (ptr->from && expressionReferencesVariableImpl(*ptr->from, name))
                    return true;
                if (ptr->to && expressionReferencesVariableImpl(*ptr->to, name))
                    return true;
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::AllExpr> || std::is_same_v<Elem, cypher::AnyExpr> ||
                                 std::is_same_v<Elem, cypher::NoneExpr> || std::is_same_v<Elem, cypher::SingleExpr>) {
                // The bound variable is local to the quantifier; only the
                // source list and the per-element predicate are outer-scope.
                if (expressionReferencesVariableImpl(ptr->list_expr, name))
                    return true;
                if (ptr->where_pred && expressionReferencesVariableImpl(*ptr->where_pred, name))
                    return true;
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::ExistsExpr>) {
                // `is_bare_predicate` EXISTS is built from an outer-scope
                // pattern, so pattern variables can be outer references; for
                // the full-subquery form only the WHERE is inspected here.
                if (patternBindsVariable(ptr->patterns, name))
                    return true;
                if (ptr->where_pred && expressionReferencesVariableImpl(*ptr->where_pred, name))
                    return true;
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::PatternComprehension>) {
                if (ptr->projection && expressionReferencesVariableImpl(*ptr->projection, name))
                    return true;
                if (ptr->where_pred && expressionReferencesVariableImpl(*ptr->where_pred, name))
                    return true;
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::ReduceExpr>) {
                return expressionReferencesVariableImpl(ptr->init, name) ||
                       expressionReferencesVariableImpl(ptr->list_expr, name) ||
                       expressionReferencesVariableImpl(ptr->expr, name);
            } else {
                return false;
            }
        },
        expr);
}

static bool expressionReferencesAnyVariableImpl(const cypher::Expression& expr);

static bool expressionReferencesAnyVariable(const cypher::Expression& expr) {
    return expressionReferencesAnyVariableImpl(expr);
}

static bool expressionReferencesAnyVariableImpl(const cypher::Expression& expr) {
    return std::visit(
        [](const auto& ptr) -> bool {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if constexpr (std::is_same_v<Elem, cypher::Variable>) {
                return true;
            } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                return expressionReferencesAnyVariableImpl(ptr->inner);
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                return expressionReferencesAnyVariableImpl(ptr->left) ||
                       expressionReferencesAnyVariableImpl(ptr->right);
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                return expressionReferencesAnyVariableImpl(ptr->operand);
            } else if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                for (const auto& arg : ptr->args)
                    if (expressionReferencesAnyVariableImpl(arg))
                        return true;
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                return expressionReferencesAnyVariableImpl(ptr->object);
            } else if constexpr (std::is_same_v<Elem, cypher::LabelCastExpr>) {
                return expressionReferencesAnyVariableImpl(ptr->object);
            } else if constexpr (std::is_same_v<Elem, cypher::SubscriptExpr>) {
                return expressionReferencesAnyVariableImpl(ptr->list) ||
                       expressionReferencesAnyVariableImpl(ptr->index);
            } else if constexpr (std::is_same_v<Elem, cypher::SliceExpr>) {
                if (expressionReferencesAnyVariableImpl(ptr->list))
                    return true;
                if (ptr->from && expressionReferencesAnyVariableImpl(*ptr->from))
                    return true;
                if (ptr->to && expressionReferencesAnyVariableImpl(*ptr->to))
                    return true;
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::CaseExpr>) {
                if (ptr->subject && expressionReferencesAnyVariableImpl(*ptr->subject))
                    return true;
                for (const auto& [cond, res] : ptr->when_thens) {
                    if (expressionReferencesAnyVariableImpl(cond) || expressionReferencesAnyVariableImpl(res))
                        return true;
                }
                if (ptr->else_expr && expressionReferencesAnyVariableImpl(*ptr->else_expr))
                    return true;
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::ListExpr>) {
                for (const auto& elem : ptr->elements)
                    if (expressionReferencesAnyVariableImpl(elem))
                        return true;
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::MapExpr>) {
                for (const auto& [k, v] : ptr->entries) {
                    (void)k;
                    if (expressionReferencesAnyVariableImpl(v))
                        return true;
                }
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::ListComprehension>) {
                // The loop variable is local to the comprehension; only the
                // source list expression is evaluated in the outer scope.
                return expressionReferencesAnyVariableImpl(ptr->list_expr);
            } else if constexpr (std::is_same_v<Elem, cypher::AllExpr> || std::is_same_v<Elem, cypher::AnyExpr> ||
                                 std::is_same_v<Elem, cypher::NoneExpr> || std::is_same_v<Elem, cypher::SingleExpr>) {
                return expressionReferencesAnyVariableImpl(ptr->list_expr);
            } else if constexpr (std::is_same_v<Elem, cypher::ExistsExpr> ||
                                 std::is_same_v<Elem, cypher::PatternComprehension>) {
                // Pattern subqueries are not valid SKIP/LIMIT arguments.
                return true;
            } else {
                return false;
            }
        },
        expr);
}

/// Variant used by the in-function ReturnItemView (RETURN/WITH keep only an
/// expression reference + alias after list-comprehension lowering).
template <typename ItemView> static std::string projectionAliasOf(const ItemView& item) {
    if (item.alias)
        return *item.alias;
    if (!item.source_text.empty())
        return item.source_text;
    return cypher::expressionToString(item.expr);
}

// ==================== Aggregate Detection Helper ====================

static std::string toLowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

static bool isAggregateFunctionName(const std::string& name) {
    const std::string lower = toLowerAscii(name);
    return lower == "count" || lower == "sum" || lower == "avg" || lower == "min" || lower == "max" ||
           lower == "collect" || lower == "percentile_cont" || lower == "percentile_disc" ||
           lower == "percentilecont" || lower == "percentiledisc" || lower == "st_dev" || lower == "st_dev_p";
}

static bool hasAggregate(const cypher::Expression& expr) {
    return std::visit(
        [](const auto& ptr) -> bool {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                if (isAggregateFunctionName(ptr->name))
                    return true;
                for (const auto& arg : ptr->args)
                    if (hasAggregate(arg))
                        return true;
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                return hasAggregate(ptr->left) || hasAggregate(ptr->right);
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                return hasAggregate(ptr->operand);
            } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                return hasAggregate(ptr->object);
            } else if constexpr (std::is_same_v<Elem, cypher::MapExpr>) {
                for (const auto& [k, v] : ptr->entries)
                    if (hasAggregate(v))
                        return true;
            } else if constexpr (std::is_same_v<Elem, cypher::ListExpr>) {
                for (const auto& e : ptr->elements)
                    if (hasAggregate(e))
                        return true;
            } else if constexpr (std::is_same_v<Elem, cypher::AllExpr> || std::is_same_v<Elem, cypher::AnyExpr> ||
                                 std::is_same_v<Elem, cypher::NoneExpr> || std::is_same_v<Elem, cypher::SingleExpr>) {
                if (hasAggregate(ptr->list_expr))
                    return true;
                if (ptr->where_pred && hasAggregate(*ptr->where_pred))
                    return true;
            } else if constexpr (std::is_same_v<Elem, cypher::ListComprehension>) {
                if (hasAggregate(ptr->list_expr))
                    return true;
                if (ptr->where_pred && hasAggregate(*ptr->where_pred))
                    return true;
                if (ptr->projection && hasAggregate(*ptr->projection))
                    return true;
            } else if constexpr (std::is_same_v<Elem, cypher::CaseExpr>) {
                if (ptr->subject && hasAggregate(*ptr->subject))
                    return true;
                for (const auto& [w, t] : ptr->when_thens)
                    if (hasAggregate(w) || hasAggregate(t))
                        return true;
                if (ptr->else_expr && hasAggregate(*ptr->else_expr))
                    return true;
            } else if constexpr (std::is_same_v<Elem, cypher::SubscriptExpr>) {
                return hasAggregate(ptr->list) || hasAggregate(ptr->index);
            } else if constexpr (std::is_same_v<Elem, cypher::SliceExpr>) {
                if (hasAggregate(ptr->list))
                    return true;
                if (ptr->from && hasAggregate(*ptr->from))
                    return true;
                if (ptr->to && hasAggregate(*ptr->to))
                    return true;
            }
            return false;
        },
        expr);
}

// ==================== Pattern Comprehension Hoisting ====================

// Walk a Cypher AST and collect pointers to every PatternComprehension node.
// Used to drive the hoisting pass that turns each comprehension into a
// BoundPatternComprehensionApplyOp stacked above the input child.
/// Find a ListComprehension that is the expression itself or sits directly under
/// a chain of function calls (`size([x IN posts WHERE <pattern>])`).
///
/// The lowering used to test only the item's outermost node, so a comprehension
/// wrapped in a call never reached it and fell through to the row-wise evaluator,
/// where a pattern predicate is not applied and the unfiltered list length comes
/// back. Only calls are traversed: descending into arbitrary expression positions
/// changes how nested comprehensions bind and is a separate problem.
/// True when a bare pattern predicate inside `expr` binds or uses `name`,
/// e.g. `(x)-->(:Y)` binds `x`. Such a pattern is an ExistsExpr in the AST, and
/// `expressionReferencesVariable` deliberately walks only expression operands, so
/// it does not see these.
static bool patternPredicatesVariable(const cypher::Expression& expr, const std::string& name) {
    bool found = false;
    std::function<void(const cypher::Expression&)> walk = [&](const cypher::Expression& e) {
        if (found)
            return;
        std::visit(
            [&](const auto& ptr) {
                using Elem = typename std::decay_t<decltype(ptr)>::element_type;
                if (!ptr)
                    return;
                if constexpr (std::is_same_v<Elem, cypher::ExistsExpr>) {
                    if (patternBindsVariable(ptr->patterns, name)) {
                        found = true;
                        return;
                    }
                    if (ptr->where_pred)
                        walk(*ptr->where_pred);
                } else if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                    for (const auto& a : ptr->args)
                        walk(a);
                } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                    walk(ptr->left);
                    walk(ptr->right);
                } else if constexpr (std::is_same_v<Elem, cypher::ListExpr>) {
                    for (const auto& el : ptr->elements)
                        walk(el);
                } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                    walk(ptr->inner);
                } else if constexpr (std::is_same_v<Elem, cypher::ListComprehension>) {
                    walk(ptr->list_expr);
                    if (ptr->where_pred)
                        walk(*ptr->where_pred);
                    if (ptr->projection)
                        walk(*ptr->projection);
                } else if constexpr (std::is_same_v<Elem, cypher::ReduceExpr>) {
                    walk(ptr->init);
                    walk(ptr->list_expr);
                    walk(ptr->expr);
                } else if constexpr (std::is_same_v<Elem, cypher::PatternComprehension>) {
                    // A pattern bound here (e.g. `x` in `[(x)-->(:Y) | 1]`) is a
                    // reference to the enclosing comprehension's loop variable.
                    if (ptr->variable && *ptr->variable == name) {
                        found = true;
                        return;
                    }
                    if (patternBindsVariable(ptr->patterns, name)) {
                        found = true;
                        return;
                    }
                    if (ptr->where_pred)
                        walk(*ptr->where_pred);
                    if (ptr->projection)
                        walk(*ptr->projection);
                } else if constexpr (std::is_same_v<Elem, cypher::CaseExpr>) {
                    if (ptr->subject)
                        walk(*ptr->subject);
                    for (const auto& [w, t] : ptr->when_thens) {
                        walk(w);
                        walk(t);
                    }
                    if (ptr->else_expr)
                        walk(*ptr->else_expr);
                }
            },
            e);
    };
    walk(expr);
    return found;
}

/// Replace, in place, the ListComprehension node that
/// `findListComprehensionWithSizeContext` would return with a reference to the
/// list variable `replacement`.
///
/// The item must keep its surrounding expression: for
/// `size([x IN posts WHERE <pattern>])` the value returned to the user is the
/// *length*, not the list, so substituting the whole item for the variable would
/// change the output type and hand back the list itself.
static bool substituteListComprehensionUnderCalls(cypher::Expression& expr, const std::string& replacement) {
    if (std::holds_alternative<std::unique_ptr<cypher::ListComprehension>>(expr)) {
        auto var = std::make_unique<cypher::Variable>();
        var->name = replacement;
        expr = cypher::Expression(std::move(var));
        return true;
    }
    if (auto* fc = std::get_if<std::unique_ptr<cypher::FunctionCall>>(&expr)) {
        for (auto& a : (*fc)->args) {
            if (substituteListComprehensionUnderCalls(a, replacement))
                return true;
        }
    }
    return false;
}

/// Find the first list comprehension under a chain of function calls, and
/// report whether it is a direct argument of `size(...)`. Only that call
/// observes the list and it never looks at an element, so the lowering may keep
/// the elements at the topology stage. `size` nested under another call is
/// still fine: the LC's immediate parent is what matters.
static const cypher::ListComprehension* findListComprehensionWithSizeContext(const cypher::Expression& expr,
                                                                             bool& only_sized) {
    if (std::holds_alternative<std::unique_ptr<cypher::ListComprehension>>(expr))
        return std::get<std::unique_ptr<cypher::ListComprehension>>(expr).get();
    if (auto* fc = std::get_if<std::unique_ptr<cypher::FunctionCall>>(&expr)) {
        for (const auto& a : (*fc)->args) {
            if (std::holds_alternative<std::unique_ptr<cypher::ListComprehension>>(a)) {
                only_sized = ((*fc)->name == "size");
                return std::get<std::unique_ptr<cypher::ListComprehension>>(a).get();
            }
            bool child_sized = false;
            if (const auto* found = findListComprehensionWithSizeContext(a, child_sized)) {
                only_sized = child_sized;
                return found;
            }
        }
    }
    return nullptr;
}

static void collectPatternComprehensionsAST(const cypher::Expression& expr,
                                            std::vector<const cypher::PatternComprehension*>& out,
                                            Binder* binder = nullptr) {
    std::visit(
        [&](const auto& ptr) {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if constexpr (std::is_same_v<Elem, cypher::PatternComprehension>) {
                if (binder && binder->isReducePcLowered(ptr.get()))
                    return;
                out.push_back(ptr.get());
                // The projection / where_pred could in turn contain nested
                // pattern comprehensions; recurse to be safe.
                if (ptr->projection)
                    collectPatternComprehensionsAST(*ptr->projection, out, binder);
                if (ptr->where_pred)
                    collectPatternComprehensionsAST(*ptr->where_pred, out, binder);
            } else if constexpr (std::is_same_v<Elem, cypher::ExistsExpr>) {
                if (binder) {
                    if (const auto* pc = binder->internProjectionExistsPattern(*ptr))
                        out.push_back(pc);
                }
                if (ptr->where_pred)
                    collectPatternComprehensionsAST(*ptr->where_pred, out, binder);
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                collectPatternComprehensionsAST(ptr->left, out, binder);
                collectPatternComprehensionsAST(ptr->right, out, binder);
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                collectPatternComprehensionsAST(ptr->operand, out, binder);
            } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                collectPatternComprehensionsAST(ptr->inner, out, binder);
            } else if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                for (const auto& arg : ptr->args)
                    collectPatternComprehensionsAST(arg, out, binder);
            } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                collectPatternComprehensionsAST(ptr->object, out, binder);
            } else if constexpr (std::is_same_v<Elem, cypher::SubscriptExpr>) {
                collectPatternComprehensionsAST(ptr->list, out, binder);
                collectPatternComprehensionsAST(ptr->index, out, binder);
            } else if constexpr (std::is_same_v<Elem, cypher::SliceExpr>) {
                collectPatternComprehensionsAST(ptr->list, out, binder);
                if (ptr->from)
                    collectPatternComprehensionsAST(*ptr->from, out, binder);
                if (ptr->to)
                    collectPatternComprehensionsAST(*ptr->to, out, binder);
            } else if constexpr (std::is_same_v<Elem, cypher::CaseExpr>) {
                if (ptr->subject)
                    collectPatternComprehensionsAST(*ptr->subject, out, binder);
                for (const auto& [w, t] : ptr->when_thens) {
                    collectPatternComprehensionsAST(w, out, binder);
                    collectPatternComprehensionsAST(t, out, binder);
                }
                if (ptr->else_expr)
                    collectPatternComprehensionsAST(*ptr->else_expr, out, binder);
            } else if constexpr (std::is_same_v<Elem, cypher::ListExpr>) {
                for (const auto& e : ptr->elements)
                    collectPatternComprehensionsAST(e, out, binder);
            } else if constexpr (std::is_same_v<Elem, cypher::MapExpr>) {
                for (const auto& [k, v] : ptr->entries)
                    collectPatternComprehensionsAST(v, out, binder);
            } else if constexpr (std::is_same_v<Elem, cypher::AllExpr> || std::is_same_v<Elem, cypher::AnyExpr> ||
                                 std::is_same_v<Elem, cypher::NoneExpr> || std::is_same_v<Elem, cypher::SingleExpr>) {
                collectPatternComprehensionsAST(ptr->list_expr, out, binder);
                if (ptr->where_pred)
                    collectPatternComprehensionsAST(*ptr->where_pred, out, binder);
            } else if constexpr (std::is_same_v<Elem, cypher::ListComprehension>) {
                collectPatternComprehensionsAST(ptr->list_expr, out, binder);
                if (ptr->where_pred)
                    collectPatternComprehensionsAST(*ptr->where_pred, out, binder);
                if (ptr->projection)
                    collectPatternComprehensionsAST(*ptr->projection, out, binder);
            } else if constexpr (std::is_same_v<Elem, cypher::ReduceExpr>) {
                collectPatternComprehensionsAST(ptr->init, out, binder);
                collectPatternComprehensionsAST(ptr->list_expr, out, binder);
                collectPatternComprehensionsAST(ptr->expr, out, binder);
            }
        },
        expr);
}

// Collect the PatternComprehension nodes that were interned from an
// `ExistsExpr` — i.e. a pattern predicate in a boolean context
// (`EXISTS { ... }`, bare `(a)-[:R]-(b)`, `WHERE (a)-->(b)`).
//
// Such a comprehension is always consumed as `size(<list>) > 0`
// (see bindExpression's ExistsExpr case), so its collected list is dead. The
// physical operator is allowed to stop at the first matching row instead of
// building the full list, which is what makes `NOT (...)` cheap on a large
// correlated sub-plan.
template <typename Item>
static std::set<const cypher::PatternComprehension*>
collectExistenceDerivedPatterns(const std::vector<Item>& items,
                                const std::vector<cypher::OrderBy::SortItem>* order_by_items, Binder& binder) {
    std::set<const cypher::PatternComprehension*> out;
    auto walk = [&](const cypher::Expression& expr, auto&& self) -> void {
        std::visit(
            [&](const auto& ptr) {
                using Elem = typename std::decay_t<decltype(ptr)>::element_type;
                if constexpr (std::is_same_v<Elem, cypher::ExistsExpr>) {
                    if (const auto* pc = binder.internProjectionExistsPattern(*ptr))
                        out.insert(pc);
                    if (ptr->where_pred)
                        self(*ptr->where_pred, self);
                } else if constexpr (std::is_same_v<Elem, cypher::PatternComprehension>) {
                    // A user-visible comprehension is never existence-only; its
                    // list is returned. Only descend for nested EXISTS nodes.
                    if (ptr->projection)
                        self(*ptr->projection, self);
                    if (ptr->where_pred)
                        self(*ptr->where_pred, self);
                } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                    self(ptr->left, self);
                    self(ptr->right, self);
                } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                    self(ptr->operand, self);
                } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                    self(ptr->inner, self);
                } else if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                    for (const auto& arg : ptr->args)
                        self(arg, self);
                } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                    self(ptr->object, self);
                } else if constexpr (std::is_same_v<Elem, cypher::CaseExpr>) {
                    if (ptr->subject)
                        self(*ptr->subject, self);
                    for (const auto& [w, t] : ptr->when_thens) {
                        self(w, self);
                        self(t, self);
                    }
                    if (ptr->else_expr)
                        self(*ptr->else_expr, self);
                } else if constexpr (std::is_same_v<Elem, cypher::ListExpr>) {
                    for (const auto& e : ptr->elements)
                        self(e, self);
                } else if constexpr (std::is_same_v<Elem, cypher::MapExpr>) {
                    for (const auto& [k, v] : ptr->entries)
                        self(v, self);
                } else if constexpr (std::is_same_v<Elem, cypher::AllExpr> || std::is_same_v<Elem, cypher::AnyExpr> ||
                                     std::is_same_v<Elem, cypher::NoneExpr> ||
                                     std::is_same_v<Elem, cypher::SingleExpr>) {
                    self(ptr->list_expr, self);
                    if (ptr->where_pred)
                        self(*ptr->where_pred, self);
                } else if constexpr (std::is_same_v<Elem, cypher::ListComprehension>) {
                    self(ptr->list_expr, self);
                    if (ptr->where_pred)
                        self(*ptr->where_pred, self);
                    if (ptr->projection)
                        self(*ptr->projection, self);
                }
            },
            expr);
    };
    for (const auto& item : items)
        walk(item.expr, walk);
    if (order_by_items)
        for (const auto& si : *order_by_items)
            walk(si.expr, walk);
    return out;
}

// tree with the slot/name/type it should resolve to. The placeholder was
// created with only an AST pointer; the hoisting pass later learned where
// the corresponding Apply op emits its list column. We mutate in place
// because the placeholder is a value-type variant member.
static void patchPatternComprehensionPlaceholders(
    binder::BoundExpression& expr,
    const std::unordered_map<const cypher::PatternComprehension*,
                             std::tuple<binder::SlotId, std::string, binder::BoundType>>& patch_map,
    Binder& binder) {
    std::visit(
        [&](auto& ptr) {
            using T = std::decay_t<decltype(ptr)>;
            if constexpr (std::is_same_v<T, binder::BoundPatternComprehension>) {
                auto it = patch_map.find(ptr.ast);
                if (it != patch_map.end()) {
                    ptr.output_slot = std::get<0>(it->second);
                    ptr.output_name = std::get<1>(it->second);
                    ptr.result_type = std::move(std::get<2>(it->second));
                }
                if (ptr.as_boolean) {
                    auto bool_expr = binder.makePatternExistsExpression(ptr);
                    if (bool_expr)
                        expr = std::move(*bool_expr);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryOp>>) {
                patchPatternComprehensionPlaceholders(ptr->left, patch_map, binder);
                patchPatternComprehensionPlaceholders(ptr->right, patch_map, binder);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnaryOp>>) {
                patchPatternComprehensionPlaceholders(ptr->operand, patch_map, binder);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                for (auto& arg : ptr->args)
                    patchPatternComprehensionPlaceholders(arg, patch_map, binder);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>>) {
                patchPatternComprehensionPlaceholders(ptr->object, patch_map, binder);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLabelCast>>) {
                patchPatternComprehensionPlaceholders(ptr->object, patch_map, binder);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundList>>) {
                for (auto& elem : ptr->elements)
                    patchPatternComprehensionPlaceholders(elem, patch_map, binder);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMap>>) {
                for (auto& [k, v] : ptr->entries)
                    patchPatternComprehensionPlaceholders(v, patch_map, binder);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCase>>) {
                if (ptr->subject)
                    patchPatternComprehensionPlaceholders(*ptr->subject, patch_map, binder);
                for (auto& [w, t] : ptr->when_thens) {
                    patchPatternComprehensionPlaceholders(w, patch_map, binder);
                    patchPatternComprehensionPlaceholders(t, patch_map, binder);
                }
                if (ptr->else_expr)
                    patchPatternComprehensionPlaceholders(*ptr->else_expr, patch_map, binder);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSubscript>>) {
                patchPatternComprehensionPlaceholders(ptr->list, patch_map, binder);
                patchPatternComprehensionPlaceholders(ptr->index, patch_map, binder);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSlice>>) {
                patchPatternComprehensionPlaceholders(ptr->list, patch_map, binder);
                if (ptr->from)
                    patchPatternComprehensionPlaceholders(*ptr->from, patch_map, binder);
                if (ptr->to)
                    patchPatternComprehensionPlaceholders(*ptr->to, patch_map, binder);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAllExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundAnyExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundNoneExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSingleExpr>>) {
                patchPatternComprehensionPlaceholders(ptr->list_expr, patch_map, binder);
                if (ptr->where_pred)
                    patchPatternComprehensionPlaceholders(*ptr->where_pred, patch_map, binder);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundListComprehension>>) {
                patchPatternComprehensionPlaceholders(ptr->list_expr, patch_map, binder);
                if (ptr->where_pred)
                    patchPatternComprehensionPlaceholders(*ptr->where_pred, patch_map, binder);
                patchPatternComprehensionPlaceholders(ptr->projection, patch_map, binder);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundReduceExpr>>) {
                patchPatternComprehensionPlaceholders(ptr->init, patch_map, binder);
                patchPatternComprehensionPlaceholders(ptr->list_expr, patch_map, binder);
                patchPatternComprehensionPlaceholders(ptr->expr, patch_map, binder);
            }
        },
        expr);
}

// Hoist every PatternComprehension referenced from `items` (and optionally
// `order_by_items`) above `child` as a stack of BoundPatternComprehensionApplyOp
// nodes. Returns the new top operator and fills `patch_map` so the caller can
// subsequently rewrite the placeholders in bound projection expressions.
//
// `Item` must have `.expr` of type cypher::Expression. We accept a generic
// template so the same helper serves RETURN items and WITH items.
template <typename Item>
bool hoistPatternComprehensions(
    Binder& binder, BoundLogicalOperator& child, const std::vector<Item>& items,
    const std::vector<cypher::OrderBy::SortItem>* order_by_items,
    std::unordered_map<const cypher::PatternComprehension*, std::tuple<binder::SlotId, std::string, binder::BoundType>>&
        patch_map,
    const std::vector<std::string>& preset_corr_vars = {}) {
    std::vector<const cypher::PatternComprehension*> pc_asts;
    for (const auto& item : items)
        collectPatternComprehensionsAST(item.expr, pc_asts, &binder);
    if (order_by_items) {
        for (const auto& si : *order_by_items)
            collectPatternComprehensionsAST(si.expr, pc_asts, &binder);
    }
    if (pc_asts.empty())
        return true;

    // Dedupe by pointer (same AST node referenced twice would otherwise hoist
    // twice; TCK never does this, but cheap to guard).
    std::set<const cypher::PatternComprehension*> seen;
    // Comprehensions interned from a boolean-context pattern predicate
    // (`EXISTS { ... }` / a bare `(a)-[:R]-(b)`). Their collected list is only
    // ever consumed as `size(list) > 0`, so the physical operator may stop at
    // the first match instead of building the whole list.
    const std::set<const cypher::PatternComprehension*> existence_only =
        collectExistenceDerivedPatterns(items, order_by_items, binder);
    for (const auto* pc : pc_asts) {
        if (!seen.insert(pc).second)
            continue;
        std::vector<binder::BoundPatternComprehensionApplyOp::Correlation> corr;
        binder::SlotId out_slot = binder::INVALID_SLOT_ID;
        std::string out_name;
        binder::BoundType out_elem_type;
        auto apply_op = binder.bindPatternComprehension(*pc, std::move(child), corr, out_slot, out_name, out_elem_type,
                                                        preset_corr_vars);
        if (!apply_op) {
            return false;
        }
        if (existence_only.count(pc)) {
            std::visit(
                [](auto& v) {
                    using T = std::decay_t<decltype(v)>;
                    if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>) {
                        if (v)
                            v->existence_only = true;
                    }
                },
                *apply_op);
        }
        child = std::move(*apply_op);
        auto output = std::make_tuple(out_slot, out_name, binder::BoundType::List(out_elem_type));
        patch_map[pc] = output;
        // Let the subsequent bind walk resolve the original ExistsExpr into a
        // boolean predicate immediately, before enclosing operators type-check
        // it (e.g. NOT requires bool, not list).
        binder.projection_exists_outputs_[pc] = std::move(output);
    }
    return true;
}

// Detect ambiguous aggregation in ORDER BY expressions of aggregating
// queries: mixing aggregate and non-aggregate operands at the same BinaryOp
// level, where the non-aggregate side is itself a complex BinaryOp expression.
// e.g. `me.age + you.age + count(*)` → ADD(ADD(me.age, you.age), count(*))
// has a non-aggregate BinaryOp left and aggregate right → ambiguous.
// Simple non-aggregates (Variable, Literal, Parameter, PropertyAccess) mixed
// with aggregates are allowed (e.g. `age + count(*)`, `1 + avg(x)`).
// Caller must first confirm the expression contains an aggregate.
static bool isAmbiguousAggregationExpr(const cypher::Expression& expr) {
    auto* bin = std::get_if<std::unique_ptr<cypher::BinaryOp>>(&expr);
    if (!bin || !*bin)
        return false;
    bool left_has_agg = hasAggregate((*bin)->left);
    bool right_has_agg = hasAggregate((*bin)->right);
    if (left_has_agg != right_has_agg) {
        const auto& non_agg = left_has_agg ? (*bin)->right : (*bin)->left;
        // Ambiguous only when the non-aggregate side is a complex BinaryOp
        // (e.g. `me.age + you.age`). Simple expressions are allowed.
        if (std::get_if<std::unique_ptr<cypher::BinaryOp>>(&non_agg))
            return true;
    }
    return isAmbiguousAggregationExpr((*bin)->left) || isAmbiguousAggregationExpr((*bin)->right);
}

/// True when any aggregate function call appears inside another aggregate
/// call's argument list (e.g. count(count(*))).
static bool hasNestedAggregate(const cypher::Expression& expr, bool inside_aggregate = false);

static bool hasNestedAggregate(const cypher::Expression& expr, bool inside_aggregate) {
    return std::visit(
        [&](const auto& ptr) -> bool {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if (!ptr)
                return false;
            if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                if (isAggregateFunctionName(ptr->name)) {
                    if (inside_aggregate)
                        return true;
                    for (const auto& arg : ptr->args)
                        if (hasNestedAggregate(arg, true))
                            return true;
                    return false;
                }
                for (const auto& arg : ptr->args)
                    if (hasNestedAggregate(arg, inside_aggregate))
                        return true;
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                return hasNestedAggregate(ptr->left, inside_aggregate) ||
                       hasNestedAggregate(ptr->right, inside_aggregate);
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                return hasNestedAggregate(ptr->operand, inside_aggregate);
            } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                return hasNestedAggregate(ptr->inner, inside_aggregate);
            } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                return hasNestedAggregate(ptr->object, inside_aggregate);
            } else if constexpr (std::is_same_v<Elem, cypher::ListExpr>) {
                for (const auto& e : ptr->elements)
                    if (hasNestedAggregate(e, inside_aggregate))
                        return true;
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::MapExpr>) {
                for (const auto& [k, v] : ptr->entries) {
                    (void)k;
                    if (hasNestedAggregate(v, inside_aggregate))
                        return true;
                }
                return false;
            } else {
                return false;
            }
        },
        expr);
}

/// True when `rand()` appears inside an aggregate function's arguments.
/// Cypher treats non-deterministic functions in aggregations as
/// NonConstantExpression.
static bool hasRandInsideAggregate(const cypher::Expression& expr, bool inside_aggregate = false);

static bool hasRandInsideAggregate(const cypher::Expression& expr, bool inside_aggregate) {
    return std::visit(
        [&](const auto& ptr) -> bool {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if (!ptr)
                return false;
            if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                std::string lower;
                lower.reserve(ptr->name.size());
                for (unsigned char c : ptr->name)
                    lower.push_back(static_cast<char>(std::tolower(c)));
                if (inside_aggregate && lower == "rand")
                    return true;
                bool now_inside = inside_aggregate || isAggregateFunctionName(ptr->name);
                for (const auto& arg : ptr->args)
                    if (hasRandInsideAggregate(arg, now_inside))
                        return true;
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                return hasRandInsideAggregate(ptr->left, inside_aggregate) ||
                       hasRandInsideAggregate(ptr->right, inside_aggregate);
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                return hasRandInsideAggregate(ptr->operand, inside_aggregate);
            } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                return hasRandInsideAggregate(ptr->inner, inside_aggregate);
            } else {
                return false;
            }
        },
        expr);
}

/// True when a list comprehension appears anywhere in the expression.
/// List comprehensions introduce their own local variable scope; aggregates
/// inside them are already scoped to the comprehension, so they must not be
/// treated as ambiguous against the outer RETURN/WITH scope.
static bool containsListComprehension(const cypher::Expression& expr);

static bool containsListComprehension(const cypher::Expression& expr) {
    return std::visit(
        [](const auto& ptr) -> bool {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if (!ptr)
                return false;
            if constexpr (std::is_same_v<Elem, cypher::ListComprehension>) {
                return true;
            } else if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                for (const auto& arg : ptr->args)
                    if (containsListComprehension(arg))
                        return true;
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                return containsListComprehension(ptr->left) || containsListComprehension(ptr->right);
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                return containsListComprehension(ptr->operand);
            } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                return containsListComprehension(ptr->inner);
            } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                return containsListComprehension(ptr->object);
            } else if constexpr (std::is_same_v<Elem, cypher::MapExpr>) {
                for (const auto& [k, v] : ptr->entries) {
                    (void)k;
                    if (containsListComprehension(v))
                        return true;
                }
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::ListExpr>) {
                for (const auto& e : ptr->elements)
                    if (containsListComprehension(e))
                        return true;
                return false;
            } else {
                return false;
            }
        },
        expr);
}

// Collect all variable names appearing anywhere in an expression.
static void collectAllVariables(const cypher::Expression& expr, std::set<std::string>& vars);

/// Collect the names a pattern binds (its node and relationship variables).
///
/// A bare pattern predicate names variables that are *references* to the enclosing
/// scope when they are already bound there -- in
/// `[x IN posts WHERE (x)-[:HAS_TAG]->()<-[:HAS_INTEREST]-(p)]` the endpoint `p`
/// comes from the enclosing WITH. `collectAllVariables` never saw it, because it is
/// a pattern variable rather than a `Variable` expression, so `p` did not become a
/// correlation variable of the lowered comprehension. The inner sub-plan then could
/// not resolve it and the constraint the endpoint carries was dropped, which made
/// the comprehension match every element (6 where the answer is 3).
static void collectPatternVariables(const std::vector<cypher::PatternPart>& patterns, std::set<std::string>& vars) {
    for (const auto& pp : patterns) {
        if (pp.variable)
            vars.insert(*pp.variable);
        if (pp.element.node.variable)
            vars.insert(*pp.element.node.variable);
        for (const auto& [rel, node] : pp.element.chain) {
            if (rel.variable)
                vars.insert(*rel.variable);
            if (node.variable)
                vars.insert(*node.variable);
        }
    }
}

static void collectAllVariables(const cypher::Expression& expr, std::set<std::string>& vars) {
    std::visit(
        [&](const auto& ptr) {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if (!ptr)
                return;
            if constexpr (std::is_same_v<Elem, cypher::Variable>) {
                vars.insert(ptr->name);
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                collectAllVariables(ptr->left, vars);
                collectAllVariables(ptr->right, vars);
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                collectAllVariables(ptr->operand, vars);
            } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                collectAllVariables(ptr->object, vars);
            } else if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                for (const auto& arg : ptr->args)
                    collectAllVariables(arg, vars);
            } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                collectAllVariables(ptr->inner, vars);
            } else if constexpr (std::is_same_v<Elem, cypher::LabelCastExpr>) {
                collectAllVariables(ptr->object, vars);
            } else if constexpr (std::is_same_v<Elem, cypher::ListExpr>) {
                for (const auto& elem : ptr->elements)
                    collectAllVariables(elem, vars);
            } else if constexpr (std::is_same_v<Elem, cypher::MapExpr>) {
                for (const auto& [_, value] : ptr->entries)
                    collectAllVariables(value, vars);
            } else if constexpr (std::is_same_v<Elem, cypher::CaseExpr>) {
                if (ptr->subject)
                    collectAllVariables(*ptr->subject, vars);
                for (const auto& [when, then] : ptr->when_thens) {
                    collectAllVariables(when, vars);
                    collectAllVariables(then, vars);
                }
                if (ptr->else_expr)
                    collectAllVariables(*ptr->else_expr, vars);
            } else if constexpr (std::is_same_v<Elem, cypher::SubscriptExpr>) {
                collectAllVariables(ptr->list, vars);
                collectAllVariables(ptr->index, vars);
            } else if constexpr (std::is_same_v<Elem, cypher::SliceExpr>) {
                collectAllVariables(ptr->list, vars);
                if (ptr->from)
                    collectAllVariables(*ptr->from, vars);
                if (ptr->to)
                    collectAllVariables(*ptr->to, vars);
            } else if constexpr (std::is_same_v<Elem, cypher::ExistsExpr>) {
                collectPatternVariables(ptr->patterns, vars);
                if (ptr->where_pred)
                    collectAllVariables(*ptr->where_pred, vars);
            } else if constexpr (std::is_same_v<Elem, cypher::PatternComprehension>) {
                if (ptr->variable)
                    vars.insert(*ptr->variable);
                collectPatternVariables(ptr->patterns, vars);
                if (ptr->where_pred)
                    collectAllVariables(*ptr->where_pred, vars);
                if (ptr->projection)
                    collectAllVariables(*ptr->projection, vars);
            }
        },
        expr);
}

// Collect PatternComprehension nodes in a reduce body, stopping at a nested
// reduce: the nested reduce owns its own loop variable and gets its own list
// columns when it is lowered.
static void collectPcsInReduceBody(const cypher::Expression& expr,
                                   std::vector<const cypher::PatternComprehension*>& out) {
    std::visit(
        [&](const auto& ptr) {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if (!ptr)
                return;
            if constexpr (std::is_same_v<Elem, cypher::PatternComprehension>) {
                out.push_back(ptr.get());
                if (ptr->projection)
                    collectPcsInReduceBody(*ptr->projection, out);
                if (ptr->where_pred)
                    collectPcsInReduceBody(*ptr->where_pred, out);
            } else if constexpr (std::is_same_v<Elem, cypher::ReduceExpr>) {
                // A nested reduce is lowered independently; its body may refer
                // to the outer loop variable, which is not available here.
                return;
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                collectPcsInReduceBody(ptr->left, out);
                collectPcsInReduceBody(ptr->right, out);
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                collectPcsInReduceBody(ptr->operand, out);
            } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                collectPcsInReduceBody(ptr->inner, out);
            } else if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                for (const auto& arg : ptr->args)
                    collectPcsInReduceBody(arg, out);
            } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                collectPcsInReduceBody(ptr->object, out);
            } else if constexpr (std::is_same_v<Elem, cypher::SubscriptExpr>) {
                collectPcsInReduceBody(ptr->list, out);
                collectPcsInReduceBody(ptr->index, out);
            } else if constexpr (std::is_same_v<Elem, cypher::SliceExpr>) {
                collectPcsInReduceBody(ptr->list, out);
                if (ptr->from)
                    collectPcsInReduceBody(*ptr->from, out);
                if (ptr->to)
                    collectPcsInReduceBody(*ptr->to, out);
            } else if constexpr (std::is_same_v<Elem, cypher::CaseExpr>) {
                if (ptr->subject)
                    collectPcsInReduceBody(*ptr->subject, out);
                for (const auto& [w, t] : ptr->when_thens) {
                    collectPcsInReduceBody(w, out);
                    collectPcsInReduceBody(t, out);
                }
                if (ptr->else_expr)
                    collectPcsInReduceBody(*ptr->else_expr, out);
            } else if constexpr (std::is_same_v<Elem, cypher::ListExpr>) {
                for (const auto& e : ptr->elements)
                    collectPcsInReduceBody(e, out);
            } else if constexpr (std::is_same_v<Elem, cypher::MapExpr>) {
                for (const auto& [k, v] : ptr->entries)
                    collectPcsInReduceBody(v, out);
            } else if constexpr (std::is_same_v<Elem, cypher::AllExpr> || std::is_same_v<Elem, cypher::AnyExpr> ||
                                 std::is_same_v<Elem, cypher::NoneExpr> || std::is_same_v<Elem, cypher::SingleExpr>) {
                collectPcsInReduceBody(ptr->list_expr, out);
                if (ptr->where_pred)
                    collectPcsInReduceBody(*ptr->where_pred, out);
            } else if constexpr (std::is_same_v<Elem, cypher::ListComprehension>) {
                collectPcsInReduceBody(ptr->list_expr, out);
                if (ptr->where_pred)
                    collectPcsInReduceBody(*ptr->where_pred, out);
                if (ptr->projection)
                    collectPcsInReduceBody(*ptr->projection, out);
            }
        },
        expr);
}

static void collectReduceExprs(const cypher::Expression& expr, std::vector<const cypher::ReduceExpr*>& out) {
    std::visit(
        [&](const auto& ptr) {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if (!ptr)
                return;
            if constexpr (std::is_same_v<Elem, cypher::ReduceExpr>) {
                out.push_back(ptr.get());
                collectReduceExprs(ptr->init, out);
                collectReduceExprs(ptr->list_expr, out);
                collectReduceExprs(ptr->expr, out);
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                collectReduceExprs(ptr->left, out);
                collectReduceExprs(ptr->right, out);
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                collectReduceExprs(ptr->operand, out);
            } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                collectReduceExprs(ptr->inner, out);
            } else if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                for (const auto& arg : ptr->args)
                    collectReduceExprs(arg, out);
            } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                collectReduceExprs(ptr->object, out);
            } else if constexpr (std::is_same_v<Elem, cypher::SubscriptExpr>) {
                collectReduceExprs(ptr->list, out);
                collectReduceExprs(ptr->index, out);
            } else if constexpr (std::is_same_v<Elem, cypher::SliceExpr>) {
                collectReduceExprs(ptr->list, out);
                if (ptr->from)
                    collectReduceExprs(*ptr->from, out);
                if (ptr->to)
                    collectReduceExprs(*ptr->to, out);
            } else if constexpr (std::is_same_v<Elem, cypher::CaseExpr>) {
                if (ptr->subject)
                    collectReduceExprs(*ptr->subject, out);
                for (const auto& [w, t] : ptr->when_thens) {
                    collectReduceExprs(w, out);
                    collectReduceExprs(t, out);
                }
                if (ptr->else_expr)
                    collectReduceExprs(*ptr->else_expr, out);
            } else if constexpr (std::is_same_v<Elem, cypher::ListExpr>) {
                for (const auto& e : ptr->elements)
                    collectReduceExprs(e, out);
            } else if constexpr (std::is_same_v<Elem, cypher::MapExpr>) {
                for (const auto& [k, v] : ptr->entries)
                    collectReduceExprs(v, out);
            } else if constexpr (std::is_same_v<Elem, cypher::ListComprehension>) {
                collectReduceExprs(ptr->list_expr, out);
                if (ptr->where_pred)
                    collectReduceExprs(*ptr->where_pred, out);
                if (ptr->projection)
                    collectReduceExprs(*ptr->projection, out);
            } else if constexpr (std::is_same_v<Elem, cypher::PatternComprehension>) {
                if (ptr->projection)
                    collectReduceExprs(*ptr->projection, out);
                if (ptr->where_pred)
                    collectReduceExprs(*ptr->where_pred, out);
            }
        },
        expr);
}

bool Binder::lowerReducePatternComprehensions(BoundLogicalOperator& child,
                                              const std::vector<const cypher::Expression*>& exprs) {
    std::vector<const cypher::ReduceExpr*> reduces;
    for (const auto* expr : exprs) {
        if (expr)
            collectReduceExprs(*expr, reduces);
    }
    for (const auto* reduce : reduces) {
        std::vector<const cypher::PatternComprehension*> pcs;
        collectPcsInReduceBody(reduce->expr, pcs);
        for (const auto* pc : pcs) {
            if (reduce_pc_lists_.count(pc))
                continue;
            SlotId slot = INVALID_SLOT_ID;
            std::string name;
            BoundType elem_type;
            if (!lowerPatternComprehensionOverList(*reduce, *pc, child, slot, name, elem_type))
                return false;
            reduce_pc_lists_[pc] = ReducePcList{slot, std::move(name), std::move(elem_type)};
        }
    }
    return true;
}

bool Binder::lowerPatternComprehensionOverList(const cypher::ReduceExpr& reduce, const cypher::PatternComprehension& pc,
                                               BoundLogicalOperator& child, SlotId& out_slot, std::string& out_name,
                                               BoundType& out_element_type) {
    auto saved = ctx_.save();

    // Variables from the enclosing row that the list expression or the
    // pattern comprehension reads. The reduce loop variable is produced by the
    // UNWIND below, so it must not be part of the outer correlated source.
    std::set<std::string> outer_vars;
    collectAllVariables(reduce.list_expr, outer_vars);
    collectPatternVariables(pc.patterns, outer_vars);
    if (pc.where_pred)
        collectAllVariables(*pc.where_pred, outer_vars);
    if (pc.projection)
        collectAllVariables(*pc.projection, outer_vars);
    outer_vars.erase(reduce.variable);
    if (outer_vars.count(reduce.accumulator)) {
        ctx_.restore(saved);
        error("Unsupported: a pattern comprehension in a reduce body cannot reference the accumulator '" +
              reduce.accumulator + "'");
        return false;
    }
    // Pattern variables introduced by the comprehension itself are not outer
    // correlations; only names already bound in the enclosing scope are.
    for (auto it = outer_vars.begin(); it != outer_vars.end();) {
        if (!saved.symbols.count(*it))
            it = outer_vars.erase(it);
        else
            ++it;
    }

    ctx_.beginSubScope();
    BoundCorrelatedSourceOp source;
    std::vector<BoundPatternComprehensionApplyOp::Correlation> correlation;
    uint32_t col = 0;
    for (const auto& name : outer_vars) {
        auto it = saved.symbols.find(name);
        if (it == saved.symbols.end()) {
            ctx_.restore(saved);
            error("UndefinedVariable: Variable '" + name + "' not defined");
            return false;
        }
        ColumnInfo ci = it->second;
        ci.column_index = col++;
        ci.slot_id = it->second.slot_id;
        ctx_.symbols[name] = ci;

        source.variables.push_back(name);
        source.types.push_back(BoundType::clone(ci.type));
        source.column_indices.push_back(ci.column_index);
        source.slot_ids.push_back(ci.slot_id);
        BoundPatternComprehensionApplyOp::Correlation corr;
        corr.left_slot = ci.slot_id;
        corr.right_slot = ci.slot_id;
        corr.left_column = it->second.column_index;
        corr.left_var = name;
        correlation.push_back(std::move(corr));
    }

    auto bound_list = bindExpression(reduce.list_expr);
    if (!bound_list) {
        ctx_.restore(saved);
        return false;
    }
    const BoundType& list_type = getBoundExprType(*bound_list);
    BoundType elem_type = (list_type.kind == BoundTypeKind::LIST && list_type.element_type)
                              ? BoundType::clone(*list_type.element_type)
                              : BoundType::Any();
    uint32_t var_col = nextColumnIndex();
    ctx_.symbols[reduce.variable] = makeColumnInfo(reduce.variable, BoundType::clone(elem_type));
    (void)var_col;

    auto unwind = std::make_unique<BoundUnwindOp>();
    unwind->list_expr = std::move(*bound_list);
    unwind->variable = reduce.variable;
    unwind->variable_column_index = var_col;
    unwind->variable_slot_id = ctx_.symbols[reduce.variable].slot_id;
    unwind->child = BoundLogicalOperator(std::move(source));
    BoundLogicalOperator current = std::move(unwind);

    std::vector<BoundPatternComprehensionApplyOp::Correlation> pc_corr;
    SlotId pc_slot = INVALID_SLOT_ID;
    std::string pc_name;
    BoundType pc_elem_type;
    std::vector<std::string> preset_corr(outer_vars.begin(), outer_vars.end());
    preset_corr.push_back(reduce.variable);
    auto pc_plan =
        bindPatternComprehension(pc, std::move(current), pc_corr, pc_slot, pc_name, pc_elem_type, preset_corr);
    if (!pc_plan) {
        ctx_.restore(saved);
        return false;
    }
    current = std::move(*pc_plan);

    BoundType pc_list_type = BoundType::List(BoundType::clone(pc_elem_type));
    const function::FunctionDef* collect_fn = func_registry_.lookup("collect", {pc_list_type});
    if (!collect_fn)
        collect_fn = func_registry_.lookup("collect", {BoundType::Any()});
    if (!collect_fn) {
        ctx_.restore(saved);
        error("PatternComprehension: collect() not registered");
        return false;
    }

    std::string agg_name = "__rpc_agg_" + std::to_string(nextAnonId());
    BoundAggregateOp::AggregateItem agg_item;
    agg_item.func_def = collect_fn;
    agg_item.function_name = "collect";
    agg_item.arguments.push_back(BoundExpression(BoundColumnRef(0, pc_list_type, pc_name, pc_slot)));
    agg_item.alias = agg_name;
    agg_item.result_type = BoundType::List(BoundType::clone(pc_list_type));
    agg_item.keeps_nulls = true;

    auto agg = std::make_unique<BoundAggregateOp>();
    agg->aggregates.push_back(std::move(agg_item));
    agg->output_names.push_back(agg_name);
    agg->child = std::move(current);
    current = std::move(agg);

    ctx_.restore(saved);

    out_name = "__rpc_" + std::to_string(nextAnonId());
    out_slot = allocateNamedSlot(out_name);
    out_element_type = BoundType::clone(pc_list_type);

    auto apply = std::make_unique<BoundPatternComprehensionApplyOp>();
    apply->left = std::move(child);
    apply->right = std::move(current);
    apply->correlation = std::move(correlation);
    BoundPatternComprehensionApplyOp::Output out;
    out.slot_id = out_slot;
    out.name = out_name;
    out.element_type = BoundType::clone(out_element_type);
    apply->outputs.push_back(std::move(out));
    child = std::move(apply);

    ColumnInfo out_info;
    out_info.name = out_name;
    out_info.type = BoundType::List(BoundType::clone(out_element_type));
    out_info.column_index = nextColumnIndex();
    out_info.slot_id = out_slot;
    ctx_.symbols[out_name] = std::move(out_info);
    return true;
}

// GCC 13 在 -O3 下会把 std::variant（cypher::Expression，成员全是 unique_ptr）的 move
// 内联进 std::vector 的 _M_realloc_insert，然后误判成 "writing 1 byte into a region of
// size 0"（目标对象其实是 vector 刚分配的缓冲区）。实测与我们的写法无关：显式 move 构造、
// reserve(2)、就地 emplace 都拦不住；升级 GCC 之后应重新检查并删掉这两行。
#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wstringop-overflow"
#endif
bool Binder::lowerListComprehensionWithPatternComprehension(const cypher::ListComprehension& lc,
                                                            BoundLogicalOperator& child, SlotId& out_slot,
                                                            std::string& out_name, BoundType& out_elem_type,
                                                            bool size_only_output) {
    auto saved = ctx_.save();

    // Variables referenced from outside the list comprehension (the loop
    // variable itself is produced by the inner UNWIND).
    std::set<std::string> outer_vars;
    collectAllVariables(lc.list_expr, outer_vars);
    if (lc.where_pred)
        collectAllVariables(*lc.where_pred, outer_vars);
    if (lc.projection)
        collectAllVariables(*lc.projection, outer_vars);
    // collectAllVariables intentionally does not descend into pattern
    // comprehensions; gather outer references from their patterns/expressions
    // explicitly so patterns like `(n)-->(x)` can correlate on n as well.
    std::vector<const cypher::PatternComprehension*> nested_pcs;
    if (lc.where_pred)
        collectPatternComprehensionsAST(*lc.where_pred, nested_pcs);
    if (lc.projection)
        collectPatternComprehensionsAST(*lc.projection, nested_pcs);
    for (const auto* pc : nested_pcs) {
        if (pc->variable)
            outer_vars.insert(*pc->variable);
        for (const auto& pp : pc->patterns) {
            if (pp.element.node.variable)
                outer_vars.insert(*pp.element.node.variable);
            for (const auto& [rel, node] : pp.element.chain) {
                if (rel.variable)
                    outer_vars.insert(*rel.variable);
                if (node.variable)
                    outer_vars.insert(*node.variable);
            }
        }
        if (pc->where_pred)
            collectAllVariables(*pc->where_pred, outer_vars);
        if (pc->projection)
            collectAllVariables(*pc->projection, outer_vars);
    }
    outer_vars.erase(lc.variable);
    for (auto it = outer_vars.begin(); it != outer_vars.end();) {
        if (saved.symbols.count(*it) == 0)
            it = outer_vars.erase(it);
        else
            ++it;
    }

    // Build the right sub-plan in an independent scope. The correlated source
    // keeps the outer slots and semantic types so expressions like nodes(p)
    // see the same values as the original row-wise list comprehension.
    ctx_.beginSubScope();
    BoundCorrelatedSourceOp source;
    std::vector<BoundPatternComprehensionApplyOp::Correlation> correlation;
    uint32_t col = 0;
    for (const auto& name : outer_vars) {
        auto it = saved.symbols.find(name);
        if (it == saved.symbols.end()) {
            ctx_.restore(saved);
            error("UndefinedVariable: Variable '" + name + "' not defined");
            return false;
        }
        ColumnInfo ci = it->second;
        ci.column_index = col++;
        ci.slot_id = it->second.slot_id;
        ctx_.symbols[name] = ci;

        source.variables.push_back(name);
        source.types.push_back(BoundType::clone(ci.type));
        source.column_indices.push_back(ci.column_index);
        source.slot_ids.push_back(ci.slot_id);
        BoundPatternComprehensionApplyOp::Correlation corr2;
        corr2.left_slot = ci.slot_id;
        corr2.right_slot = ci.slot_id;
        corr2.left_column = it->second.column_index;
        corr2.left_var = name;
        correlation.push_back(std::move(corr2));
    }

    // UNWIND list_expr AS loop_var.
    auto bound_list = bindExpression(lc.list_expr);
    if (!bound_list) {
        ctx_.restore(saved);
        return false;
    }
    const BoundType& list_type = getBoundExprType(*bound_list);
    BoundType elem_type = (list_type.kind == BoundTypeKind::LIST && list_type.element_type)
                              ? BoundType::clone(*list_type.element_type)
                              : BoundType::Any();
    uint32_t var_col = nextColumnIndex();
    ctx_.symbols[lc.variable] = makeColumnInfo(lc.variable, BoundType::clone(elem_type));

    auto unwind = std::make_unique<BoundUnwindOp>();
    unwind->list_expr = std::move(*bound_list);
    unwind->variable = lc.variable;
    unwind->variable_column_index = var_col;
    unwind->variable_slot_id = ctx_.symbols[lc.variable].slot_id;
    unwind->child = BoundLogicalOperator(std::move(source));
    BoundLogicalOperator current = std::move(unwind);

    // Clone WHERE / projection once; hoisting and subsequent binding must use
    // the same AST nodes so the PatternComprehension patch map keys match.
    struct AstItem {
        cypher::Expression expr;
    };
    std::vector<AstItem> pc_items;
    std::optional<size_t> where_idx;
    std::optional<size_t> proj_idx;
    if (lc.where_pred) {
        AstItem item;
        item.expr = cloneAstExpression(*lc.where_pred);
        where_idx = pc_items.size();
        pc_items.push_back(std::move(item));
    }
    if (lc.projection) {
        AstItem item;
        item.expr = cloneAstExpression(*lc.projection);
        proj_idx = pc_items.size();
        pc_items.push_back(std::move(item));
    }

    std::unordered_map<const cypher::PatternComprehension*, std::tuple<SlotId, std::string, BoundType>> pc_patch_map;
    std::vector<std::string> pc_preset(outer_vars.begin(), outer_vars.end());
    if (!lc.variable.empty() && std::find(pc_preset.begin(), pc_preset.end(), lc.variable) == pc_preset.end())
        pc_preset.push_back(lc.variable);
    if (!hoistPatternComprehensions(*this, current, pc_items, nullptr, pc_patch_map, pc_preset)) {
        ctx_.restore(saved);
        return false;
    }

    // WHERE predicate is evaluated after the inner pattern comprehensions have
    // been computed for the current list element.
    if (where_idx) {
        auto bound_where = bindExpression(pc_items[*where_idx].expr);
        if (!bound_where) {
            ctx_.restore(saved);
            return false;
        }
        patchPatternComprehensionPlaceholders(*bound_where, pc_patch_map, *this);
        auto filter = std::make_unique<BoundFilterOp>();
        filter->predicate = std::move(*bound_where);
        filter->child = std::move(current);
        current = std::move(filter);
    }

    // The list comprehension keeps each *element* at most once: with a pattern
    // predicate the sub-plan produces one row per match, so a predicate like
    // `(x)-[:HAS_TAG]->()<-[:HAS_INTEREST]-(p)` yields one row per (x, tag) pair
    // and would otherwise push x into the list several times. neo4j returns the
    // deduplicated element list (`[1,1,1]`, not `[1,1,1,1,1,1]`), so collapse the
    // duplicates before collecting.
    BoundExpression proj_expr;
    if (proj_idx) {
        auto bound_proj = bindExpression(pc_items[*proj_idx].expr);
        if (!bound_proj) {
            ctx_.restore(saved);
            return false;
        }
        patchPatternComprehensionPlaceholders(*bound_proj, pc_patch_map, *this);
        proj_expr = std::move(*bound_proj);
    } else {
        cypher::Expression var_expr(std::make_unique<cypher::Variable>(lc.variable));
        auto bound_proj = bindExpression(var_expr);
        if (!bound_proj) {
            ctx_.restore(saved);
            return false;
        }
        proj_expr = std::move(*bound_proj);
    }
    BoundType proj_type = getBoundExprType(proj_expr);

    // collect(projection) collapses the per-element results into one list per
    // outer row. No group keys: the right sub-plan is executed once per outer
    // row by PatternComprehensionApplyPhysicalOp.
    const function::FunctionDef* collect_fn = func_registry_.lookup("collect", {proj_type});
    if (!collect_fn)
        collect_fn = func_registry_.lookup("collect", {BoundType::Any()});
    if (!collect_fn) {
        ctx_.restore(saved);
        error("ListComprehension: collect() not registered");
        return false;
    }

    BoundAggregateOp::AggregateItem agg_item;
    agg_item.func_def = collect_fn;
    agg_item.function_name = "collect";
    agg_item.arguments.push_back(std::move(proj_expr));
    agg_item.alias = "__lc_agg_" + std::to_string(nextAnonId());
    agg_item.result_type = BoundType::List(BoundType::clone(proj_type));
    agg_item.keeps_nulls = true;

    auto agg = std::make_unique<BoundAggregateOp>();
    agg->aggregates.push_back(std::move(agg_item));
    agg->output_names.push_back(agg->aggregates.back().alias);
    agg->child = std::move(current);
    current = std::move(agg);

    ctx_.restore(saved);

    // Wrap the right sub-plan in the same Apply operator used by ordinary
    // pattern comprehensions; the final list column is then a normal column
    // for downstream RETURN / WITH binding.
    out_name = "__lc_" + std::to_string(nextAnonId());
    out_slot = allocateNamedSlot(out_name);
    out_elem_type = BoundType::clone(proj_type);

    auto apply = std::make_unique<BoundPatternComprehensionApplyOp>();
    apply->left = std::move(child);
    apply->right = std::move(current);
    apply->correlation = std::move(correlation);
    apply->size_only_output = size_only_output;
    BoundPatternComprehensionApplyOp::Output out;
    out.slot_id = out_slot;
    out.name = out_name;
    out.element_type = BoundType::clone(proj_type);
    apply->outputs.push_back(std::move(out));
    child = std::move(apply);

    ColumnInfo out_info;
    out_info.name = out_name;
    out_info.type = BoundType::List(BoundType::clone(proj_type));
    out_info.column_index = nextColumnIndex();
    out_info.slot_id = out_slot;
    ctx_.symbols[out_name] = std::move(out_info);
    return true;
}

#if defined(__GNUC__) && !defined(__clang__)
#pragma GCC diagnostic pop
#endif

namespace {

/// True for boolean expressions made only of pattern-existence predicates and
/// boolean connectives. Such predicates are always true/false (never null), so
/// filtering a list with them preserves ALL/ANY/NONE/SINGLE semantics.
bool isPatternBooleanPredicate(const cypher::Expression& expr) {
    return std::visit(
        [](const auto& ptr) -> bool {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if (!ptr)
                return false;
            if constexpr (std::is_same_v<Elem, cypher::ExistsExpr>) {
                return true;
            } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                return isPatternBooleanPredicate(ptr->inner);
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                return ptr->op == cypher::UnaryOperator::NOT && isPatternBooleanPredicate(ptr->operand);
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                return (ptr->op == cypher::BinaryOperator::AND || ptr->op == cypher::BinaryOperator::OR) &&
                       isPatternBooleanPredicate(ptr->left) && isPatternBooleanPredicate(ptr->right);
            } else {
                return false;
            }
        },
        expr);
}

} // namespace

bool Binder::hoistQuantifierPatternPredicates(const cypher::Expression& pred, BoundLogicalOperator& child) {
    auto walk = [&](auto&& self, const cypher::Expression& expr) -> bool {
        return std::visit(
            [&](const auto& ptr) -> bool {
                using Elem = typename std::decay_t<decltype(ptr)>::element_type;
                if (!ptr)
                    return true;
                if constexpr (std::is_same_v<Elem, cypher::AllExpr> || std::is_same_v<Elem, cypher::AnyExpr> ||
                              std::is_same_v<Elem, cypher::NoneExpr> || std::is_same_v<Elem, cypher::SingleExpr>) {
                    if (ptr->where_pred && isPatternBooleanPredicate(*ptr->where_pred)) {
                        cypher::ListComprehension lc;
                        lc.variable = ptr->variable;
                        lc.list_expr = cloneAstExpression(ptr->list_expr);
                        lc.where_pred = cloneAstExpression(*ptr->where_pred);
                        lc.projection = std::make_unique<cypher::Literal>(cypher::Literal{true});
                        SlotId out_slot = INVALID_SLOT_ID;
                        std::string out_name;
                        BoundType elem_type;
                        if (!lowerListComprehensionWithPatternComprehension(lc, child, out_slot, out_name, elem_type,
                                                                            false))
                            return false;
                        QuantifierPatternList info;
                        info.slot = out_slot;
                        info.name = std::move(out_name);
                        info.list_type = BoundType::List(std::move(elem_type));
                        quantifier_pattern_lists_[ptr.get()] = std::move(info);
                    }
                    return true;
                } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                    return self(self, ptr->left) && self(self, ptr->right);
                } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                    return self(self, ptr->operand);
                } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                    return self(self, ptr->inner);
                } else if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                    for (const auto& arg : ptr->args)
                        if (!self(self, arg))
                            return false;
                    return true;
                } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                    return self(self, ptr->object);
                } else if constexpr (std::is_same_v<Elem, cypher::LabelCastExpr>) {
                    return self(self, ptr->object);
                } else if constexpr (std::is_same_v<Elem, cypher::ListExpr>) {
                    for (const auto& elem : ptr->elements)
                        if (!self(self, elem))
                            return false;
                    return true;
                } else if constexpr (std::is_same_v<Elem, cypher::MapExpr>) {
                    for (const auto& [_, value] : ptr->entries)
                        if (!self(self, value))
                            return false;
                    return true;
                } else if constexpr (std::is_same_v<Elem, cypher::CaseExpr>) {
                    if (ptr->subject && !self(self, *ptr->subject))
                        return false;
                    for (const auto& [when, then] : ptr->when_thens) {
                        if (!self(self, when) || !self(self, then))
                            return false;
                    }
                    return !ptr->else_expr || self(self, *ptr->else_expr);
                } else if constexpr (std::is_same_v<Elem, cypher::SubscriptExpr>) {
                    return self(self, ptr->list) && self(self, ptr->index);
                } else if constexpr (std::is_same_v<Elem, cypher::SliceExpr>) {
                    if (!self(self, ptr->list))
                        return false;
                    if (ptr->from && !self(self, *ptr->from))
                        return false;
                    return !ptr->to || self(self, *ptr->to);
                } else if constexpr (std::is_same_v<Elem, cypher::ReduceExpr>) {
                    return self(self, ptr->init) && self(self, ptr->list_expr) && self(self, ptr->expr);
                } else if constexpr (std::is_same_v<Elem, cypher::ListComprehension>) {
                    if (!self(self, ptr->list_expr))
                        return false;
                    if (ptr->where_pred && !self(self, *ptr->where_pred))
                        return false;
                    return !ptr->projection || self(self, *ptr->projection);
                } else if constexpr (std::is_same_v<Elem, cypher::ExistsExpr>) {
                    return !ptr->where_pred || self(self, *ptr->where_pred);
                } else if constexpr (std::is_same_v<Elem, cypher::PatternComprehension>) {
                    if (ptr->where_pred && !self(self, *ptr->where_pred))
                        return false;
                    return !ptr->projection || self(self, *ptr->projection);
                }
                return true;
            },
            expr);
    };
    return walk(walk, pred);
}

// Collect variables from expressions OUTSIDE aggregate function calls.
// Variables inside aggregate calls (e.g. `n` in `collect(n)`) are skipped
// because they are properly aggregated.
static void collectNonAggregateVariables(const cypher::Expression& expr, std::set<std::string>& vars,
                                         const std::set<std::string>& grouping_key_strs) {
    std::visit(
        [&](const auto& ptr) {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if (!ptr)
                return;
            if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                if (isAggregateFunctionName(ptr->name))
                    return; // aggregate call: skip variables inside
                for (const auto& arg : ptr->args)
                    collectNonAggregateVariables(arg, vars, grouping_key_strs);
            } else if constexpr (std::is_same_v<Elem, cypher::Variable>) {
                vars.insert(ptr->name);
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                collectNonAggregateVariables(ptr->left, vars, grouping_key_strs);
                collectNonAggregateVariables(ptr->right, vars, grouping_key_strs);
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                collectNonAggregateVariables(ptr->operand, vars, grouping_key_strs);
            } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                collectNonAggregateVariables(ptr->object, vars, grouping_key_strs);
            } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                collectNonAggregateVariables(ptr->inner, vars, grouping_key_strs);
            } else if constexpr (std::is_same_v<Elem, cypher::ListExpr>) {
                for (const auto& e : ptr->elements)
                    collectNonAggregateVariables(e, vars, grouping_key_strs);
            } else if constexpr (std::is_same_v<Elem, cypher::MapExpr>) {
                for (const auto& [k, v] : ptr->entries)
                    collectNonAggregateVariables(v, vars, grouping_key_strs);
            } else if constexpr (std::is_same_v<Elem, cypher::ListComprehension>) {
                if (ptr->projection)
                    collectNonAggregateVariables(*ptr->projection, vars, grouping_key_strs);
                if (ptr->where_pred)
                    collectNonAggregateVariables(*ptr->where_pred, vars, grouping_key_strs);
                // Don't collect the loop variable
            } else if constexpr (std::is_same_v<Elem, cypher::CaseExpr>) {
                if (ptr->subject)
                    collectNonAggregateVariables(*ptr->subject, vars, grouping_key_strs);
                for (const auto& [w, t] : ptr->when_thens) {
                    collectNonAggregateVariables(w, vars, grouping_key_strs);
                    collectNonAggregateVariables(t, vars, grouping_key_strs);
                }
                if (ptr->else_expr)
                    collectNonAggregateVariables(*ptr->else_expr, vars, grouping_key_strs);
            } else if constexpr (std::is_same_v<Elem, cypher::SubscriptExpr>) {
                collectNonAggregateVariables(ptr->list, vars, grouping_key_strs);
                collectNonAggregateVariables(ptr->index, vars, grouping_key_strs);
            } else if constexpr (std::is_same_v<Elem, cypher::SliceExpr>) {
                collectNonAggregateVariables(ptr->list, vars, grouping_key_strs);
                if (ptr->from)
                    collectNonAggregateVariables(*ptr->from, vars, grouping_key_strs);
                if (ptr->to)
                    collectNonAggregateVariables(*ptr->to, vars, grouping_key_strs);
            }
        },
        expr);
}

// Validate ORDER BY expression for aggregating WITH.  Rules:
// - Aggregate calls matching a projection aggregate (by expression string) → OK
// - Aggregate calls NOT matching → arguments' variables must be projected names
// - Non-aggregate expressions matching a grouping key expression → OK
// - Other Variables → must be projected names, else UndefinedVariable
// Returns false and sets err_var on failure.
static bool validateAggOrderByExpr(const cypher::Expression& expr, const std::set<std::string>& projection_aggs,
                                   const std::set<std::string>& grouping_key_exprs,
                                   const std::set<std::string>& projected_names, std::string& err_var) {
    return std::visit(
        [&](const auto& ptr) -> bool {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if (!ptr)
                return true;

            if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                if (isAggregateFunctionName(ptr->name)) {
                    if (projection_aggs.count(cypher::expressionToString(expr)))
                        return true;
                    // Non-matching aggregate: arguments must use projected names only
                    for (const auto& arg : ptr->args) {
                        std::set<std::string> vars;
                        collectAllVariables(arg, vars);
                        for (const auto& v : vars) {
                            if (!projected_names.count(v)) {
                                err_var = v;
                                return false;
                            }
                        }
                    }
                    return true;
                }
                for (const auto& arg : ptr->args)
                    if (!validateAggOrderByExpr(arg, projection_aggs, grouping_key_exprs, projected_names, err_var))
                        return false;
                return true;
            } else if constexpr (std::is_same_v<Elem, cypher::Variable>) {
                if (projected_names.count(ptr->name))
                    return true;
                err_var = ptr->name;
                return false;
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                if (grouping_key_exprs.count(cypher::expressionToString(expr)))
                    return true;
                return validateAggOrderByExpr(ptr->left, projection_aggs, grouping_key_exprs, projected_names,
                                              err_var) &&
                       validateAggOrderByExpr(ptr->right, projection_aggs, grouping_key_exprs, projected_names,
                                              err_var);
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                return validateAggOrderByExpr(ptr->operand, projection_aggs, grouping_key_exprs, projected_names,
                                              err_var);
            } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                if (grouping_key_exprs.count(cypher::expressionToString(expr)))
                    return true;
                return validateAggOrderByExpr(ptr->object, projection_aggs, grouping_key_exprs, projected_names,
                                              err_var);
            } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                return validateAggOrderByExpr(ptr->inner, projection_aggs, grouping_key_exprs, projected_names,
                                              err_var);
            }
            return true; // Literals, parameters, etc.
        },
        expr);
}

// ==================== Aggregate Extraction & Replacement ====================

/// Walk a BoundExpression tree, replacing every aggregate BoundFunctionCall with
/// a BoundVariableRef to an anonymous column (__agg_0, __agg_1, ...).
/// The extracted aggregate info is pushed into `out_aggs`.
static void walkAndReplaceAggCalls(binder::BoundExpression& expr,
                                   std::vector<BoundAggregateOp::AggregateItem>& out_aggs, uint32_t& agg_idx,
                                   size_t group_keys_size) {
    std::visit(
        [&](auto& ptr) {
            using T = std::decay_t<decltype(ptr)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                if (ptr->func_def->is_aggregate) {
                    // Extract aggregate info.
                    BoundAggregateOp::AggregateItem item;
                    item.func_def = ptr->func_def;
                    item.distinct = ptr->distinct;
                    item.result_type = ptr->return_type;
                    item.function_name = ptr->func_def->name;
                    for (auto& arg : ptr->args)
                        item.arguments.push_back(std::move(arg));
                    out_aggs.push_back(std::move(item));

                    // Replace this node with a BoundColumnRef pointing at the new
                    // aggregate's output column. Index = group_keys_size + position
                    // of this item in out_aggs (just pushed, so size-1).
                    std::string anon_name = "__agg_" + std::to_string(agg_idx++);
                    auto ret_type = out_aggs.back().result_type;
                    out_aggs.back().alias = anon_name;
                    uint32_t col_idx = static_cast<uint32_t>(group_keys_size + out_aggs.size() - 1);
                    expr = binder::BoundColumnRef{col_idx, std::move(ret_type), std::move(anon_name), INVALID_SLOT_ID};
                    return; // MUST return: ptr is now a dangling reference
                } else {
                    // Non-aggregate function: recurse into args.
                    for (auto& arg : ptr->args)
                        walkAndReplaceAggCalls(arg, out_aggs, agg_idx, group_keys_size);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryOp>>) {
                walkAndReplaceAggCalls(ptr->left, out_aggs, agg_idx, group_keys_size);
                walkAndReplaceAggCalls(ptr->right, out_aggs, agg_idx, group_keys_size);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnaryOp>>) {
                walkAndReplaceAggCalls(ptr->operand, out_aggs, agg_idx, group_keys_size);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundList>>) {
                for (auto& elem : ptr->elements)
                    walkAndReplaceAggCalls(elem, out_aggs, agg_idx, group_keys_size);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMap>>) {
                for (auto& [k, v] : ptr->entries)
                    walkAndReplaceAggCalls(v, out_aggs, agg_idx, group_keys_size);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAllExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundAnyExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundNoneExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSingleExpr>>) {
                walkAndReplaceAggCalls(ptr->list_expr, out_aggs, agg_idx, group_keys_size);
                if (ptr->where_pred)
                    walkAndReplaceAggCalls(*ptr->where_pred, out_aggs, agg_idx, group_keys_size);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundListComprehension>>) {
                walkAndReplaceAggCalls(ptr->list_expr, out_aggs, agg_idx, group_keys_size);
                if (ptr->where_pred)
                    walkAndReplaceAggCalls(*ptr->where_pred, out_aggs, agg_idx, group_keys_size);
                walkAndReplaceAggCalls(ptr->projection, out_aggs, agg_idx, group_keys_size);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSubscript>>) {
                walkAndReplaceAggCalls(ptr->list, out_aggs, agg_idx, group_keys_size);
                walkAndReplaceAggCalls(ptr->index, out_aggs, agg_idx, group_keys_size);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSlice>>) {
                walkAndReplaceAggCalls(ptr->list, out_aggs, agg_idx, group_keys_size);
                if (ptr->from)
                    walkAndReplaceAggCalls(*ptr->from, out_aggs, agg_idx, group_keys_size);
                if (ptr->to)
                    walkAndReplaceAggCalls(*ptr->to, out_aggs, agg_idx, group_keys_size);
            }
        },
        expr);
}

/// Recompute the physical column index and slot of internal `__agg_N`
/// references once the final number of group keys and the aggregate slots are
/// known. AggregateOp outputs all group keys first, then every aggregate
/// column in the order it was collected.
static void retargetAggregateColumnRefs(binder::BoundExpression& expr,
                                        const std::unordered_map<std::string, size_t>& internal_ordinals,
                                        const std::unordered_map<std::string, SlotId>& internal_slots,
                                        size_t group_keys_size) {
    std::visit(
        [&](auto& ptr) {
            using T = std::decay_t<decltype(ptr)>;
            if constexpr (std::is_same_v<T, binder::BoundColumnRef>) {
                auto it = internal_ordinals.find(ptr.name);
                if (it != internal_ordinals.end()) {
                    ptr.column_index = static_cast<uint32_t>(group_keys_size + it->second);
                    auto slot_it = internal_slots.find(ptr.name);
                    if (slot_it != internal_slots.end())
                        ptr.slot_id = slot_it->second;
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryOp>>) {
                retargetAggregateColumnRefs(ptr->left, internal_ordinals, internal_slots, group_keys_size);
                retargetAggregateColumnRefs(ptr->right, internal_ordinals, internal_slots, group_keys_size);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnaryOp>>) {
                retargetAggregateColumnRefs(ptr->operand, internal_ordinals, internal_slots, group_keys_size);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                for (auto& arg : ptr->args)
                    retargetAggregateColumnRefs(arg, internal_ordinals, internal_slots, group_keys_size);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundList>>) {
                for (auto& elem : ptr->elements)
                    retargetAggregateColumnRefs(elem, internal_ordinals, internal_slots, group_keys_size);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMap>>) {
                for (auto& [k, v] : ptr->entries) {
                    (void)k;
                    retargetAggregateColumnRefs(v, internal_ordinals, internal_slots, group_keys_size);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCase>>) {
                if (ptr->subject)
                    retargetAggregateColumnRefs(*ptr->subject, internal_ordinals, internal_slots, group_keys_size);
                for (auto& [w, t] : ptr->when_thens) {
                    retargetAggregateColumnRefs(w, internal_ordinals, internal_slots, group_keys_size);
                    retargetAggregateColumnRefs(t, internal_ordinals, internal_slots, group_keys_size);
                }
                if (ptr->else_expr)
                    retargetAggregateColumnRefs(*ptr->else_expr, internal_ordinals, internal_slots, group_keys_size);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSubscript>>) {
                retargetAggregateColumnRefs(ptr->list, internal_ordinals, internal_slots, group_keys_size);
                retargetAggregateColumnRefs(ptr->index, internal_ordinals, internal_slots, group_keys_size);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSlice>>) {
                retargetAggregateColumnRefs(ptr->list, internal_ordinals, internal_slots, group_keys_size);
                if (ptr->from)
                    retargetAggregateColumnRefs(*ptr->from, internal_ordinals, internal_slots, group_keys_size);
                if (ptr->to)
                    retargetAggregateColumnRefs(*ptr->to, internal_ordinals, internal_slots, group_keys_size);
            }
        },
        expr);
}

// ==================== SKIP/LIMIT Helper ====================
std::optional<SkipLimitValue> Binder::bindSkipLimit(const cypher::Expression& expr, const char* clause_name) {
    // Literals are validated at compile time; every other accepted form
    // (parameters, variable-free constant expressions) is evaluated and
    // validated once at runtime. Parameters keep their runtime error phase.
    if (std::holds_alternative<std::unique_ptr<cypher::Literal>>(expr)) {
        auto bound = bindExpression(expr);
        if (!bound)
            return std::nullopt;
        if (!std::holds_alternative<BoundLiteral>(*bound)) {
            error(std::string("SemanticError: ") + clause_name + " must be a constant expression");
            return std::nullopt;
        }
        auto& lit = std::get<BoundLiteral>(*bound);
        if (!std::holds_alternative<int64_t>(lit.value)) {
            error(std::string("SemanticError: ") + clause_name + " must be an integer");
            return std::nullopt;
        }
        auto val = std::get<int64_t>(lit.value);
        if (val < 0) {
            error(std::string("SemanticError: ") + clause_name + " must be a non-negative integer");
            return std::nullopt;
        }
        SkipLimitValue result;
        result.is_constant = true;
        result.constant = val;
        return result;
    }

    if (expressionReferencesAnyVariable(expr)) {
        error(std::string("SemanticError: ") + clause_name + " must be a constant expression");
        return std::nullopt;
    }

    auto bound = bindExpression(expr);
    if (!bound)
        return std::nullopt;

    SkipLimitValue result;
    result.is_constant = false;
    result.runtime_expr = std::move(*bound);
    return result;
}

static std::unique_ptr<BoundSkipOp> makeBoundSkipOp(SkipLimitValue value) {
    auto op = std::make_unique<BoundSkipOp>();
    if (value.is_constant) {
        op->constant = value.constant;
    } else {
        op->expr = std::move(value.runtime_expr);
    }
    return op;
}

static std::unique_ptr<BoundLimitOp> makeBoundLimitOp(SkipLimitValue value) {
    auto op = std::make_unique<BoundLimitOp>();
    if (value.is_constant) {
        op->constant = value.constant;
    } else {
        op->expr = std::move(value.runtime_expr);
    }
    return op;
}

// ==================== RETURN Binding ====================

std::optional<BoundLogicalOperator> Binder::bindReturn(const cypher::ReturnClause& ret, BoundLogicalOperator child) {
    // Handle RETURN *: build projection items from all variables in scope
    // We cannot modify the const ret, so we build the projection inline
    // and then fall through to the normal bindReturn logic.
    // Instead, we build the items vector here and use it directly.
    if (ret.return_all && ret.items.empty()) {
        // Build a projection over all visible variables. Cypher orders the
        // RETURN * columns lexicographically by variable name; anonymous
        // internal bindings are not user-visible.
        auto proj = std::make_unique<BoundProjectOp>();
        std::vector<const ColumnInfo*> sorted_symbols;
        for (const auto& [name, col_info] : ctx_.symbols) {
            if (name.starts_with("__anon_"))
                continue;
            sorted_symbols.push_back(&col_info);
        }
        if (sorted_symbols.empty()) {
            error("SyntaxError: NoVariablesInScope: RETURN * requires at least one visible variable");
            return std::nullopt;
        }
        std::sort(sorted_symbols.begin(), sorted_symbols.end(),
                  [](const ColumnInfo* a, const ColumnInfo* b) { return a->name < b->name; });
        for (const auto* col_info : sorted_symbols) {
            auto bound_expr = std::make_optional<BoundExpression>(BoundColumnRef(
                col_info->column_index, col_info->type, col_info->name, col_info->slot_id, col_info->scope_id));
            BoundProjectOp::ProjectItem proj_item;
            proj_item.expr = std::move(*bound_expr);
            proj_item.alias = col_info->name;
            proj_item.result_type = getBoundExprType(proj_item.expr);
            proj_item.slot = projectionSlotFor(proj_item.expr, proj_item.alias);
            proj->items.push_back(std::move(proj_item));

            ColumnInfo out_info;
            out_info.name = col_info->name;
            out_info.type = proj_item.result_type;
            out_info.column_index = static_cast<uint32_t>(proj->items.size() - 1);
            ctx_.return_columns.push_back(std::move(out_info));
        }

        // Same pipeline as the regular non-aggregating RETURN path:
        // child → Sort → Project → Distinct → Skip → Limit. Sort runs before
        // Project so ORDER BY can reference the original in-scope variables.
        BoundLogicalOperator child_op = std::move(child);
        if (ret.order_by) {
            auto sort = std::make_unique<BoundSortOp>();
            for (const auto& si : ret.order_by->items) {
                auto bound_key = bindExpression(si.expr);
                if (!bound_key)
                    continue;
                BoundSortOp::SortItem sort_item;
                sort_item.expr = std::move(*bound_key);
                sort_item.direction = si.direction;
                sort->items.push_back(std::move(sort_item));
            }
            sort->child = std::move(child_op);
            child_op = std::move(sort);
        }
        proj->child = std::move(child_op);
        BoundLogicalOperator current = std::move(proj);

        // DISTINCT removes duplicates *before* SKIP/LIMIT: `RETURN DISTINCT x
        // LIMIT 3` must yield up to three distinct values, not three rows that
        // are then deduplicated (openCypher/neo4j semantics).
        if (ret.distinct) {
            auto distinct = std::make_unique<BoundDistinctOp>();
            distinct->child = std::move(current);
            current = std::move(distinct);
        }
        if (ret.skip) {
            auto skip_spec = bindSkipLimit(*ret.skip, "SKIP");
            if (!skip_spec)
                return std::nullopt;
            auto skip = makeBoundSkipOp(std::move(*skip_spec));
            skip->child = std::move(current);
            current = std::move(skip);
        }
        if (ret.limit) {
            auto limit_spec = bindSkipLimit(*ret.limit, "LIMIT");
            if (!limit_spec)
                return std::nullopt;
            auto limit = makeBoundLimitOp(std::move(*limit_spec));
            limit->child = std::move(current);
            current = std::move(limit);
        }
        return current;
    }

    // Cypher forbids duplicate RETURN column names, including the implicit
    // name derived from the written expression (`RETURN 1+1, 1+1` is allowed
    // only if the resulting names differ — same name is a conflict).
    {
        std::set<std::string> seen;
        for (const auto& item : ret.items) {
            std::string alias = projectionAliasOf(item);
            if (!seen.insert(alias).second) {
                error("SyntaxError: ColumnNameConflict: duplicate column alias '" + alias + "' in RETURN");
                return std::nullopt;
            }
        }
    }

    // Lower top-level list comprehensions that contain pattern comprehensions.
    // Their loop variable only exists inside the row-wise list comprehension,
    // so the ordinary PC hoisting pass (which runs at plan level) cannot
    // correlate on it.
    struct ReturnItemView {
        const cypher::Expression& expr;
        const std::optional<std::string>& alias;
        std::string source_text;
    };
    std::vector<cypher::Expression> lowered_exprs;
    lowered_exprs.reserve(ret.items.size());
    std::vector<ReturnItemView> items;
    items.reserve(ret.items.size());
    for (const auto& item : ret.items) {
        bool lc_only_sized = false;
        const auto* lc = findListComprehensionWithSizeContext(item.expr, lc_only_sized);
        std::vector<const cypher::PatternComprehension*> pc_asts;
        if (lc) {
            if (lc->where_pred)
                collectPatternComprehensionsAST(*lc->where_pred, pc_asts, this);
            if (lc->projection)
                collectPatternComprehensionsAST(*lc->projection, pc_asts, this);
        }
        // A comprehension whose body (WHERE or projection) never mentions the loop
        // variable is constant for the whole outer row: it keeps every element or
        // none of them. The pattern path would emit one element per match instead,
        // which is a different answer, so those stay on the row-wise evaluator.
        // Check BOTH parts: `[x IN nodes(p) | size([(x)-->(:Y) | 1])]` has no WHERE
        // and references the loop variable only in its projection.
        // Evaluated part by part, because a comprehension with no WHERE keeps every
        // element whose projection uses the loop variable, and one with a WHERE
        // filters per element. `expressionReferencesVariable` alone is not enough:
        // it does not look at the variables a bare pattern predicate binds, and
        // `(x)-->(:Y)` is exactly that (an ExistsExpr in the AST), so a projection
        // like `size([(x)-->(:Y) | 1])` reads as not referencing `x`.
        auto part_uses_loop_var = [&](const cypher::Expression& e) {
            return expressionReferencesVariable(e, lc->variable) || patternPredicatesVariable(e, lc->variable);
        };
        bool body_uses_loop_var = false;
        if (lc && !lc->variable.empty()) {
            const bool where_uses = lc->where_pred && part_uses_loop_var(*lc->where_pred);
            const bool proj_uses = lc->projection && part_uses_loop_var(*lc->projection);
            if (where_uses || proj_uses)
                body_uses_loop_var = true;
            // No WHERE and no projection: the body is the loop variable itself.
            if (!lc->where_pred && !lc->projection)
                body_uses_loop_var = true;
        }
        if (!pc_asts.empty() && body_uses_loop_var) {
            SlotId out_slot = INVALID_SLOT_ID;
            std::string out_name;
            BoundType out_elem_type;
            if (!lowerListComprehensionWithPatternComprehension(*lc, child, out_slot, out_name, out_elem_type,
                                                                lc_only_sized))
                return std::nullopt;
            cypher::Expression rewritten = cloneAstExpression(item.expr);
            if (!substituteListComprehensionUnderCalls(rewritten, out_name))
                return std::nullopt;
            lowered_exprs.push_back(std::move(rewritten));
            items.push_back({lowered_exprs.back(), item.alias, item.source_text});
        } else {
            items.push_back({item.expr, item.alias, item.source_text});
        }
    }

    // Check for aggregate functions in return items (recursively)
    bool has_aggregate = false;
    for (const auto& item : items) {
        if (hasAggregate(item.expr)) {
            has_aggregate = true;
            break;
        }
    }

    if (has_aggregate) {
        // Compile-time aggregate semantics shared with WITH.
        for (const auto& item : items) {
            if (hasNestedAggregate(item.expr)) {
                error("SyntaxError: NestedAggregation: aggregate functions cannot be nested");
                return std::nullopt;
            }
            if (hasRandInsideAggregate(item.expr)) {
                error("SyntaxError: NonConstantExpression: non-deterministic functions are not "
                      "allowed inside aggregations");
                return std::nullopt;
            }
        }

        std::set<std::string> grouping_vars;
        for (const auto& item : items) {
            if (!hasAggregate(item.expr))
                collectAllVariables(item.expr, grouping_vars);
        }
        for (const auto& item : items) {
            if (auto* fc = std::get_if<std::unique_ptr<cypher::FunctionCall>>(&item.expr)) {
                if (fc && *fc && isAggregateFunctionName((*fc)->name))
                    continue; // simple aggregate — its arguments are aggregated
            }
            if (!hasAggregate(item.expr))
                continue;
            // List comprehensions introduce their own local loop variable;
            // aggregates inside them (e.g. collect(r)) are already scoped to
            // the comprehension and must not trigger ambiguity checks against
            // the outer RETURN scope.
            if (containsListComprehension(item.expr))
                continue;
            if (isAmbiguousAggregationExpr(item.expr)) {
                error("SyntaxError: AmbiguousAggregationExpression: expression mixes aggregate "
                      "and non-aggregate operations");
                return std::nullopt;
            }
            std::set<std::string> non_agg_vars;
            collectNonAggregateVariables(item.expr, non_agg_vars, {});
            for (const auto& var : non_agg_vars) {
                if (!grouping_vars.count(var)) {
                    error("SyntaxError: AmbiguousAggregationExpression: expression mixes aggregate "
                          "and non-aggregate operations");
                    return std::nullopt;
                }
            }
        }
    }

    // A PC inside a reduce body depends on the current list element. Lower
    // each such PC to a per-element list column before the usual clause-level
    // PC hoisting; bindExpression then reads it as list[index].
    {
        std::vector<const cypher::Expression*> reduce_exprs;
        reduce_exprs.reserve(items.size() + (ret.order_by ? ret.order_by->items.size() : 0));
        for (const auto& item : items)
            reduce_exprs.push_back(&item.expr);
        if (ret.order_by) {
            for (const auto& si : ret.order_by->items)
                reduce_exprs.push_back(&si.expr);
        }
        if (!lowerReducePatternComprehensions(child, reduce_exprs))
            return std::nullopt;
    }

    // ── Pattern comprehension hoisting ──
    // Stack one BoundPatternComprehensionApplyOp per PatternComprehension AST
    // node above `child` so each list result is precomputed as a column before
    // any projection / aggregate sees it. The patch_map lets later-bound
    // projection expressions rewrite their BoundPatternComprehension
    // placeholders into BoundColumnRef via extraction lowering.
    std::unordered_map<const cypher::PatternComprehension*, std::tuple<binder::SlotId, std::string, binder::BoundType>>
        pc_patch_map;
    {
        std::vector<const cypher::PatternComprehension*> pc_asts;
        for (const auto& item : items)
            collectPatternComprehensionsAST(item.expr, pc_asts);
    }
    if (!hoistPatternComprehensions(*this, child, items, ret.order_by ? &ret.order_by->items : nullptr, pc_patch_map)) {
        return std::nullopt;
    }

    if (has_aggregate) {
        // ── Aggregate + Project strategy ──
        // AggregateOp handles only simple aggregate functions, outputting them
        // as anonymous columns (__agg_0, __agg_1...). Complex expressions like
        // count(a)+3 are split: the aggregate goes to AggregateOp as an anonymous
        // column, and the scalar part (+3) is handled by a downstream ProjectOp.
        auto agg = std::make_unique<BoundAggregateOp>();

        // Items for the downstream ProjectOp — one per user-visible RETURN
        // item (group keys, simple aggregates, complex aggregate expressions).
        // A ProjectOp is ALWAYS built above the AggregateOp so that the
        // post-Aggregate ProjectionExtract's appended `__pe_*` columns (used to
        // construct graph-variable objects for whole-object demand) do not
        // leak into the user-visible output. The Project's items redirect
        // graph-variable refs to their `__pe_*` slots via the column-rewrite
        // pass.
        enum class ProjKind {
            GROUP,
            SIMPLE_AGG,
            COMPLEX_AGG
        };
        struct ProjItem {
            binder::BoundExpression expr;
            std::string alias;
            ProjKind kind;
            /// GROUP: ordinal among group keys. SIMPLE_AGG: ordinal among
            /// aggregates. Physical output positions are assigned once the
            /// complete item list is known, because AggregateOp always lays
            /// columns out as [group keys..., aggregates...].
            size_t ordinal = 0;
        };
        std::vector<ProjItem> proj_items;
        std::vector<std::string> group_key_aliases;
        /// Alias → SlotId chosen for group keys / simple aggregates. Shadowing
        /// a bound variable with a different runtime type must allocate a
        /// fresh slot; reusing the old graph slot would make the DPL passes
        /// treat the scalar projection as the graph variable.
        std::unordered_map<std::string, SlotId> projection_slots;

        // Column index tracker for anonymous aggregate columns.
        uint32_t anon_idx = 0;

        for (const auto& item : items) {
            std::string alias = projectionAliasOf(item);
            // "Simple" aggregate = the entire item is a single top-level aggregate call
            // (e.g. `count(*)`, `collect(x)`). Expressions like `size(collect(x))` are
            // NOT simple — size() is scalar, collect() is the inner aggregate, so they
            // must go through walkAndReplaceAggCalls to be split into an internal
            // aggregate column + a ProjectOp expression.
            bool is_simple_agg = false;
            if (auto* fc = std::get_if<std::unique_ptr<cypher::FunctionCall>>(&item.expr)) {
                if (fc && *fc && isAggregateFunctionName((*fc)->name))
                    is_simple_agg = true;
            }

            auto bound_expr = bindExpression(item.expr);
            if (!bound_expr)
                continue;
            patchPatternComprehensionPlaceholders(*bound_expr, pc_patch_map, *this);

            if (is_simple_agg) {
                // Top-level aggregate function: e.g., RETURN count(a).
                BoundAggregateOp::AggregateItem agg_item;
                agg_item.alias = alias;
                if (std::holds_alternative<std::unique_ptr<BoundFunctionCall>>(*bound_expr)) {
                    auto& bfc = std::get<std::unique_ptr<BoundFunctionCall>>(*bound_expr);
                    agg_item.func_def = bfc->func_def;
                    agg_item.function_name = bfc->func_def->name;
                    agg_item.distinct = bfc->distinct;
                    agg_item.result_type = bfc->return_type;
                    for (auto& arg : bfc->args)
                        agg_item.arguments.push_back(std::move(arg));
                }
                agg->aggregates.push_back(std::move(agg_item));
                size_t ordinal = agg->aggregates.size() - 1;

                auto existing = ctx_.symbols.find(alias);
                BoundType type = BoundType::clone(agg->aggregates.back().result_type);
                SlotId slot = existing != ctx_.symbols.end() && existing->second.slot_id != INVALID_SLOT_ID
                                  ? existing->second.slot_id
                                  : allocateNamedSlot(alias);
                projection_slots[alias] = slot;
                binder::BoundExpression passthrough = binder::BoundColumnRef{0, std::move(type), alias, slot};
                proj_items.push_back({std::move(passthrough), alias, ProjKind::SIMPLE_AGG, ordinal});
            } else if (hasAggregate(item.expr)) {
                // Complex expression containing aggregates: e.g., RETURN count(a) + 3.
                // Walk the bound expression, extract each aggregate call into
                // AggregateOp as an anonymous column, and replace the call in the
                // expression tree with a BoundColumnRef to that column. The final
                // physical index is retargeted below once all group keys are known.
                auto full_expr = std::move(*bound_expr);
                walkAndReplaceAggCalls(full_expr, agg->aggregates, anon_idx, agg->group_keys.size());
                proj_items.push_back({std::move(full_expr), alias, ProjKind::COMPLEX_AGG, 0});
            } else {
                // Group key: non-aggregate expression.
                agg->group_keys.push_back(std::move(*bound_expr));
                size_t ordinal = agg->group_keys.size() - 1;
                group_key_aliases.push_back(alias);

                auto existing = ctx_.symbols.find(alias);
                BoundType type = getBoundExprType(agg->group_keys.back());
                SlotId slot = existing != ctx_.symbols.end() && existing->second.slot_id != INVALID_SLOT_ID
                                  ? existing->second.slot_id
                                  : allocateNamedSlot(alias);
                projection_slots[alias] = slot;
                binder::BoundExpression passthrough = binder::BoundColumnRef{0, std::move(type), alias, slot};
                proj_items.push_back({std::move(passthrough), alias, ProjKind::GROUP, ordinal});
            }
        }

        // AggregateOp physical layout: every group key first, then every
        // aggregate column, regardless of the written item order.
        const size_t final_group_count = agg->group_keys.size();
        agg->output_names.clear();
        agg->output_names = group_key_aliases;
        std::unordered_map<std::string, size_t> internal_agg_ordinals;
        for (size_t i = 0; i < agg->aggregates.size(); ++i) {
            agg->output_names.push_back(agg->aggregates[i].alias);
            if (agg->aggregates[i].alias.starts_with("__agg_"))
                internal_agg_ordinals[agg->aggregates[i].alias] = i;
        }

        agg->child = std::move(child);

        // Register all AggregateOp columns (group keys first, then
        // aggregates) in the symbol table with their final physical indices.
        for (size_t i = 0; i < agg->output_names.size(); ++i) {
            const std::string& name = agg->output_names[i];
            BoundType type = i < agg->group_keys.size()
                                 ? getBoundExprType(agg->group_keys[i])
                                 : BoundType::clone(agg->aggregates[i - agg->group_keys.size()].result_type);
            auto existing = ctx_.symbols.find(name);
            if (existing != ctx_.symbols.end()) {
                existing->second.column_index = static_cast<uint32_t>(i);
                existing->second.type = std::move(type);
                auto slot_it = projection_slots.find(name);
                if (slot_it != projection_slots.end())
                    existing->second.slot_id = slot_it->second;
            } else {
                ColumnInfo info;
                info.name = name;
                info.type = std::move(type);
                info.column_index = static_cast<uint32_t>(i);
                auto slot_it = projection_slots.find(name);
                info.slot_id = slot_it != projection_slots.end() ? slot_it->second : allocateNamedSlot(name);
                ctx_.symbols[name] = std::move(info);
            }
        }

        std::unordered_map<std::string, SlotId> internal_slots;
        for (const auto& [name, ordinal] : internal_agg_ordinals) {
            (void)ordinal;
            auto it = ctx_.symbols.find(name);
            if (it != ctx_.symbols.end())
                internal_slots[name] = it->second.slot_id;
        }
        for (auto& pi : proj_items) {
            auto* ref = std::get_if<binder::BoundColumnRef>(&pi.expr);
            if (!ref) {
                if (pi.kind == ProjKind::COMPLEX_AGG)
                    retargetAggregateColumnRefs(pi.expr, internal_agg_ordinals, internal_slots, final_group_count);
                continue;
            }
            if (pi.kind == ProjKind::GROUP) {
                ref->column_index = static_cast<uint32_t>(pi.ordinal);
            } else if (pi.kind == ProjKind::SIMPLE_AGG) {
                ref->column_index = static_cast<uint32_t>(final_group_count + pi.ordinal);
            }
        }

        // Always build a ProjectOp above AggregateOp. The Project's items are
        // the user-visible RETURN items (group keys + simple aggregates +
        // complex aggregate expressions). Internal `__agg_*` columns and
        // post-Aggregate PE's `__pe_*` columns are filtered out by not being
        // referenced in any ProjectItem.
        BoundLogicalOperator current;
        auto proj = std::make_unique<BoundProjectOp>();
        for (auto& pi : proj_items) {
            BoundProjectOp::ProjectItem pi_item;
            pi_item.expr = std::move(pi.expr);
            pi_item.alias = std::move(pi.alias);
            pi_item.result_type = getBoundExprType(pi_item.expr);
            pi_item.slot = projectionSlotFor(pi_item.expr, pi_item.alias);
            proj->items.push_back(std::move(pi_item));

            const auto& pushed = proj->items.back();
            ColumnInfo out_info;
            out_info.name = pushed.alias;
            out_info.type = pushed.result_type;
            out_info.column_index = static_cast<uint32_t>(proj->items.size() - 1);
            ctx_.return_columns.push_back(out_info);

            // Register the alias in the binder symbol table pointing at the
            // ProjectOp's output column. Without this, downstream clauses
            // (Sort / Skip / Limit / DISTINCT) that reference the alias (e.g.,
            // `RETURN count(a)+1 AS x ORDER BY x`) cannot resolve it — the
            // complex-aggregate branch above only registers internal `__agg_*`
            // columns. For simple aggregates the entry already exists pointing
            // at the Aggregate column index, which equals the ProjectOp column
            // index (passthrough), so overwriting is a no-op there.
            auto existing = ctx_.symbols.find(pushed.alias);
            if (existing != ctx_.symbols.end()) {
                // RETURN is terminal: the projection must not rebind a name an
                // earlier clause (e.g. a correlation) still resolves by slot.
                existing->second.column_index = out_info.column_index;
                existing->second.type = BoundType::clone(out_info.type);
            } else {
                ColumnInfo sym_info;
                sym_info.name = pushed.alias;
                sym_info.type = BoundType::clone(out_info.type);
                sym_info.column_index = out_info.column_index;
                sym_info.slot_id = pushed.slot;
                ctx_.symbols[pushed.alias] = std::move(sym_info);
            }
        }
        proj->child = std::move(agg);
        current = std::move(proj);

        // ORDER BY, SKIP, LIMIT, DISTINCT

        if (ret.order_by) {
            // Validate ORDER BY for aggregating RETURN (same rules as bindWith).
            std::set<std::string> projection_aggs;
            std::set<std::string> grouping_key_exprs;
            std::set<std::string> projected_names;
            for (const auto& item : items) {
                std::string alias = projectionAliasOf(item);
                projected_names.insert(alias);
                if (hasAggregate(item.expr))
                    projection_aggs.insert(cypher::expressionToString(item.expr));
                else
                    grouping_key_exprs.insert(cypher::expressionToString(item.expr));
            }
            for (const auto& si : ret.order_by->items) {
                if (hasAggregate(si.expr) && isAmbiguousAggregationExpr(si.expr)) {
                    error("SyntaxError: AmbiguousAggregationExpression: ORDER BY expression mixes "
                          "aggregate and non-aggregate operations");
                    return std::nullopt;
                }
                std::string err_var;
                if (!validateAggOrderByExpr(si.expr, projection_aggs, grouping_key_exprs, projected_names, err_var)) {
                    error("SyntaxError: UndefinedVariable: Variable '" + err_var +
                          "' not defined in aggregating RETURN scope");
                    return std::nullopt;
                }
            }

            auto sort = std::make_unique<BoundSortOp>();
            for (const auto& si : ret.order_by->items) {
                // Sort sits above the top-level Project, so its input is the
                // Project's output (group keys + aggregates). Re-binding the
                // raw AST expression (e.g. `max(n.age)`) would create a fresh
                // aggregate that the runtime evaluator cannot compute on
                // post-aggregate rows. Resolve ORDER BY against the Project's
                // output columns instead: if the expression matches a RETURN
                // item (by AST string), emit a BoundColumnRef to that column.
                std::string ob_key_str = cypher::expressionToString(si.expr);
                std::optional<BoundExpression> resolved;
                for (size_t i = 0; i < items.size(); ++i) {
                    std::string item_str = cypher::expressionToString(items[i].expr);
                    bool match = (item_str == ob_key_str);
                    if (!match && items[i].alias && *items[i].alias == ob_key_str)
                        match = true;
                    if (!match)
                        continue;
                    std::string alias = items[i].alias ? *items[i].alias : item_str;
                    auto sym_it = ctx_.symbols.find(alias);
                    if (sym_it != ctx_.symbols.end()) {
                        const auto& info = sym_it->second;
                        resolved = BoundColumnRef{info.column_index, BoundType::clone(info.type), alias, info.slot_id};
                    }
                    break;
                }
                if (resolved) {
                    BoundSortOp::SortItem sort_item;
                    sort_item.expr = std::move(*resolved);
                    sort_item.direction = si.direction;
                    sort->items.push_back(std::move(sort_item));
                } else {
                    auto bound_key = bindExpression(si.expr);
                    if (!bound_key)
                        continue;
                    BoundSortOp::SortItem sort_item;
                    sort_item.expr = std::move(*bound_key);
                    sort_item.direction = si.direction;
                    sort->items.push_back(std::move(sort_item));
                }
            }
            sort->child = std::move(current);
            current = std::move(sort);
        }
        // DISTINCT removes duplicates *before* SKIP/LIMIT: `RETURN DISTINCT x
        // LIMIT 3` must yield up to three distinct values, not three rows that
        // are then deduplicated (openCypher/neo4j semantics).
        if (ret.distinct) {
            auto distinct = std::make_unique<BoundDistinctOp>();
            distinct->child = std::move(current);
            current = std::move(distinct);
        }
        if (ret.skip) {
            auto skip_spec = bindSkipLimit(*ret.skip, "SKIP");
            if (!skip_spec)
                return std::nullopt;
            auto skip = makeBoundSkipOp(std::move(*skip_spec));
            skip->child = std::move(current);
            current = std::move(skip);
        }
        if (ret.limit) {
            auto limit_spec = bindSkipLimit(*ret.limit, "LIMIT");
            if (!limit_spec)
                return std::nullopt;
            auto limit = makeBoundLimitOp(std::move(*limit_spec));
            limit->child = std::move(current);
            current = std::move(limit);
        }
        return current;
    }

    // Non-aggregate: simple projection
    auto proj = std::make_unique<BoundProjectOp>();
    for (const auto& item : items) {
        auto bound_expr = bindExpression(item.expr);
        if (!bound_expr)
            continue;
        patchPatternComprehensionPlaceholders(*bound_expr, pc_patch_map, *this);

        std::string alias = projectionAliasOf(item);
        BoundProjectOp::ProjectItem proj_item;
        proj_item.expr = std::move(*bound_expr);
        proj_item.alias = std::move(alias);
        proj_item.result_type = getBoundExprType(proj_item.expr);
        proj_item.slot = projectionSlotFor(proj_item.expr, proj_item.alias);
        proj->items.push_back(std::move(proj_item));
    }
    proj->child = std::move(child);

    // Register RETURN aliases so the output schema exposes the projected
    // names. ORDER BY itself is handled below via alias substitution against
    // the input scope (Sort is placed before Project).
    for (size_t i = 0; i < proj->items.size(); ++i) {
        const auto& proj_item = proj->items[i];
        auto sym_it = ctx_.symbols.find(proj_item.alias);
        if (sym_it == ctx_.symbols.end()) {
            ColumnInfo info;
            info.name = proj_item.alias;
            info.type = proj_item.result_type;
            info.column_index = static_cast<uint32_t>(i);
            info.slot_id = proj_item.slot;
            ctx_.symbols[proj_item.alias] = std::move(info);
        } else {
            // RETURN is terminal: keep the existing binding's slot so earlier
            // clauses (correlations, ORDER BY) keep resolving their own name.
            sym_it->second.column_index = static_cast<uint32_t>(i);
        }
        // Populate return_columns for output_schema
        ColumnInfo out_info;
        out_info.name = proj_item.alias;
        out_info.type = proj_item.result_type;
        out_info.column_index = static_cast<uint32_t>(i);
        ctx_.return_columns.push_back(std::move(out_info));
    }

    // Build child pipeline: sort before projection so ORDER BY can reference
    // original columns (e.g., r.id where r is an EdgeValue from MATCH).
    BoundLogicalOperator child_op = std::move(proj->child);

    // ORDER BY
    if (ret.order_by) {
        // Same validation rules as WITH ORDER BY. DISTINCT removes all but
        // the projected expressions, so every sort key must be (or match) a
        // projection item. Aggregates are not allowed next to a non-
        // aggregating RETURN.
        for (const auto& si : ret.order_by->items) {
            if (hasAggregate(si.expr)) {
                error("SyntaxError: InvalidAggregation: Cannot use aggregate functions in "
                      "ORDER BY of a non-aggregating RETURN clause");
                return std::nullopt;
            }
        }
        if (ret.distinct) {
            std::set<std::string> projected_exprs;
            std::set<std::string> projected_names;
            std::set<std::string> projected_bare_vars;
            for (const auto& item : items) {
                projected_exprs.insert(cypher::expressionToString(item.expr));
                projected_names.insert(projectionAliasOf(item));
                if (std::holds_alternative<std::unique_ptr<cypher::Variable>>(item.expr))
                    projected_bare_vars.insert(cypher::expressionToString(item.expr));
            }
            for (const auto& si : ret.order_by->items) {
                bool ok = projected_exprs.count(cypher::expressionToString(si.expr)) > 0;
                if (!ok) {
                    if (auto* var = std::get_if<std::unique_ptr<cypher::Variable>>(&si.expr)) {
                        if (var && *var && projected_names.count((*var)->name) > 0)
                            ok = true;
                    }
                }
                // `RETURN DISTINCT n ORDER BY n.name` is valid: the sort key
                // is derived from a projected bare variable.
                if (!ok) {
                    std::set<std::string> sort_vars;
                    collectAllVariables(si.expr, sort_vars);
                    bool all_bare = !sort_vars.empty();
                    for (const auto& var : sort_vars) {
                        if (!projected_bare_vars.count(var)) {
                            all_bare = false;
                            break;
                        }
                    }
                    ok = all_bare;
                }
                if (!ok) {
                    error("SyntaxError: UndefinedVariable: ORDER BY expression is not part of the "
                          "DISTINCT projection");
                    return std::nullopt;
                }
            }
        }

        // Sort runs before Project, so references to RETURN aliases are
        // substituted with their original expressions (the same mechanism
        // non-aggregating WITH uses). This also handles aliases nested in
        // larger expressions, e.g. `RETURN n.num AS n ORDER BY n + 2`.
        order_by_alias_subs_.clear();
        for (const auto& item : items)
            order_by_alias_subs_[projectionAliasOf(item)] = &item.expr;

        auto sort = std::make_unique<BoundSortOp>();
        for (const auto& si : ret.order_by->items) {
            auto bound_key = bindExpression(si.expr);
            if (!bound_key)
                continue;
            BoundSortOp::SortItem sort_item;
            sort_item.expr = std::move(*bound_key);
            sort_item.direction = si.direction;
            sort->items.push_back(std::move(sort_item));
        }
        order_by_alias_subs_.clear();
        sort->child = std::move(child_op);
        child_op = std::move(sort);
    }

    // Projection after sort
    proj->child = std::move(child_op);
    BoundLogicalOperator current = std::move(proj);

    // DISTINCT, SKIP, LIMIT: duplicates are removed before the row window
    // (openCypher semantics).
    if (ret.distinct) {
        auto distinct = std::make_unique<BoundDistinctOp>();
        distinct->child = std::move(current);
        current = std::move(distinct);
    }
    if (ret.skip) {
        auto skip_spec = bindSkipLimit(*ret.skip, "SKIP");
        if (!skip_spec)
            return std::nullopt;
        auto skip = makeBoundSkipOp(std::move(*skip_spec));
        skip->child = std::move(current);
        current = std::move(skip);
    }
    if (ret.limit) {
        auto limit_spec = bindSkipLimit(*ret.limit, "LIMIT");
        if (!limit_spec)
            return std::nullopt;
        auto limit = makeBoundLimitOp(std::move(*limit_spec));
        limit->child = std::move(current);
        current = std::move(limit);
    }

    return current;
}

// ==================== WITH Binding ====================

std::optional<BoundLogicalOperator> Binder::bindWith(const cypher::WithClause& wc, BoundLogicalOperator child) {
    // Same top-level list-comprehension lowering as RETURN.
    struct ReturnItemView {
        const cypher::Expression& expr;
        const std::optional<std::string>& alias;
        std::string source_text;
    };
    std::vector<cypher::Expression> lowered_exprs;
    lowered_exprs.reserve(wc.items.size());
    std::vector<ReturnItemView> items;
    items.reserve(wc.items.size());
    // Loop variables registered while lowering a comprehension. The lowering
    // restores its saved context before returning, so these bindings are gone by
    // the time the hoisting pass below binds a pattern comprehension that lives
    // inside the same item -- which leaves the comprehension's free variable
    // unresolved and the planner falls back to a full scan joined with the
    // correlated source. Re-register them around the hoisting pass so the inner
    // pattern correlates to the element column instead.
    std::vector<std::pair<std::string, ColumnInfo>> lowered_loop_bindings;
    for (const auto& item : wc.items) {
        bool lc_only_sized = false;
        const auto* lc = findListComprehensionWithSizeContext(item.expr, lc_only_sized);
        std::vector<const cypher::PatternComprehension*> pc_asts;
        if (lc) {
            if (lc->where_pred)
                collectPatternComprehensionsAST(*lc->where_pred, pc_asts, this);
            if (lc->projection)
                collectPatternComprehensionsAST(*lc->projection, pc_asts, this);
        }
        bool body_uses_loop_var = false;
        if (lc && !lc->variable.empty()) {
            auto part_uses = [&](const cypher::Expression& e) {
                return expressionReferencesVariable(e, lc->variable) || patternPredicatesVariable(e, lc->variable);
            };
            if ((lc->where_pred && part_uses(*lc->where_pred)) || (lc->projection && part_uses(*lc->projection)))
                body_uses_loop_var = true;
            if (!lc->where_pred && !lc->projection)
                body_uses_loop_var = true;
        }
        if (!pc_asts.empty() && body_uses_loop_var) {
            SlotId out_slot = INVALID_SLOT_ID;
            std::string out_name;
            BoundType out_elem_type;
            if (!lowerListComprehensionWithPatternComprehension(*lc, child, out_slot, out_name, out_elem_type,
                                                                lc_only_sized))
                return std::nullopt;
            // The lowering removed the loop variable from the context; capture it
            // so the hoisting pass can see it again.
            auto bound_type = lc->variable.empty() ? BoundType::Any() : BoundType::Any();
            ColumnInfo loop_info = makeColumnInfo(lc->variable, std::move(bound_type));
            lowered_loop_bindings.emplace_back(lc->variable, std::move(loop_info));
            cypher::Expression rewritten = cloneAstExpression(item.expr);
            if (!substituteListComprehensionUnderCalls(rewritten, out_name))
                return std::nullopt;
            lowered_exprs.push_back(std::move(rewritten));
            items.push_back({lowered_exprs.back(), item.alias, item.source_text});
        } else {
            items.push_back({item.expr, item.alias, item.source_text});
        }
    }

    // Check for aggregate functions in WITH items (recursively)
    bool has_aggregate = false;
    for (const auto& item : items) {
        if (hasAggregate(item.expr)) {
            has_aggregate = true;
            break;
        }
    }

    // See bindReturn: PCs in reduce bodies are lowered per element before
    // clause-level PC hoisting.
    {
        std::vector<const cypher::Expression*> reduce_exprs;
        reduce_exprs.reserve(items.size() + (wc.order_by ? wc.order_by->items.size() : 0));
        for (const auto& item : items)
            reduce_exprs.push_back(&item.expr);
        if (wc.order_by) {
            for (const auto& si : wc.order_by->items)
                reduce_exprs.push_back(&si.expr);
        }
        if (!lowerReducePatternComprehensions(child, reduce_exprs))
            return std::nullopt;
    }

    // ── Pattern comprehension hoisting ── (see bindReturn for rationale)
    std::unordered_map<const cypher::PatternComprehension*, std::tuple<binder::SlotId, std::string, binder::BoundType>>
        wc_pc_patch_map;
    // Make the lowered comprehensions' loop variables visible again while their
    // bodies are hoisted, then remove them: they are not visible after the WITH.
    for (const auto& [name, info] : lowered_loop_bindings)
        ctx_.symbols[name] = info;
    auto hoist_ok =
        hoistPatternComprehensions(*this, child, items, wc.order_by ? &wc.order_by->items : nullptr, wc_pc_patch_map);
    for (const auto& [name, info] : lowered_loop_bindings)
        ctx_.symbols.erase(name);
    if (!hoist_ok) {
        return std::nullopt;
    }

    // Tracks whether WHERE references a projected variable; used to decide
    // filter placement (before vs after projection).
    bool where_has_projected_ref = false;

    // WHERE syntactically follows SKIP/LIMIT in a WITH clause. When either is
    // present, deferring WHERE until after Limit/Skip/Distinct is required for
    // correct semantics: filtering before LIMIT/SKIP changes which rows are
    // truncated or skipped.
    bool defer_where_until_after_row_limit = wc.skip.has_value() || wc.limit.has_value();

    // Collect output names and types for scope reset
    std::vector<std::pair<std::string, BoundType>> with_outputs;
    // Parallel to with_outputs for the non-aggregating projection: the
    // semantic slot each alias must carry after WITH. A direct variable alias
    // keeps the source slot; a computed expression gets a fresh slot. Reusing
    // the old symbol by alias name turns `WITH a AS b` into the old `b` slot.
    std::vector<SlotId> with_output_slots;

    // ── Semantic checks ──

    // Check for duplicate aliases (applies to both aggregating and non-aggregating WITH).
    {
        std::set<std::string> seen;
        for (const auto& item : items) {
            std::string alias = projectionAliasOf(item);
            if (!seen.insert(alias).second) {
                error("SyntaxError: ColumnNameConflict: duplicate column alias '" + alias + "' in WITH");
                return std::nullopt;
            }
        }
    }

    // WITH requires an explicit alias for every non-variable expression.
    // The non-aggregating branch checks this before binding; aggregating WITH
    // checks after aggregate/ORDER BY validation so ambiguity errors take
    // precedence (`WITH a, count(*)` → NoExpressionAlias; `WITH me.age +
    // you.age, count(*) ORDER BY me.age + you.age + count(*)` →
    // AmbiguousAggregationExpression).
    BoundLogicalOperator current;

    if (has_aggregate) {
        // Check for AmbiguousAggregationExpression (With6 [8][9]):
        // expressions that mix aggregate with non-aggregate operands
        // that are NOT already established as grouping keys.
        std::set<std::string> grouping_vars;
        for (const auto& item : items) {
            if (!hasAggregate(item.expr))
                collectAllVariables(item.expr, grouping_vars);
        }
        for (const auto& item : items) {
            if (auto* fc = std::get_if<std::unique_ptr<cypher::FunctionCall>>(&item.expr)) {
                if (fc && *fc && isAggregateFunctionName((*fc)->name))
                    continue; // simple aggregate — ok
            }
            // List comprehension wraps its internal aggregate — valid.
            if (containsListComprehension(item.expr))
                continue;
            if (hasAggregate(item.expr)) {
                if (isAmbiguousAggregationExpr(item.expr)) {
                    error("SyntaxError: AmbiguousAggregationExpression: expression mixes "
                          "aggregate and non-aggregate operations");
                    return std::nullopt;
                }
                // Gather all variables outside aggregate calls and check they
                // are covered by grouping-key variables. A grouping key is a
                // property expression (`me.age`), so compare variable sets
                // rather than exact expression strings.
                std::set<std::string> non_agg_vars;
                collectNonAggregateVariables(item.expr, non_agg_vars, {});
                for (const auto& v : non_agg_vars) {
                    if (!grouping_vars.count(v)) {
                        error("SyntaxError: AmbiguousAggregationExpression: expression mixes "
                              "aggregate and non-aggregate operations");
                        return std::nullopt;
                    }
                }
            }
        }

        auto agg = std::make_unique<BoundAggregateOp>();

        enum class ProjKind {
            GROUP,
            SIMPLE_AGG,
            COMPLEX_AGG
        };
        struct ProjItem {
            binder::BoundExpression expr;
            std::string alias;
            ProjKind kind;
            size_t ordinal = 0;
        };
        std::vector<ProjItem> proj_items;
        std::vector<std::string> group_key_aliases;
        std::unordered_map<std::string, SlotId> projection_slots;
        uint32_t anon_idx = 0;

        // First pass: detect whether any item is a *complex* aggregate so we
        // know whether to build a ProjectOp above the AggregateOp. See
        // bindReturn for the rationale.
        bool has_complex_agg = false;
        for (const auto& item : items) {
            if (auto* fc = std::get_if<std::unique_ptr<cypher::FunctionCall>>(&item.expr)) {
                if (fc && *fc && isAggregateFunctionName((*fc)->name))
                    continue;
            }
            if (hasAggregate(item.expr)) {
                has_complex_agg = true;
                break;
            }
        }

        for (const auto& item : items) {
            std::string alias = projectionAliasOf(item);
            // "Simple" aggregate = the entire item is a single top-level aggregate call.
            // See bindReturn for the rationale.
            bool is_simple_agg = false;
            if (auto* fc = std::get_if<std::unique_ptr<cypher::FunctionCall>>(&item.expr)) {
                if (fc && *fc && isAggregateFunctionName((*fc)->name))
                    is_simple_agg = true;
            }

            auto bound_expr = bindExpression(item.expr);
            if (!bound_expr)
                continue;
            patchPatternComprehensionPlaceholders(*bound_expr, wc_pc_patch_map, *this);

            if (is_simple_agg) {
                BoundAggregateOp::AggregateItem agg_item;
                agg_item.alias = alias;
                if (std::holds_alternative<std::unique_ptr<BoundFunctionCall>>(*bound_expr)) {
                    auto& fc = std::get<std::unique_ptr<BoundFunctionCall>>(*bound_expr);
                    agg_item.func_def = fc->func_def;
                    agg_item.function_name = fc->func_def->name;
                    agg_item.distinct = fc->distinct;
                    agg_item.result_type = fc->return_type;
                    for (auto& arg : fc->args)
                        agg_item.arguments.push_back(std::move(arg));
                }
                agg->aggregates.push_back(std::move(agg_item));
                size_t ordinal = agg->aggregates.size() - 1;
                if (has_complex_agg) {
                    auto existing = ctx_.symbols.find(alias);
                    BoundType type = BoundType::clone(agg->aggregates.back().result_type);
                    SlotId slot = existing != ctx_.symbols.end() && existing->second.slot_id != INVALID_SLOT_ID
                                      ? existing->second.slot_id
                                      : allocateNamedSlot(alias);
                    projection_slots[alias] = slot;
                    binder::BoundExpression passthrough = binder::BoundColumnRef{0, std::move(type), alias, slot};
                    proj_items.push_back({std::move(passthrough), alias, ProjKind::SIMPLE_AGG, ordinal});
                }
            } else if (hasAggregate(item.expr)) {
                auto full_expr = std::move(*bound_expr);
                walkAndReplaceAggCalls(full_expr, agg->aggregates, anon_idx, agg->group_keys.size());
                proj_items.push_back({std::move(full_expr), alias, ProjKind::COMPLEX_AGG, 0});
            } else {
                agg->group_keys.push_back(std::move(*bound_expr));
                size_t ordinal = agg->group_keys.size() - 1;
                group_key_aliases.push_back(alias);
                if (has_complex_agg) {
                    auto existing = ctx_.symbols.find(alias);
                    BoundType type = getBoundExprType(agg->group_keys.back());
                    SlotId slot = existing != ctx_.symbols.end() && existing->second.slot_id != INVALID_SLOT_ID
                                      ? existing->second.slot_id
                                      : allocateNamedSlot(alias);
                    projection_slots[alias] = slot;
                    binder::BoundExpression passthrough = binder::BoundColumnRef{0, std::move(type), alias, slot};
                    proj_items.push_back({std::move(passthrough), alias, ProjKind::GROUP, ordinal});
                }
            }
        }

        // AggregateOp physical layout: all group keys first, then all
        // aggregate columns, regardless of the written item order.
        const size_t final_group_count = agg->group_keys.size();
        agg->output_names.clear();
        agg->output_names = group_key_aliases;
        std::unordered_map<std::string, size_t> internal_agg_ordinals;
        for (size_t i = 0; i < agg->aggregates.size(); ++i) {
            agg->output_names.push_back(agg->aggregates[i].alias);
            if (agg->aggregates[i].alias.starts_with("__agg_"))
                internal_agg_ordinals[agg->aggregates[i].alias] = i;
        }

        // Register AggregateOp columns with their final physical indices.
        for (size_t i = 0; i < agg->output_names.size(); ++i) {
            const std::string& name = agg->output_names[i];
            BoundType type = i < agg->group_keys.size()
                                 ? getBoundExprType(agg->group_keys[i])
                                 : BoundType::clone(agg->aggregates[i - agg->group_keys.size()].result_type);
            auto existing = ctx_.symbols.find(name);
            if (existing != ctx_.symbols.end()) {
                existing->second.column_index = static_cast<uint32_t>(i);
                existing->second.type = std::move(type);
                auto slot_it = projection_slots.find(name);
                if (slot_it != projection_slots.end())
                    existing->second.slot_id = slot_it->second;
            } else {
                ColumnInfo info;
                info.name = name;
                info.type = std::move(type);
                info.column_index = static_cast<uint32_t>(i);
                auto slot_it = projection_slots.find(name);
                info.slot_id = slot_it != projection_slots.end() ? slot_it->second : allocateNamedSlot(name);
                ctx_.symbols[name] = std::move(info);
            }
        }

        std::unordered_map<std::string, SlotId> internal_slots;
        for (const auto& [name, ordinal] : internal_agg_ordinals) {
            (void)ordinal;
            auto it = ctx_.symbols.find(name);
            if (it != ctx_.symbols.end())
                internal_slots[name] = it->second.slot_id;
        }
        for (auto& pi : proj_items) {
            auto* ref = std::get_if<binder::BoundColumnRef>(&pi.expr);
            if (!ref) {
                if (pi.kind == ProjKind::COMPLEX_AGG)
                    retargetAggregateColumnRefs(pi.expr, internal_agg_ordinals, internal_slots, final_group_count);
                continue;
            }
            if (pi.kind == ProjKind::GROUP) {
                ref->column_index = static_cast<uint32_t>(pi.ordinal);
            } else if (pi.kind == ProjKind::SIMPLE_AGG) {
                ref->column_index = static_cast<uint32_t>(final_group_count + pi.ordinal);
            }
        }

        if (has_complex_agg) {
            with_outputs.clear();
            with_output_slots.clear();
            for (const auto& pi : proj_items)
                with_outputs.emplace_back(pi.alias, getBoundExprType(pi.expr));
        } else {
            with_outputs.clear();
            with_output_slots.clear();
            for (size_t i = 0; i < agg->output_names.size(); ++i) {
                BoundType type = i < agg->group_keys.size()
                                     ? getBoundExprType(agg->group_keys[i])
                                     : BoundType::clone(agg->aggregates[i - agg->group_keys.size()].result_type);
                with_outputs.emplace_back(agg->output_names[i], std::move(type));
            }
        }

        // WHERE on WITH: if it references projected (aggregate-output) variables,
        // it must be placed AFTER the aggregation. Otherwise (pure old-scope refs),
        // bind and insert it BEFORE the aggregation for efficiency.
        where_has_projected_ref = false;
        if (wc.where_pred) {
            for (const auto& item : items) {
                std::string alias = projectionAliasOf(item);
                if (expressionReferencesVariable(*wc.where_pred, alias)) {
                    where_has_projected_ref = true;
                    break;
                }
            }
        }
        if (wc.where_pred && !where_has_projected_ref && !defer_where_until_after_row_limit) {
            auto where_op = bindWhere(*wc.where_pred, std::move(child));
            if (!where_op)
                return std::nullopt;
            child = std::move(*where_op);
        }

        agg->child = std::move(child);

        if (!proj_items.empty()) {
            // ProjectOp output names are the proj_item aliases — the user-facing
            // names (e.g. `p` for `WITH [x IN collect(p) | ...] AS p`).
            // The internal __agg_* names belong to the AggregateOp below; downstream
            // clauses must NOT see them. Rebuild with_outputs to mirror ProjectOp.
            with_outputs.clear();
            with_output_slots.clear();
            auto proj = std::make_unique<BoundProjectOp>();
            for (auto& pi : proj_items) {
                BoundProjectOp::ProjectItem proj_item;
                proj_item.expr = std::move(pi.expr);
                proj_item.alias = std::move(pi.alias);
                proj_item.result_type = getBoundExprType(proj_item.expr);
                proj_item.slot = projectionSlotFor(proj_item.expr, proj_item.alias);
                with_outputs.emplace_back(proj_item.alias, proj_item.result_type);
                with_output_slots.push_back(proj_item.slot);
                proj->items.push_back(std::move(proj_item));
            }
            proj->child = std::move(agg);
            current = std::move(proj);
        } else {
            current = std::move(agg);
        }
    } else {
        // Check that expressions need explicit aliases (With4 [5]).
        for (const auto& item : items) {
            if (item.alias)
                continue;
            if (std::holds_alternative<std::unique_ptr<cypher::Variable>>(item.expr))
                continue;
            error("SyntaxError: NoExpressionAlias: expression in WITH must be aliased "
                  "(use AS <name>)");
            return std::nullopt;
        }

        // Compute projected aliases upfront (without binding expressions,
        // just extracting alias names from the AST) so we can check whether
        // WHERE references them.
        where_has_projected_ref = false;
        if (wc.where_pred) {
            for (const auto& item : items) {
                std::string alias = projectionAliasOf(item);
                if (expressionReferencesVariable(*wc.where_pred, alias)) {
                    where_has_projected_ref = true;
                    break;
                }
            }
        }

        // If WHERE only uses old-scope variables, bind and insert it BEFORE
        // the projection (e.g. WITH types[i] AS x WHERE i <> j).
        if (wc.where_pred && !where_has_projected_ref && !defer_where_until_after_row_limit) {
            auto where_op = bindWhere(*wc.where_pred, std::move(child));
            if (!where_op)
                return std::nullopt;
            child = std::move(*where_op);
        }

        // Simple projection
        auto proj = std::make_unique<BoundProjectOp>();
        if (wc.return_all && wc.items.empty()) {
            // WITH *: pass through all variables from current scope, ordered
            // lexicographically like RETURN *. Anonymous variables are kept:
            // they are not user-visible but still carry rows for downstream
            // clauses (e.g. MATCH () CREATE () WITH * CREATE ()).
            std::vector<const ColumnInfo*> sorted_symbols;
            for (const auto& [name, col_info] : ctx_.symbols) {
                if (name.starts_with("__anon_edge_"))
                    continue;
                sorted_symbols.push_back(&col_info);
            }
            std::sort(sorted_symbols.begin(), sorted_symbols.end(),
                      [](const ColumnInfo* a, const ColumnInfo* b) { return a->name < b->name; });
            for (const auto* col_info : sorted_symbols) {
                auto bound_expr = BoundColumnRef(col_info->column_index, col_info->type, col_info->name,
                                                 col_info->slot_id, col_info->scope_id);
                BoundProjectOp::ProjectItem proj_item;
                proj_item.expr = std::move(bound_expr);
                proj_item.alias = col_info->name;
                proj_item.result_type = getBoundExprType(proj_item.expr);
                proj_item.slot = col_info->slot_id;
                proj->items.push_back(std::move(proj_item));
                with_outputs.emplace_back(col_info->name, proj_item.result_type);
                with_output_slots.push_back(col_info->slot_id);
            }
        } else
            for (const auto& item : items) {
                auto bound_expr = bindExpression(item.expr);
                if (!bound_expr)
                    continue;
                patchPatternComprehensionPlaceholders(*bound_expr, wc_pc_patch_map, *this);

                std::string alias = projectionAliasOf(item);
                BoundProjectOp::ProjectItem proj_item;
                proj_item.expr = std::move(*bound_expr);
                proj_item.alias = alias;
                proj_item.result_type = getBoundExprType(proj_item.expr);
                proj_item.slot = projectionSlotFor(proj_item.expr, proj_item.alias);
                proj->items.push_back(std::move(proj_item));
                const SlotId out_slot = proj->items.back().slot;
                with_outputs.emplace_back(alias, proj_item.result_type);
                with_output_slots.push_back(out_slot);
            }

        // ORDER BY for non-aggregating WITH: bind Sort expressions against
        // the input scope (ctx_.symbols still holds the previous scope here)
        // and place Sort BEFORE Project so ORDER BY can reference variables
        // not included in the projection.
        // Projected-alias references are transparently substituted by
        // populating order_by_alias_subs_ (see bind_expression.cpp).
        if (wc.order_by) {
            // Reject aggregate functions in ORDER BY of non-aggregating WITH.
            for (const auto& si : wc.order_by->items) {
                if (hasAggregate(si.expr)) {
                    error("SyntaxError: InvalidAggregation: Cannot use aggregate functions in "
                          "ORDER BY of a non-aggregating WITH clause");
                    return std::nullopt;
                }
            }
            // Populate alias substitutions so bindExpression re-binds projected
            // aliases to their original expressions (resolving against input scope).
            order_by_alias_subs_.clear();
            if (!wc.return_all) {
                for (const auto& item : items) {
                    std::string alias = projectionAliasOf(item);
                    order_by_alias_subs_[alias] = &item.expr;
                }
            }
            auto sort = std::make_unique<BoundSortOp>();
            for (const auto& si : wc.order_by->items) {
                auto bound_key = bindExpression(si.expr);
                if (!bound_key)
                    continue;
                BoundSortOp::SortItem sort_item;
                sort_item.expr = std::move(*bound_key);
                sort_item.direction = si.direction;
                sort->items.push_back(std::move(sort_item));
            }
            order_by_alias_subs_.clear();
            sort->child = std::move(child);
            proj->child = std::move(sort);
        } else {
            proj->child = std::move(child);
        }
        current = std::move(proj);
    }

    // Register WITH aliases temporarily so ORDER BY / SKIP / LIMIT can resolve them
    // AND so that post-projection WHERE can reference projected variables.
    // Preserve metadata (source_label, etc.) from any prior registration so that
    // downstream SET/REMOVE can resolve property IDs.
    for (size_t i = 0; i < with_outputs.size(); ++i) {
        ColumnInfo info;
        info.name = with_outputs[i].first;
        info.type = BoundType::clone(with_outputs[i].second);
        info.column_index = static_cast<uint32_t>(i);
        // Allocate (or reuse) a slot_id so downstream BoundColumnRef.slot_id
        // resolves against the physical TupleSlotLayout. Without this, the
        // slot defaults to INVALID_SLOT_ID and ExpressionCompiler cannot map
        // it to a column index — the binder's stale column_index then points
        // at the wrong column.
        auto existing = ctx_.symbols.find(with_outputs[i].first);
        if (i < with_output_slots.size() && with_output_slots[i] != INVALID_SLOT_ID) {
            info.slot_id = with_output_slots[i];
        } else if (existing != ctx_.symbols.end()) {
            info.source_labels = existing->second.source_labels;
            info.source_prop_id = existing->second.source_prop_id;
            info.strong_typed = existing->second.strong_typed;
            if (existing->second.slot_id != INVALID_SLOT_ID)
                info.slot_id = existing->second.slot_id;
            else
                info.slot_id = allocateNamedSlot(with_outputs[i].first);
        } else {
            info.slot_id = allocateNamedSlot(with_outputs[i].first);
        }
        ctx_.symbols[with_outputs[i].first] = std::move(info);
    }

    // ORDER BY for aggregating WITH.  (Non-aggregating WITH handles ORDER BY
    // inside the projection branch above, placing Sort before Project so that
    // input-scope variables remain visible.)
    if (wc.order_by && has_aggregate) {
        // Build validation sets from the projection.
        std::set<std::string> projection_aggs;
        std::set<std::string> grouping_key_exprs;
        std::set<std::string> projected_names;
        for (const auto& item : items) {
            std::string alias = projectionAliasOf(item);
            projected_names.insert(alias);
            if (hasAggregate(item.expr)) {
                projection_aggs.insert(cypher::expressionToString(item.expr));
            } else {
                grouping_key_exprs.insert(cypher::expressionToString(item.expr));
            }
        }

        for (const auto& si : wc.order_by->items) {
            // [20] AmbiguousAggregationExpression
            if (hasAggregate(si.expr) && isAmbiguousAggregationExpr(si.expr)) {
                error("SyntaxError: AmbiguousAggregationExpression: ORDER BY expression mixes "
                      "aggregate and non-aggregate operations");
                return std::nullopt;
            }
            // [13][14][19] UndefinedVariable
            std::string err_var;
            if (!validateAggOrderByExpr(si.expr, projection_aggs, grouping_key_exprs, projected_names, err_var)) {
                error("SyntaxError: UndefinedVariable: Variable '" + err_var +
                      "' not defined in "
                      "aggregating WITH scope");
                return std::nullopt;
            }
        }

        auto sort = std::make_unique<BoundSortOp>();
        for (const auto& si : wc.order_by->items) {
            auto bound_key = bindExpression(si.expr);
            if (!bound_key)
                continue;
            BoundSortOp::SortItem sort_item;
            sort_item.expr = std::move(*bound_key);
            sort_item.direction = si.direction;
            sort->items.push_back(std::move(sort_item));
        }
        sort->child = std::move(current);
        current = std::move(sort);
    }

    // Aggregating WITH also requires explicit aliases for non-variable
    // expressions. Run after aggregate/ORDER BY validation so the more
    // specific aggregation errors take precedence.
    if (has_aggregate) {
        for (const auto& item : items) {
            if (item.alias)
                continue;
            if (std::holds_alternative<std::unique_ptr<cypher::Variable>>(item.expr))
                continue;
            error("SyntaxError: NoExpressionAlias: expression in WITH must be aliased "
                  "(use AS <name>)");
            return std::nullopt;
        }
    }

    // DISTINCT removes duplicates *before* SKIP/LIMIT (openCypher semantics).
    if (wc.distinct) {
        auto distinct = std::make_unique<BoundDistinctOp>();
        distinct->child = std::move(current);
        current = std::move(distinct);
    }

    // SKIP
    if (wc.skip) {
        auto skip_spec = bindSkipLimit(*wc.skip, "SKIP");
        if (!skip_spec)
            return std::nullopt;
        auto skip = makeBoundSkipOp(std::move(*skip_spec));
        skip->child = std::move(current);
        current = std::move(skip);
    }

    // LIMIT
    if (wc.limit) {
        auto limit_spec = bindSkipLimit(*wc.limit, "LIMIT");
        if (!limit_spec)
            return std::nullopt;
        auto limit = makeBoundLimitOp(std::move(*limit_spec));
        limit->child = std::move(current);
        current = std::move(limit);
    }

    // WHERE that references projected variables, or any WHERE when SKIP/LIMIT
    // is present, must be placed after Project/OrderBy/Skip/Limit/Distinct.
    // Both the old scope (not yet reset below) and temporary projected aliases
    // are visible here.
    if (wc.where_pred && (where_has_projected_ref || defer_where_until_after_row_limit)) {
        auto where_op = bindWhere(*wc.where_pred, std::move(current));
        if (!where_op)
            return std::nullopt;
        current = std::move(*where_op);
    }

    // WHERE: must be bound against the union of old-scope and projected
    // variables. WITH types[i] AS lhs WHERE i <> j references old vars;
    // WITH x+1 AS y WHERE y > 0 references projected vars.
    // WHERE was already bound and inserted before the projection.
    // The code above consumes wc.where_pred and places the filter correctly.
    // This block is intentionally empty — do NOT bind WHERE here.

    // Scope reset: only WITH output columns are visible after this point.
    // Preserve metadata (source_label, source_prop_id, strong_typed) from old
    // symbols so that downstream SET/REMOVE can resolve property IDs.
    auto old_symbols = std::move(ctx_.symbols);
    ctx_.symbols.clear();
    ctx_.next_column_index = 0;
    for (size_t i = 0; i < with_outputs.size(); ++i) {
        ColumnInfo info;
        info.name = with_outputs[i].first;
        info.type = std::move(with_outputs[i].second);
        info.column_index = static_cast<uint32_t>(i);
        // Carry metadata from the old symbol, but take the slot chosen for
        // this projection (source slot for `a AS b`, fresh for expressions).
        auto it = old_symbols.find(with_outputs[i].first);
        if (it != old_symbols.end()) {
            info.source_labels = it->second.source_labels;
            info.source_prop_id = it->second.source_prop_id;
            info.strong_typed = it->second.strong_typed;
        }
        if (i < with_output_slots.size() && with_output_slots[i] != INVALID_SLOT_ID)
            info.slot_id = with_output_slots[i];
        else if (it != old_symbols.end())
            info.slot_id = it->second.slot_id;
        ctx_.symbols[with_outputs[i].first] = std::move(info);
    }
    ctx_.next_column_index = static_cast<uint32_t>(with_outputs.size());

    return current;
}

} // namespace binder
} // namespace eugraph
