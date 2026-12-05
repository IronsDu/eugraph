#include "query/planner/binder.hpp"

#include "common/config/env_vars.hpp"

#include "query/planner/binder/pattern/pattern_graph.hpp"

#include "query/planner/binder/bind_binary_op.hpp"
#include "query/planner/bound_expression/bound_literal.hpp"
#include "query/planner/logical_plan/operator/bound_aggregate_op.hpp"

#include "query/planner/logical_plan/operator/bound_binary_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_left_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_apply_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_varlen_expand_op.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <iterator>
#include <set>
#include <spdlog/spdlog.h>
#include <unordered_map>
#include <unordered_set>

namespace eugraph {
namespace binder {

cypher::PatternPart clonePatternPart(const cypher::PatternPart& in);

namespace {

PropertyValue literalToPropertyValue(const std::variant<cypher::NullValue, bool, int64_t, double, std::string>& val) {
    return std::visit(
        [](const auto& v) -> PropertyValue {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, cypher::NullValue>)
                return std::monostate{};
            else
                return v;
        },
        val);
}

cypher::Expression cloneExpression(const cypher::Expression& expr);

} // anonymous namespace

// Forward declare for the anonymous namespace helper
namespace {
cypher::Expression cloneExpression(const cypher::Expression& expr) {
    return std::visit(
        [](const auto& ptr) -> cypher::Expression {
            using T = std::decay_t<decltype(ptr)>;
            using Elem = typename T::element_type;
            if constexpr (std::is_same_v<Elem, cypher::Literal>) {
                return std::make_unique<cypher::Literal>(*ptr);
            } else if constexpr (std::is_same_v<Elem, cypher::ParenExpr>) {
                auto c = std::make_unique<cypher::ParenExpr>();
                c->inner = cloneExpression(ptr->inner);
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::Variable>) {
                return std::make_unique<cypher::Variable>(*ptr);
            } else if constexpr (std::is_same_v<Elem, cypher::Parameter>) {
                return std::make_unique<cypher::Parameter>(*ptr);
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                auto c = std::make_unique<cypher::BinaryOp>();
                c->op = ptr->op;
                c->left = cloneExpression(ptr->left);
                c->right = cloneExpression(ptr->right);
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                auto c = std::make_unique<cypher::UnaryOp>();
                c->op = ptr->op;
                c->operand = cloneExpression(ptr->operand);
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                auto c = std::make_unique<cypher::FunctionCall>();
                c->name = ptr->name;
                c->distinct = ptr->distinct;
                for (const auto& a : ptr->args)
                    c->args.push_back(cloneExpression(a));
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                auto c = std::make_unique<cypher::PropertyAccess>();
                c->object = cloneExpression(ptr->object);
                c->property = ptr->property;
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::LabelCastExpr>) {
                auto c = std::make_unique<cypher::LabelCastExpr>();
                c->object = cloneExpression(ptr->object);
                c->label = ptr->label;
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::ListExpr>) {
                auto c = std::make_unique<cypher::ListExpr>();
                for (const auto& e : ptr->elements)
                    c->elements.push_back(cloneExpression(e));
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::MapExpr>) {
                auto c = std::make_unique<cypher::MapExpr>();
                for (const auto& [k, v] : ptr->entries)
                    c->entries.emplace_back(k, cloneExpression(v));
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::SubscriptExpr>) {
                auto c = std::make_unique<cypher::SubscriptExpr>();
                c->list = cloneExpression(ptr->list);
                c->index = cloneExpression(ptr->index);
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::SliceExpr>) {
                auto c = std::make_unique<cypher::SliceExpr>();
                c->list = cloneExpression(ptr->list);
                if (ptr->from)
                    c->from = cloneExpression(*ptr->from);
                if (ptr->to)
                    c->to = cloneExpression(*ptr->to);
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::CaseExpr>) {
                auto c = std::make_unique<cypher::CaseExpr>();
                if (ptr->subject)
                    c->subject = cloneExpression(*ptr->subject);
                for (const auto& [w, t] : ptr->when_thens)
                    c->when_thens.emplace_back(cloneExpression(w), cloneExpression(t));
                if (ptr->else_expr)
                    c->else_expr = cloneExpression(*ptr->else_expr);
                return c;
            } else if constexpr (std::is_same_v<Elem, cypher::ExistsExpr>) {
                // Nested pattern predicates are cloned through this helper
                // when an outer EXISTS rewrites its WHERE into the synthetic
                // MATCH.  Dropping the node here replaced the inner EXISTS
                // with a null literal, making the nested predicate always
                // false.
                auto c = std::make_unique<cypher::ExistsExpr>();
                for (const auto& pattern : ptr->patterns)
                    c->patterns.push_back(clonePatternPart(pattern));
                if (ptr->where_pred)
                    c->where_pred = cloneExpression(*ptr->where_pred);
                c->is_bare_predicate = ptr->is_bare_predicate;
                return c;
            } else {
                return std::make_unique<cypher::Literal>();
            }
        },
        expr);
}
} // anonymous namespace

namespace {

/// Collect every variable name mentioned in an expression tree.
/// This is intentionally expression-shape complete: OPTIONAL MATCH WHERE and
/// EXISTS disjunctions use it to discover outer variables that must be
/// correlated into the right sub-plan, regardless of the expression node type
/// (ListExpr, ParenExpr, CaseExpr, subscripts, slices, quantifiers, ...).
void collectExpressionVariableNames(const cypher::Expression& expr, std::vector<std::string>& out) {
    std::visit(
        [&](const auto& ptr) {
            using T = std::decay_t<decltype(ptr)>;
            using E = typename T::element_type;
            if constexpr (std::is_same_v<E, cypher::Variable>) {
                out.push_back(ptr->name);
            } else if constexpr (std::is_same_v<E, cypher::PropertyAccess>) {
                collectExpressionVariableNames(ptr->object, out);
            } else if constexpr (std::is_same_v<E, cypher::LabelCastExpr>) {
                collectExpressionVariableNames(ptr->object, out);
            } else if constexpr (std::is_same_v<E, cypher::BinaryOp>) {
                collectExpressionVariableNames(ptr->left, out);
                collectExpressionVariableNames(ptr->right, out);
            } else if constexpr (std::is_same_v<E, cypher::UnaryOp>) {
                collectExpressionVariableNames(ptr->operand, out);
            } else if constexpr (std::is_same_v<E, cypher::FunctionCall>) {
                for (const auto& arg : ptr->args)
                    collectExpressionVariableNames(arg, out);
            } else if constexpr (std::is_same_v<E, cypher::ListExpr>) {
                for (const auto& elem : ptr->elements)
                    collectExpressionVariableNames(elem, out);
            } else if constexpr (std::is_same_v<E, cypher::MapExpr>) {
                for (const auto& [_, v] : ptr->entries)
                    collectExpressionVariableNames(v, out);
            } else if constexpr (std::is_same_v<E, cypher::CaseExpr>) {
                if (ptr->subject)
                    collectExpressionVariableNames(*ptr->subject, out);
                for (const auto& [w, t] : ptr->when_thens) {
                    collectExpressionVariableNames(w, out);
                    collectExpressionVariableNames(t, out);
                }
                if (ptr->else_expr)
                    collectExpressionVariableNames(*ptr->else_expr, out);
            } else if constexpr (std::is_same_v<E, cypher::SubscriptExpr>) {
                collectExpressionVariableNames(ptr->list, out);
                collectExpressionVariableNames(ptr->index, out);
            } else if constexpr (std::is_same_v<E, cypher::SliceExpr>) {
                collectExpressionVariableNames(ptr->list, out);
                if (ptr->from)
                    collectExpressionVariableNames(*ptr->from, out);
                if (ptr->to)
                    collectExpressionVariableNames(*ptr->to, out);
            } else if constexpr (std::is_same_v<E, cypher::AllExpr> || std::is_same_v<E, cypher::AnyExpr> ||
                                 std::is_same_v<E, cypher::NoneExpr> || std::is_same_v<E, cypher::SingleExpr>) {
                collectExpressionVariableNames(ptr->list_expr, out);
                if (ptr->where_pred)
                    collectExpressionVariableNames(*ptr->where_pred, out);
            } else if constexpr (std::is_same_v<E, cypher::ListComprehension>) {
                collectExpressionVariableNames(ptr->list_expr, out);
                if (ptr->where_pred)
                    collectExpressionVariableNames(*ptr->where_pred, out);
                if (ptr->projection)
                    collectExpressionVariableNames(*ptr->projection, out);
            } else if constexpr (std::is_same_v<E, cypher::ParenExpr>) {
                collectExpressionVariableNames(ptr->inner, out);
            }
        },
        expr);
}

} // anonymous namespace

// ==================== Pattern-graph semantic pre-pass ====================

namespace {

bool isAggregateName(const std::string& name) {
    std::string lower;
    lower.reserve(name.size());
    for (unsigned char c : name)
        lower.push_back(static_cast<char>(std::tolower(c)));
    return lower == "count" || lower == "sum" || lower == "avg" || lower == "min" || lower == "max" ||
           lower == "collect" || lower == "percentile_cont" || lower == "percentile_disc" ||
           lower == "percentilecont" || lower == "percentiledisc" || lower == "st_dev" || lower == "st_dev_p";
}

bool containsAggregate(const cypher::Expression& expr) {
    return std::visit(
        [&](const auto& ptr) -> bool {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                if (isAggregateName(ptr->name))
                    return true;
                for (const auto& arg : ptr->args) {
                    if (containsAggregate(arg))
                        return true;
                }
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                return containsAggregate(ptr->left) || containsAggregate(ptr->right);
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                return containsAggregate(ptr->operand);
            } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                return containsAggregate(ptr->object);
            } else if constexpr (std::is_same_v<Elem, cypher::ListExpr>) {
                for (const auto& e : ptr->elements) {
                    if (containsAggregate(e))
                        return true;
                }
            } else if constexpr (std::is_same_v<Elem, cypher::MapExpr>) {
                for (const auto& [k, v] : ptr->entries) {
                    (void)k;
                    if (containsAggregate(v))
                        return true;
                }
            } else if constexpr (std::is_same_v<Elem, cypher::CaseExpr>) {
                if (ptr->subject && containsAggregate(*ptr->subject))
                    return true;
                for (const auto& [w, t] : ptr->when_thens) {
                    if (containsAggregate(w) || containsAggregate(t))
                        return true;
                }
                return ptr->else_expr && containsAggregate(*ptr->else_expr);
            }
            return false;
        },
        expr);
}

bool propertyOnPath(const cypher::Expression& expr, const MatchPatternGraph& graph) {
    std::set<std::string> path_vars;
    for (const auto& part : graph.parts) {
        if (part.path_variable)
            path_vars.insert(*part.path_variable);
    }
    return std::visit(
        [&](const auto& ptr) -> bool {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                bool object_is_path = false;
                std::visit(
                    [&](const auto& obj) {
                        if constexpr (std::is_same_v<typename std::decay_t<decltype(obj)>::element_type,
                                                     cypher::Variable>) {
                            object_is_path = path_vars.count(obj->name) > 0;
                        }
                    },
                    ptr->object);
                return object_is_path || propertyOnPath(ptr->object, graph);
            } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                return propertyOnPath(ptr->left, graph) || propertyOnPath(ptr->right, graph);
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                return propertyOnPath(ptr->operand, graph);
            } else if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                for (const auto& arg : ptr->args) {
                    if (propertyOnPath(arg, graph))
                        return true;
                }
            }
            return false;
        },
        expr);
}

bool validateMatchPatternVariables(const MatchPatternGraph& graph, Binder& binder) {
    std::unordered_set<std::string> node_vars;
    for (const auto& node : graph.nodes) {
        if (!node.variable.empty())
            node_vars.insert(node.variable);
    }

    // RelationshipUniquenessViolation is specifically for using the same
    // relationship variable twice as a relationship in one pattern. A
    // variable used once as a relationship and once as a node is handled by
    // normal VariableTypeConflict binding below.
    std::unordered_map<std::string, size_t> first_rel_part;
    for (size_t part_idx = 0; part_idx < graph.parts.size(); ++part_idx) {
        const auto& part = graph.parts[part_idx];
        for (const auto& rel : graph.relationships) {
            if (rel.variable.empty() || node_vars.count(rel.variable) ||
                std::find(part.ordered_elements.begin(), part.ordered_elements.end(), rel.id) ==
                    part.ordered_elements.end()) {
                continue;
            }
            auto [it, inserted] = first_rel_part.emplace(rel.variable, part_idx);
            if (!inserted && it->second == part_idx) {
                binder.error("RelationshipUniquenessViolation: relationship variable '" + rel.variable +
                             "' is used more than once in the same pattern");
                return false;
            }
        }
    }

    return true;
}

} // namespace

// ==================== Pattern Orientation Helpers ====================

namespace {

std::optional<cypher::PropertiesMap> clonePropertiesMap(const std::optional<cypher::PropertiesMap>& in) {
    if (!in.has_value())
        return std::nullopt;
    cypher::PropertiesMap out;
    out.entries.reserve(in->entries.size());
    for (const auto& [key, value] : in->entries)
        out.entries.emplace_back(key, cloneExpression(value));
    return out;
}

cypher::NodePattern cloneNodePattern(const cypher::NodePattern& in) {
    cypher::NodePattern out;
    out.variable = in.variable;
    out.labels = in.labels;
    out.properties = clonePropertiesMap(in.properties);
    return out;
}

cypher::RelationshipPattern cloneRelationshipPattern(const cypher::RelationshipPattern& in) {
    cypher::RelationshipPattern out;
    out.variable = in.variable;
    out.rel_types = in.rel_types;
    out.properties = clonePropertiesMap(in.properties);
    out.direction = in.direction;
    if (in.range.has_value())
        out.range = std::make_pair(cloneExpression(in.range->first), cloneExpression(in.range->second));
    return out;
}

/// Reverse a fixed-length pattern chain so a bound tail can drive the traversal.
/// Example: `(a)<-[:R]-(b)<-[:S]-(c)` with `c` already bound becomes
/// `(c)-[:S]->(b)-[:R]->(a)`. Variable-length and named-path chains are left
/// alone (path element order / hop semantics are observable).
cypher::PatternPart reverseFixedPattern(const cypher::PatternPart& in) {
    cypher::PatternPart out;
    out.variable = in.variable;
    const auto& elem = in.element;
    out.element.node = cloneNodePattern(elem.chain.back().second);
    for (size_t i = elem.chain.size(); i-- > 0;) {
        auto rel = cloneRelationshipPattern(elem.chain[i].first);
        if (rel.direction == cypher::RelationshipDirection::LEFT_TO_RIGHT)
            rel.direction = cypher::RelationshipDirection::RIGHT_TO_LEFT;
        else if (rel.direction == cypher::RelationshipDirection::RIGHT_TO_LEFT)
            rel.direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
        const auto& node = (i == 0) ? elem.node : elem.chain[i - 1].second;
        out.element.chain.emplace_back(std::move(rel), cloneNodePattern(node));
    }
    return out;
}

} // namespace

cypher::PatternPart clonePatternPart(const cypher::PatternPart& in) {
    cypher::PatternPart out;
    out.variable = in.variable;
    out.element.node = cloneNodePattern(in.element.node);
    for (const auto& [rel, node] : in.element.chain)
        out.element.chain.emplace_back(cloneRelationshipPattern(rel), cloneNodePattern(node));
    return out;
}

// ==================== MATCH Binding ====================

void Binder::inferEndpointLabels(const std::vector<cypher::PatternPart>& patterns) {
    static const bool enabled = std::getenv(config::kEnvDerivedLabelProbe) != nullptr;
    if (!enabled || !catalog_.hasDerivedLabels())
        return;
    static const bool debug = std::getenv(config::kEnvPlanDebug) != nullptr;

    std::unordered_map<std::string, std::vector<LabelId>> constraints;
    auto normalize = [](std::vector<LabelId>& labels) {
        std::sort(labels.begin(), labels.end());
        labels.erase(std::unique(labels.begin(), labels.end()), labels.end());
    };
    auto constrain = [&](const cypher::NodePattern& node, const std::vector<LabelId>* labels) {
        if (!labels || labels->empty() || !node.variable || node.variable->empty())
            return;
        // An explicit label in the pattern is authoritative; never override it.
        if (!node.labels.empty())
            return;
        auto& current = constraints[*node.variable];
        if (current.empty()) {
            current = *labels;
            normalize(current);
            return;
        }
        std::vector<LabelId> intersection;
        std::set_intersection(current.begin(), current.end(), labels->begin(), labels->end(),
                              std::back_inserter(intersection));
        current.swap(intersection);
    };
    auto constrainUnion = [&](const cypher::NodePattern& node, const std::vector<LabelId>* a,
                              const std::vector<LabelId>* b) {
        std::vector<LabelId> merged;
        if (a)
            merged.insert(merged.end(), a->begin(), a->end());
        if (b)
            merged.insert(merged.end(), b->begin(), b->end());
        normalize(merged);
        constrain(node, &merged);
    };

    for (const auto& part : patterns) {
        const cypher::NodePattern* previous = &part.element.node;
        for (const auto& [rel, node] : part.element.chain) {
            const cypher::NodePattern* next = &node;
            // Only single-hop, single-type relationships participate: a VLE or
            // an alternation of edge labels does not pin a single endpoint set.
            if (!rel.range.has_value() && rel.rel_types.size() == 1) {
                const EdgeLabelId elid = catalog_.edgeLabelNameToId(rel.rel_types.front());
                if (elid != INVALID_EDGE_LABEL_ID) {
                    const std::vector<LabelId>* src = catalog_.edgeSrcLabels(elid);
                    const std::vector<LabelId>* dst = catalog_.edgeDstLabels(elid);
                    switch (rel.direction) {
                    case cypher::RelationshipDirection::LEFT_TO_RIGHT:
                        constrain(*previous, src);
                        constrain(*next, dst);
                        break;
                    case cypher::RelationshipDirection::RIGHT_TO_LEFT:
                        constrain(*previous, dst);
                        constrain(*next, src);
                        break;
                    case cypher::RelationshipDirection::UNDIRECTED:
                        constrainUnion(*previous, src, dst);
                        constrainUnion(*next, src, dst);
                        break;
                    }
                }
            }
            previous = next;
        }
    }

    for (const auto& [name, labels] : constraints) {
        if (labels.empty())
            continue;
        auto info_it = ctx_.symbols.find(name);
        if (info_it == ctx_.symbols.end())
            continue;
        ColumnInfo& info = info_it->second;
        if (!info.source_labels.empty())
            continue;
        if (info.type.kind != BoundTypeKind::VERTEX && info.type.kind != BoundTypeKind::VERTEX_REF)
            continue;
        info.inferred_labels = labels;
        auto sem_it = ctx_.slot_semantics.find(info.slot_id);
        if (sem_it != ctx_.slot_semantics.end())
            sem_it->second.inferred_labels = labels;
        if (debug) {
            std::string joined;
            for (LabelId lid : labels) {
                const LabelDef* def = catalog_.lookupLabel(lid);
                if (!joined.empty())
                    joined += ",";
                joined += def ? def->name : std::to_string(lid);
            }
            spdlog::info("[INFER] {} -> candidates=[{}]", name, joined);
        }
    }
}

std::optional<BoundLogicalOperator> Binder::bindMatch(const cypher::MatchClause& match,
                                                      std::optional<BoundLogicalOperator> parent, bool skip_where,
                                                      bool defer_inline_filters) {
    if (match.patterns.empty()) {
        error("MATCH clause has no patterns");
        return std::nullopt;
    }

    MatchPatternGraph pattern_graph = MatchPatternGraphBuilder{}.build(match);
    if (!validateMatchPatternVariables(pattern_graph, *this))
        return std::nullopt;
    if (match.where_pred && containsAggregate(*match.where_pred)) {
        error("InvalidAggregation: aggregate functions are not allowed in MATCH WHERE");
        return std::nullopt;
    }
    if (match.where_pred && propertyOnPath(*match.where_pred, pattern_graph)) {
        error("InvalidArgumentType: property access is not supported on path values");
        return std::nullopt;
    }

    std::optional<BoundLogicalOperator> current;
    std::vector<std::string> match_edge_vars;

    auto bindConstantHops = [&](const cypher::Expression& expr, int64_t& out) -> bool {
        auto bound = bindExpression(expr);
        if (!bound || !std::holds_alternative<BoundLiteral>(*bound))
            return false;
        const auto& lit = std::get<BoundLiteral>(*bound);
        if (auto* i = std::get_if<int64_t>(&lit.value)) {
            out = *i;
            return true;
        }
        return false;
    };

    auto bindShortestPathPart = [&](const cypher::PatternPart& pp,
                                    std::optional<BoundLogicalOperator> child) -> std::optional<BoundLogicalOperator> {
        if (pp.element.chain.size() != 1) {
            error("SyntaxError: shortestPath requires exactly one relationship");
            return std::nullopt;
        }
        const auto& start_node = pp.element.node;
        const auto& [rel, end_node] = pp.element.chain.front();
        if (!start_node.variable.has_value() || !end_node.variable.has_value()) {
            error("SyntaxError: shortestPath endpoints must be named");
            return std::nullopt;
        }
        const std::string start_name = *start_node.variable;
        const std::string end_name = *end_node.variable;
        const bool start_bound = ctx_.lookup(start_name) != nullptr;
        const bool end_bound = ctx_.lookup(end_name) != nullptr;

        if (!start_bound && !end_bound) {
            cypher::MatchClause endpoints;
            endpoints.optional = false;
            cypher::PatternPart sp;
            sp.element.node = cloneNodePattern(start_node);
            cypher::PatternPart ep;
            ep.element.node = cloneNodePattern(end_node);
            endpoints.patterns.push_back(std::move(sp));
            endpoints.patterns.push_back(std::move(ep));
            auto endpoint_plan = bindMatch(endpoints, std::nullopt, /*skip_where=*/true, false);
            if (!endpoint_plan)
                return std::nullopt;
            if (child.has_value()) {
                error("SyntaxError: shortestPath with fresh endpoints cannot follow an existing pattern");
                return std::nullopt;
            }
            child = std::move(*endpoint_plan);
        } else if (!start_bound || !end_bound) {
            error("SyntaxError: shortestPath endpoints must both be bound or both fresh");
            return std::nullopt;
        }
        if (!child.has_value()) {
            error("SyntaxError: shortestPath has no input row");
            return std::nullopt;
        }

        const auto* start_info = ctx_.lookup(start_name);
        const auto* end_info = ctx_.lookup(end_name);
        if (!start_info || !end_info)
            return std::nullopt;

        auto vle = std::make_unique<BoundVarLenExpandOp>();
        vle->src_variable = start_name;
        vle->src_column_index = start_info->column_index;
        vle->src_slot_id = start_info->slot_id;
        vle->dst_variable = end_name;
        vle->dst_column_index = end_info->column_index;
        vle->dst_slot_id = end_info->slot_id;
        vle->direction = rel.direction;
        vle->all_edge_labels = rel.rel_types.empty();
        if (!vle->all_edge_labels)
            vle->edge_label_ids = catalog_.resolveEdgeLabelIds(normalizeRelationshipTypes(rel.rel_types));
        vle->min_hops = 1;
        vle->max_hops = -1;
        if (rel.range.has_value()) {
            if (!bindConstantHops(rel.range->first, vle->min_hops) ||
                !bindConstantHops(rel.range->second, vle->max_hops))
                return std::nullopt;
        }
        vle->shortest_path = pp.search == cypher::PathSearchMode::SHORTEST;
        vle->all_shortest_paths = pp.search == cypher::PathSearchMode::ALL_SHORTEST;
        vle->child = std::move(*child);

        if (pp.variable.has_value()) {
            const uint32_t path_col = nextColumnIndex();
            ColumnInfo path_info = makeColumnInfo(*pp.variable, BoundType::Path());
            path_info.column_index = path_col;
            vle->path_slot_id = path_info.slot_id;
            ctx_.symbols[*pp.variable] = std::move(path_info);
            vle->path_variable = *pp.variable;
            vle->path_column_index = path_col;
            vle->path_handled_by_varlen = true;
        }
        return BoundLogicalOperator(std::move(vle));
    };

    for (size_t pi = 0; pi < match.patterns.size(); ++pi) {
        const auto& pp = match.patterns[pi];
        const auto& element = pp.element;

        // For patterns after the first, join with previous via cross product
        std::optional<BoundLogicalOperator> previous = std::move(current);
        current = std::nullopt;

        if (pp.search != cypher::PathSearchMode::NONE) {
            std::optional<BoundLogicalOperator> child;
            if (previous.has_value())
                child = std::move(*previous);
            else if (pi == 0 && parent.has_value())
                child = std::move(*parent);
            current = bindShortestPathPart(pp, std::move(child));
            if (!current)
                return std::nullopt;
            continue;
        }

        // A later pattern part whose start node is already bound in the
        // current plan is a correlated continuation: reuse the existing
        // column as the expand source instead of scanning it independently
        // and constraining it with a post-CrossProduct equality filter.
        const ColumnInfo* previous_start_info = nullptr;
        bool correlated_with_previous = false;
        if (pi > 0 && previous && element.node.variable) {
            previous_start_info = ctx_.lookup(*element.node.variable);
            if (previous_start_info && isCompatibleForPatternUse(previous_start_info->type, BoundType::Vertex())) {
                correlated_with_previous = true;
            }
        }

        // Bind each isolated later pattern part in a fresh scope; variables
        // reused in non-start positions are still joined by equality filters.
        BindContext::Snapshot part_left_scope;
        BindContext::Snapshot part_right_scope;
        bool isolate_part = (pi > 0) && !correlated_with_previous;
        if (isolate_part) {
            part_left_scope = ctx_.save();
            ctx_.beginSubScope();
        }

        // Only the first pattern in a correlated MATCH reuses the parent.
        bool correlated = (pi == 0) && parent.has_value();

        // Bind start node
        std::string start_var;
        uint32_t start_col;
        std::vector<LabelId> start_labels;
        std::vector<uint16_t> start_prop_ids;

        // Anonymous MATCH () after a preceding clause: treat as a fresh
        // all-nodes scan; the cross product is created in binder.cpp
        // (CREATE3 [3]).
        if (correlated && !element.node.variable) {
            correlated = false;
        }

        if (correlated || correlated_with_previous) {
            const ColumnInfo* start_info =
                correlated_with_previous ? previous_start_info : ctx_.lookup(*element.node.variable);
            if (!start_info) {
                error("MATCH after WITH on unrelated variable '" + *element.node.variable + "' is not yet supported");
                return std::nullopt;
            }
            if (!bindNodePattern(element.node, start_var, start_col, start_labels, start_prop_ids, true))
                return std::nullopt;
            start_col = start_info->column_index;
        } else {
            if (!bindNodePattern(element.node, start_var, start_col, start_labels, start_prop_ids))
                return std::nullopt;
        }

        // Collect bound variable names for path building
        std::vector<std::string> path_element_vars;
        path_element_vars.push_back(start_var);

        // Create scan operator (or reuse the already-bound start variable
        // from the parent / previous pattern part for correlated MATCH).
        if (correlated || correlated_with_previous) {
            if (correlated) {
                current = std::move(*parent);
            } else {
                current = std::move(*previous);
            }

            // Correlated MATCH start nodes must still satisfy their label
            // predicates. The parent pipeline already carries the variable, so
            // add an explicit label filter instead of a fresh LabelScan.
            for (const auto& label_name : element.node.labels) {
                auto var_expr = std::make_unique<cypher::Variable>();
                var_expr->name = start_var;
                auto fc = std::make_unique<cypher::FunctionCall>();
                fc->name = "labels";
                fc->args.push_back(std::move(var_expr));
                auto lit = std::make_unique<cypher::Literal>();
                lit->value = label_name;
                auto in = std::make_unique<cypher::BinaryOp>();
                in->op = cypher::BinaryOperator::IN;
                in->left = std::move(lit);
                in->right = std::move(fc);
                auto pred = bindExpression(cypher::Expression(std::move(in)));
                if (pred && current) {
                    BoundFilterOp filter;
                    filter.predicate = std::move(*pred);
                    filter.child = std::move(*current);
                    current = std::make_unique<BoundFilterOp>(std::move(filter));
                }
            }
        } else if (!start_labels.empty() || !element.node.labels.empty()) {
            BoundLabelScanOp scan;
            scan.variable = start_var;
            scan.column_index = start_col;
            if (const auto* info = ctx_.lookup(start_var))
                scan.slot_id = info->slot_id;
            scan.label_ids = start_labels;
            scan.label_names = element.node.labels;
            current = scan;
        } else {
            BoundScanOp scan;
            scan.variable = start_var;
            scan.column_index = start_col;
            if (const auto* info = ctx_.lookup(start_var))
                scan.slot_id = info->slot_id;
            current = scan;
        }

        // Parameter as entire properties map ($param) is not allowed in MATCH.
        // Parameters as property values ({name: $name}) are fine — they flow
        // through normal expression binding.
        if (element.node.properties) {
            for (const auto& [pn, _] : element.node.properties->entries) {
                if (pn == "$param") {
                    error("InvalidParameterUse: MATCH does not support parameter as node predicate");
                    return std::nullopt;
                }
            }
        }

        // Process inline properties on start node as filter
        std::optional<BoundLogicalOperator> inline_filter;
        if (!defer_inline_filters && element.node.properties && current) {
            for (const auto& [prop_name, prop_expr] : element.node.properties->entries) {
                // Create the property access expression and equality filter
                auto var_expr = std::make_unique<cypher::Variable>();
                var_expr->name = start_var;
                auto prop_access = std::make_unique<cypher::PropertyAccess>();
                prop_access->object = std::move(var_expr);
                prop_access->property = prop_name;

                auto eq = std::make_unique<cypher::BinaryOp>();
                eq->op = cypher::BinaryOperator::EQ;
                eq->left = std::move(prop_access);
                eq->right = cloneExpression(prop_expr);

                auto filter_pred = bindExpression(cypher::Expression(std::move(eq)));
                if (filter_pred && current) {
                    BoundFilterOp filter;
                    filter.predicate = std::move(*filter_pred);
                    filter.child = std::move(*current);
                    current = std::make_unique<BoundFilterOp>(std::move(filter));
                }
            }
        }

        // Process chain: expand hops
        std::string prev_edge_var;
        for (const auto& [rel_pat, node_pat] : element.chain) {
            if (!current)
                break;

            // Parameter as entire properties map is not allowed in MATCH.
            if (rel_pat.properties) {
                for (const auto& [pn, _] : rel_pat.properties->entries) {
                    if (pn == "$param") {
                        error("InvalidParameterUse: MATCH does not support parameter as relationship predicate");
                        return std::nullopt;
                    }
                }
            }
            if (node_pat.properties) {
                for (const auto& [pn, _] : node_pat.properties->entries) {
                    if (pn == "$param") {
                        error("InvalidParameterUse: MATCH does not support parameter as node predicate");
                        return std::nullopt;
                    }
                }
            }

            if (rel_pat.range.has_value()) {
                // ── Variable-length expand ──

                // P2: named edge variable → LIST<EDGE>. Anonymous varlen edges
                // still need an internal column when a named path must be
                // assembled later by PathBuildPhysicalOp.
                std::optional<std::string> edge_var;
                if (rel_pat.variable.has_value()) {
                    edge_var = *rel_pat.variable;
                } else if (pp.variable.has_value()) {
                    edge_var = "__anon_edge_" + std::to_string(nextAnonId());
                }
                // P3: edge property filters (resolved after edge type binding below)
                std::unordered_map<EdgeLabelId, std::vector<std::pair<uint16_t, PropertyValue>>> edge_prop_filters;
                std::unordered_map<EdgeLabelId, std::vector<std::pair<uint16_t, std::shared_ptr<BoundExpression>>>>
                    edge_prop_filter_exprs;

                // Extract min/max from range (both must be integer literals)
                auto extractIntLiteral = [&](const cypher::Expression& expr, int64_t& out) -> bool {
                    if (!std::holds_alternative<std::unique_ptr<cypher::Literal>>(expr)) {
                        error("Variable-length range bounds must be integer literals");
                        return false;
                    }
                    auto& lit = std::get<std::unique_ptr<cypher::Literal>>(expr);
                    if (!std::holds_alternative<int64_t>(lit->value)) {
                        error("Variable-length range bounds must be integer literals");
                        return false;
                    }
                    out = std::get<int64_t>(lit->value);
                    return true;
                };

                int64_t min_hops = 1, max_hops = 1;
                const auto& [min_expr, max_expr] = *rel_pat.range;
                if (!extractIntLiteral(min_expr, min_hops))
                    return std::nullopt;
                if (!extractIntLiteral(max_expr, max_hops))
                    return std::nullopt;

                if (min_hops < 0) {
                    error("SyntaxError: InvalidRelationshipPattern: Variable-length minimum hop count must be >= 0 "
                          "(got " +
                          std::to_string(min_hops) + ")");
                    return std::nullopt;
                }
                // Variable-length paths with max_hops < min_hops (empty
                // interval, e.g. *2..1) are valid — they match zero rows.
                // The VarLenExpandPhysicalOp DFS loop naturally handles
                // this by never executing a single iteration.

                // Bind edge types. Non-existent edge types produce an empty
                // label list, causing the expand to match zero rows — correct
                // behaviour for both OPTIONAL MATCH (null row via LeftJoin) and
                // regular MATCH (no matches when the edge type doesn't exist).
                std::vector<EdgeLabelId> edge_label_ids;
                if (!rel_pat.rel_types.empty()) {
                    edge_label_ids = catalog_.resolveEdgeLabelIds(normalizeRelationshipTypes(rel_pat.rel_types));
                } else {
                    for (const auto& [id, def] : catalog_.allEdgeLabels()) {
                        edge_label_ids.push_back(id);
                    }
                }

                // P3: resolve inline edge property filters
                if (rel_pat.properties.has_value()) {
                    for (const auto& [prop_name, prop_expr] : rel_pat.properties->entries) {
                        std::shared_ptr<BoundExpression> bound_filter;
                        PropertyValue prop_val;
                        const bool is_literal = std::holds_alternative<std::unique_ptr<cypher::Literal>>(prop_expr);
                        if (is_literal) {
                            auto& lit = std::get<std::unique_ptr<cypher::Literal>>(prop_expr);
                            prop_val = literalToPropertyValue(lit->value);
                        } else {
                            auto bound = bindExpression(prop_expr);
                            if (!bound) {
                                error("Failed to bind variable-length edge property filter");
                                return std::nullopt;
                            }
                            bound_filter = std::make_shared<BoundExpression>(std::move(*bound));
                        }

                        bool found = false;
                        for (auto lid : edge_label_ids) {
                            auto* def = catalog_.lookupEdgeLabelProperty(lid, prop_name);
                            if (def) {
                                if (is_literal)
                                    edge_prop_filters[lid].emplace_back(def->id, prop_val);
                                else
                                    edge_prop_filter_exprs[lid].emplace_back(def->id, bound_filter);
                                found = true;
                            }
                        }
                        if (!found) {
                            error("Edge property '" + prop_name + "' does not exist on the specified edge type(s)");
                            return std::nullopt;
                        }
                    }
                }

                // Bind target node
                std::string dst_var;
                uint32_t dst_col;
                std::vector<LabelId> dst_labels;
                std::vector<uint16_t> dst_prop_ids;
                if (!bindNodePattern(node_pat, dst_var, dst_col, dst_labels, dst_prop_ids))
                    return std::nullopt;

                // Create varlen expand operator
                auto varlen = std::make_unique<BoundVarLenExpandOp>();
                varlen->src_variable = start_var;
                varlen->src_column_index = start_col;
                if (const auto* sinfo = ctx_.lookup(start_var))
                    varlen->src_slot_id = sinfo->slot_id;
                varlen->dst_variable = dst_var;
                varlen->dst_column_index = dst_col;
                if (auto* dinfo = ctx_.lookup(dst_var))
                    varlen->dst_slot_id = dinfo->slot_id;
                varlen->dst_label_ids = dst_labels;
                varlen->dst_label_missing = !node_pat.labels.empty() && dst_labels.empty();
                varlen->all_edge_labels = rel_pat.rel_types.empty();
                if (varlen->all_edge_labels)
                    edge_label_ids.clear();
                varlen->edge_label_ids = std::move(edge_label_ids);
                varlen->direction = rel_pat.direction;
                varlen->min_hops = min_hops;
                varlen->max_hops = max_hops;
                varlen->prev_edge_var = prev_edge_var;

                // P1: handle named path variable. A single varlen hop can be
                // produced directly by VarLenExpand; mixed fixed/varlen chains
                // are assembled later by PathBuildPhysicalOp.
                if (pp.variable) {
                    if (edge_var && *edge_var == *pp.variable) {
                        error("VariableAlreadyBound: variable '" + *pp.variable +
                              "' already defined as relationship but used as path");
                        return std::nullopt;
                    }
                    auto* path_existing = ctx_.lookup(*pp.variable);
                    if (path_existing && !isCompatibleForPatternUse(path_existing->type, BoundType::Path())) {
                        error("VariableAlreadyBound: variable '" + *pp.variable + "' already defined as " +
                              path_existing->type.toString() + " but used as path");
                        return std::nullopt;
                    }
                    if (element.chain.size() == 1) {
                        varlen->path_variable = *pp.variable;
                        varlen->path_column_index = nextColumnIndex();
                        varlen->path_handled_by_varlen = true;
                        ctx_.symbols[varlen->path_variable] = makeColumnInfo(varlen->path_variable, BoundType::Path());
                        // makeColumnInfo allocates the binding's SlotId; the
                        // layout must publish that same slot, not a second one
                        // from an earlier allocateNamedSlot call.
                        varlen->path_slot_id = ctx_.symbols[varlen->path_variable].slot_id;
                    }
                }

                // P2: handle named edge variable → LIST<EDGE>
                if (edge_var) {
                    match_edge_vars.push_back(*edge_var);
                    auto* edge_existing = ctx_.lookup(*edge_var);
                    if (edge_existing &&
                        !isCompatibleForPatternUse(edge_existing->type, BoundType::List(BoundType::Edge()))) {
                        error("VariableTypeConflict: variable '" + *edge_var + "' already defined as " +
                              edge_existing->type.toString() + " but used as variable-length edge");
                        return std::nullopt;
                    }
                    varlen->edge_variable = *edge_var;
                    if (edge_existing) {
                        // Bound edge list: use the existing child column as a
                        // path filter and do not append a new output column.
                        varlen->bound_edge_list = true;
                        varlen->bound_edge_list_col_index = edge_existing->column_index;
                        varlen->edge_slot_id = edge_existing->slot_id;
                    } else {
                        varlen->edge_column_index = nextColumnIndex();
                        ctx_.symbols[varlen->edge_variable] =
                            makeColumnInfo(varlen->edge_variable, BoundType::List(BoundType::Edge()));
                        // Publish the binding's actual SlotId (see path above).
                        varlen->edge_slot_id = ctx_.symbols[varlen->edge_variable].slot_id;
                    }
                }

                // P3: edge property filters
                varlen->edge_prop_filters = std::move(edge_prop_filters);
                varlen->edge_prop_filter_exprs = std::move(edge_prop_filter_exprs);

                varlen->child = std::move(*current);
                current = std::move(varlen);

                // Inline properties on the target node
                if (!defer_inline_filters && node_pat.properties && current) {
                    for (const auto& [prop_name, prop_expr] : node_pat.properties->entries) {
                        auto var_expr = std::make_unique<cypher::Variable>();
                        var_expr->name = dst_var;
                        auto prop_access = std::make_unique<cypher::PropertyAccess>();
                        prop_access->object = std::move(var_expr);
                        prop_access->property = prop_name;

                        auto eq = std::make_unique<cypher::BinaryOp>();
                        eq->op = cypher::BinaryOperator::EQ;
                        eq->left = std::move(prop_access);
                        eq->right = cloneExpression(prop_expr);

                        auto filter_pred = bindExpression(cypher::Expression(std::move(eq)));
                        if (filter_pred && current) {
                            BoundFilterOp filter;
                            filter.predicate = std::move(*filter_pred);
                            filter.child = std::move(*current);
                            current = std::make_unique<BoundFilterOp>(std::move(filter));
                        }
                    }
                }

                if (edge_var)
                    path_element_vars.push_back(*edge_var);
                path_element_vars.push_back(dst_var);

                prev_edge_var = edge_var.value_or("");
                start_var = dst_var;
                start_col = dst_col;
                continue; // skip the normal Expand logic below
            }

            // ── Fixed-length (original) expand ──

            // Bind relationship
            std::string edge_var;
            uint32_t edge_col;
            std::vector<EdgeLabelId> edge_label_ids;
            std::vector<uint16_t> edge_prop_ids;
            if (!bindRelationshipPattern(rel_pat, edge_var, edge_col, edge_label_ids, edge_prop_ids))
                return std::nullopt;
            match_edge_vars.push_back(edge_var);
            prev_edge_var = edge_var;

            // Bind target node
            std::string dst_var;
            uint32_t dst_col;
            std::vector<LabelId> dst_labels;
            std::vector<uint16_t> dst_prop_ids;
            if (!bindNodePattern(node_pat, dst_var, dst_col, dst_labels, dst_prop_ids))
                return std::nullopt;

            // Create expand operator
            auto expand = std::make_unique<BoundExpandOp>();
            expand->src_variable = start_var;
            expand->src_column_index = start_col;
            if (auto* sinfo = ctx_.lookup(start_var))
                expand->src_slot_id = sinfo->slot_id;
            expand->edge_variable = edge_var;
            expand->edge_column_index = edge_col;
            if (auto* einfo = ctx_.lookup(edge_var))
                expand->edge_slot_id = einfo->slot_id;

            // Path elements follow the written order of the pattern:
            // previous node, relationship, destination node. The physical
            // Expand operator carries the actual EdgeKey direction.
            path_element_vars.push_back(edge_var);
            path_element_vars.push_back(dst_var);
            expand->dst_variable = dst_var;
            expand->dst_column_index = dst_col;
            if (auto* dinfo = ctx_.lookup(dst_var))
                expand->dst_slot_id = dinfo->slot_id;
            expand->dst_label_ids = dst_labels;
            expand->all_edge_labels = rel_pat.rel_types.empty();
            if (expand->all_edge_labels)
                edge_label_ids.clear();
            expand->edge_label_ids = edge_label_ids;
            expand->direction = rel_pat.direction;
            expand->child = std::move(*current);
            current = std::move(expand);

            // Inline properties on the relationship
            if (!defer_inline_filters && rel_pat.properties && current) {
                for (const auto& [prop_name, prop_expr] : rel_pat.properties->entries) {
                    auto var_expr = std::make_unique<cypher::Variable>();
                    var_expr->name = edge_var;
                    auto prop_access = std::make_unique<cypher::PropertyAccess>();
                    prop_access->object = std::move(var_expr);
                    prop_access->property = prop_name;

                    auto eq = std::make_unique<cypher::BinaryOp>();
                    eq->op = cypher::BinaryOperator::EQ;
                    eq->left = std::move(prop_access);
                    eq->right = cloneExpression(prop_expr);

                    auto filter_pred = bindExpression(cypher::Expression(std::move(eq)));
                    if (filter_pred && current) {
                        BoundFilterOp filter;
                        filter.predicate = std::move(*filter_pred);
                        filter.child = std::move(*current);
                        current = std::make_unique<BoundFilterOp>(std::move(filter));
                    }
                }
            }

            // Inline properties on the target node
            if (!defer_inline_filters && node_pat.properties && current) {
                for (const auto& [prop_name, prop_expr] : node_pat.properties->entries) {
                    auto var_expr = std::make_unique<cypher::Variable>();
                    var_expr->name = dst_var;
                    auto prop_access = std::make_unique<cypher::PropertyAccess>();
                    prop_access->object = std::move(var_expr);
                    prop_access->property = prop_name;

                    auto eq = std::make_unique<cypher::BinaryOp>();
                    eq->op = cypher::BinaryOperator::EQ;
                    eq->left = std::move(prop_access);
                    eq->right = cloneExpression(prop_expr);

                    auto filter_pred = bindExpression(cypher::Expression(std::move(eq)));
                    if (filter_pred && current) {
                        BoundFilterOp filter;
                        filter.predicate = std::move(*filter_pred);
                        filter.child = std::move(*current);
                        current = std::make_unique<BoundFilterOp>(std::move(filter));
                    }
                }
            }

            // This dst becomes the src for the next chain hop
            start_var = dst_var;
            start_col = dst_col;
        }

        // Handle named path variable
        if (pp.variable && current) {
            // Check if varlen expand already handles the path
            bool path_already_handled = false;
            std::visit(
                [&](auto& op) {
                    using T = std::decay_t<decltype(op)>;
                    if constexpr (std::is_same_v<T, std::unique_ptr<BoundVarLenExpandOp>>) {
                        if (op && op->path_handled_by_varlen)
                            path_already_handled = true;
                    }
                },
                *current);

            if (!path_already_handled) {
                for (const auto& [rel_pat, node_pat] : element.chain) {
                    (void)node_pat;
                    if (rel_pat.variable && *rel_pat.variable == *pp.variable) {
                        error("VariableAlreadyBound: variable '" + *pp.variable +
                              "' already defined as relationship but used as path");
                        return std::nullopt;
                    }
                }
                auto* path_existing = ctx_.lookup(*pp.variable);
                if (path_existing && !isCompatibleForPatternUse(path_existing->type, BoundType::Path())) {
                    error("VariableAlreadyBound: variable '" + *pp.variable + "' already defined as " +
                          path_existing->type.toString() + " but used as path");
                    return std::nullopt;
                }
                auto path_build = std::make_unique<BoundPathBuildOp>();
                path_build->path_variable = *pp.variable;
                path_build->path_column_index = nextColumnIndex();

                path_build->element_variables = path_element_vars;
                path_build->child = std::move(*current);

                ctx_.symbols[path_build->path_variable] = makeColumnInfo(path_build->path_variable, BoundType::Path());
                current = std::move(path_build);
            }
        }

        // For patterns after the first, join with previous via cross product.
        if (pi > 0 && !correlated_with_previous && previous && current) {
            if (isolate_part) {
                part_right_scope = ctx_.save();
                ctx_.restore(part_left_scope);

                for (const auto& [name, info] : part_right_scope.symbols) {
                    if (!ctx_.lookup(name)) {
                        ColumnInfo merged = info;
                        merged.column_index += part_left_scope.next_column_index;
                        ctx_.symbols[name] = std::move(merged);
                    }
                }
                ctx_.next_column_index = part_left_scope.next_column_index + part_right_scope.next_column_index;

                auto joined = bindCrossWithEqualities(std::move(*previous), std::move(*current), part_left_scope,
                                                      part_right_scope);
                if (!joined)
                    return std::nullopt;
                current = std::move(*joined);
            } else {
                auto join = std::make_unique<BoundBinaryJoinOp>();
                join->join_type = JoinType::Cross;
                join->left = std::move(*previous);
                join->right = std::move(*current);
                current = std::move(join);
            }
        }
    }

    // Infer possible labels for unlabeled endpoint variables from typed edge
    // endpoint metadata before the WHERE clause resolves properties on them.
    inferEndpointLabels(match.patterns);

    // Bind WHERE predicate
    // Enforce Cypher relationship uniqueness within this MATCH clause.
    // The predicate is evaluated row-by-row and keeps rows where every
    // traversed relationship id appears at most once.
    if (current && match_edge_vars.size() > 1) {
        const function::FunctionDef* unique_fn = func_registry_.lookup("__edge_unique", {});
        if (unique_fn) {
            auto unique_call = std::make_unique<binder::BoundFunctionCall>();
            unique_call->func_def = unique_fn;
            unique_call->return_type = BoundType::Bool();
            for (const auto& edge_var : match_edge_vars) {
                const ColumnInfo* edge_col = ctx_.lookup(edge_var);
                if (!edge_col)
                    continue;
                unique_call->args.push_back(BoundColumnRef(edge_col->column_index, edge_col->type, edge_var,
                                                           edge_col->slot_id, edge_col->scope_id));
            }
            BoundFilterOp unique_filter;
            unique_filter.predicate = BoundExpression(std::move(unique_call));
            unique_filter.child = std::move(*current);
            unique_filter.uniqueness_scope = ctx_.in_correlated_subplan
                                                 ? BoundFilterOp::UniquenessScope::CorrelatedSubplan
                                                 : BoundFilterOp::UniquenessScope::TopLevel;
            current = std::make_unique<BoundFilterOp>(std::move(unique_filter));
        }
    }

    if (match.where_pred && current && !skip_where) {
        auto where_op = bindWhere(*match.where_pred, std::move(*current));
        current = std::move(where_op);
    }

    return current;
}

// ==================== EXISTS Subquery Binding ====================

void Binder::collectExistsFromAnd(const cypher::Expression& expr,
                                  std::vector<std::pair<const cypher::ExistsExpr*, bool>>& out) {
    std::visit(
        [&](const auto& ptr) {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                if (ptr->op == cypher::BinaryOperator::AND) {
                    collectExistsFromAnd(ptr->left, out);
                    collectExistsFromAnd(ptr->right, out);
                }
            } else if constexpr (std::is_same_v<Elem, cypher::ExistsExpr>) {
                out.emplace_back(ptr.get(), false);
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                if (ptr->op == cypher::UnaryOperator::NOT) {
                    // Check if NOT wraps an EXISTS
                    bool found = false;
                    std::visit(
                        [&](const auto& inner) {
                            if constexpr (std::is_same_v<typename std::decay_t<decltype(inner)>::element_type,
                                                         cypher::ExistsExpr>) {
                                out.emplace_back(inner.get(), true);
                                found = true;
                            }
                        },
                        ptr->operand);
                    if (!found) {
                        // NOT wraps something else — also recurse into it for AND chains
                        // inside the NOT (e.g., NOT (a AND b AND EXISTS ...))
                        collectExistsFromAnd(ptr->operand, out);
                    }
                }
            }
        },
        expr);
}

std::optional<cypher::Expression> Binder::removeExistsFromWhere(const cypher::Expression& expr) {
    return std::visit(
        [&](const auto& ptr) -> std::optional<cypher::Expression> {
            using Elem = typename std::decay_t<decltype(ptr)>::element_type;
            if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                if (ptr->op == cypher::BinaryOperator::AND) {
                    auto left = removeExistsFromWhere(ptr->left);
                    auto right = removeExistsFromWhere(ptr->right);
                    if (left && right)
                        return cypher::makeBinaryOp(cypher::BinaryOperator::AND, std::move(*left), std::move(*right));
                    if (left)
                        return left;
                    return right;
                }
                return cloneExpression(expr);
            } else if constexpr (std::is_same_v<Elem, cypher::ExistsExpr>) {
                return std::nullopt;
            } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                if (ptr->op == cypher::UnaryOperator::NOT) {
                    auto inner = removeExistsFromWhere(ptr->operand);
                    if (!inner)
                        return std::nullopt; // NOT(EXISTS) → fully removed
                    return cypher::makeUnaryOp(cypher::UnaryOperator::NOT, std::move(*inner));
                }
                return cloneExpression(expr);
            } else {
                return cloneExpression(expr);
            }
        },
        expr);
}

namespace {

bool isVarProp(const cypher::Expression& expr, const std::string& var) {
    return std::visit(
        [&](const auto& ptr) -> bool {
            using T = std::decay_t<decltype(ptr)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<cypher::PropertyAccess>>) {
                if (!ptr)
                    return false;
                auto* obj = std::get_if<std::unique_ptr<cypher::Variable>>(&ptr->object);
                return obj && *obj && (*obj)->name == var;
            }
            return false;
        },
        expr);
}
bool isEndpointFn(const cypher::Expression& expr) {
    return std::visit(
        [&](const auto& ptr) -> bool {
            using T = std::decay_t<decltype(ptr)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<cypher::FunctionCall>>)
                return ptr && (ptr->name == "startNode" || ptr->name == "endNode");
            else if constexpr (std::is_same_v<T, std::unique_ptr<cypher::PropertyAccess>>)
                return ptr && isEndpointFn(ptr->object);
            else if constexpr (std::is_same_v<T, std::unique_ptr<cypher::ParenExpr>>)
                return ptr && isEndpointFn(ptr->inner);
            return false;
        },
        expr);
}
std::optional<cypher::Expression> anchorPred(const cypher::Expression& expr, const std::string& var) {
    if (auto* paren = std::get_if<std::unique_ptr<cypher::ParenExpr>>(&expr); paren && *paren)
        return anchorPred((*paren)->inner, var);
    auto* bin = std::get_if<std::unique_ptr<cypher::BinaryOp>>(&expr);
    if (!bin || !*bin)
        return std::nullopt;
    auto& b = **bin;
    if (b.op == cypher::BinaryOperator::EQ) {
        if ((isVarProp(b.left, var) && isEndpointFn(b.right)) || (isVarProp(b.right, var) && isEndpointFn(b.left)))
            return cloneExpression(expr);
        return std::nullopt;
    }
    if (b.op == cypher::BinaryOperator::AND || b.op == cypher::BinaryOperator::OR) {
        auto l = anchorPred(b.left, var), r = anchorPred(b.right, var);
        if (b.op == cypher::BinaryOperator::OR && (!l || !r))
            return std::nullopt;
        if (!l && !r)
            return std::nullopt;
        if (!l)
            return r;
        if (!r)
            return l;
        auto out = std::make_unique<cypher::BinaryOp>();
        out->op = b.op;
        out->left = std::move(*l);
        out->right = std::move(*r);
        return cypher::Expression(std::move(out));
    }
    return std::nullopt;
}
} // namespace

std::optional<BoundLogicalOperator> Binder::bindExistsSubPlan(const cypher::ExistsExpr& exists,
                                                              std::vector<std::pair<uint32_t, uint32_t>>& correlation,
                                                              const std::vector<std::string>& preset_corr_vars,
                                                              const std::string& extra_corr_var,
                                                              SlotId extra_corr_slot) {
    bool is_full_query = (exists.full_query != nullptr);
    // For full EXISTS subquery, extract the first MATCH clause's patterns
    // into a local vector to reuse the simple EXISTS binding path.
    // Also validate remaining clauses and save any WITH for post-match binding.
    std::vector<cypher::PatternPart> full_query_patterns;
    std::optional<cypher::Expression> full_query_where;
    const cypher::WithClause* full_query_with = nullptr;
    // Grandparent-scope variables collected from full_query's WHERE for
    // nested EXISTS: these must be threaded through the CorrelatedSource
    // so the inner SemiJoin can find them in the left layout.
    std::vector<std::string> extra_corr_vars;
    bool found_match = false;
    if (is_full_query) {
        for (auto& clause : exists.full_query->clauses) {
            if (auto* mc = std::get_if<std::unique_ptr<cypher::MatchClause>>(&clause)) {
                full_query_patterns = std::move((*mc)->patterns);
                full_query_where = std::move((*mc)->where_pred);
                found_match = true;
                if (full_query_where) {
                    std::function<void(const cypher::Expression&)> collect;
                    collect = [&](const cypher::Expression& expr) {
                        std::visit(
                            [&](const auto& ptr) {
                                using E = typename std::decay_t<decltype(ptr)>::element_type;
                                if constexpr (std::is_same_v<E, cypher::Variable>) {
                                    // Collect all grandparent-scope variables
                                    // that are visible in the current chain.
                                    if (ctx_.lookupBinding(ptr->name) != INVALID_SLOT_ID)
                                        extra_corr_vars.push_back(ptr->name);
                                } else if constexpr (std::is_same_v<E, cypher::BinaryOp>) {
                                    collect(ptr->left);
                                    collect(ptr->right);
                                } else if constexpr (std::is_same_v<E, cypher::UnaryOp>) {
                                    collect(ptr->operand);
                                } else if constexpr (std::is_same_v<E, cypher::FunctionCall>) {
                                    for (auto& a : ptr->args)
                                        collect(a);
                                } else if constexpr (std::is_same_v<E, cypher::PropertyAccess>) {
                                    collect(ptr->object);
                                } else if constexpr (std::is_same_v<E, cypher::ExistsExpr>) {
                                    if (ptr->where_pred)
                                        collect(*ptr->where_pred);
                                    // Walk patterns (bare form) and full_query clauses
                                    // for nested EXISTS where variables are in MATCH.
                                    for (auto& pp : ptr->patterns) {
                                        if (pp.element.node.variable)
                                            extra_corr_vars.push_back(*pp.element.node.variable);
                                        for (auto& [rp, np] : pp.element.chain) {
                                            if (rp.variable)
                                                extra_corr_vars.push_back(*rp.variable);
                                            if (np.variable)
                                                extra_corr_vars.push_back(*np.variable);
                                        }
                                    }
                                    if (ptr->full_query) {
                                        for (auto& clause : ptr->full_query->clauses) {
                                            if (auto* mc = std::get_if<std::unique_ptr<cypher::MatchClause>>(&clause)) {
                                                for (auto& pp : (*mc)->patterns) {
                                                    if (pp.element.node.variable)
                                                        extra_corr_vars.push_back(*pp.element.node.variable);
                                                    for (auto& [rp, np] : pp.element.chain) {
                                                        if (rp.variable)
                                                            extra_corr_vars.push_back(*rp.variable);
                                                        if (np.variable)
                                                            extra_corr_vars.push_back(*np.variable);
                                                    }
                                                }
                                                // Also walk the MATCH clause's WHERE for
                                                // pattern predicates that reference grandparent
                                                // variables (e.g. MATCH (l) WHERE
                                                // (l)<-[:R]-(n)-[:R]->(m)).
                                                if ((*mc)->where_pred)
                                                    collect(*(*mc)->where_pred);
                                            }
                                        }
                                    }
                                }
                            },
                            expr);
                    };
                    collect(*full_query_where);
                }
            } else if (found_match) {
                if (std::holds_alternative<std::unique_ptr<cypher::WithClause>>(clause)) {
                    full_query_with = std::get<std::unique_ptr<cypher::WithClause>>(clause).get();
                } else if (std::holds_alternative<std::unique_ptr<cypher::ReturnClause>>(clause)) {
                    // RETURN is fine — just check existence of rows.
                } else if (std::holds_alternative<std::unique_ptr<cypher::SetClause>>(clause)) {
                    error("InvalidClauseComposition: SET is not allowed in EXISTS subquery");
                    return std::nullopt;
                } else if (std::holds_alternative<std::unique_ptr<cypher::CreateClause>>(clause)) {
                    error("InvalidClauseComposition: CREATE is not allowed in EXISTS subquery");
                    return std::nullopt;
                } else if (std::holds_alternative<std::unique_ptr<cypher::DeleteClause>>(clause)) {
                    error("InvalidClauseComposition: DELETE is not allowed in EXISTS subquery");
                    return std::nullopt;
                } else if (std::holds_alternative<std::unique_ptr<cypher::RemoveClause>>(clause)) {
                    error("InvalidClauseComposition: REMOVE is not allowed in EXISTS subquery");
                    return std::nullopt;
                } else if (std::holds_alternative<std::unique_ptr<cypher::MergeClause>>(clause)) {
                    error("InvalidClauseComposition: MERGE is not allowed in EXISTS subquery");
                    return std::nullopt;
                } else if (std::holds_alternative<std::unique_ptr<cypher::MatchClause>>(clause)) {
                    // Additional MATCH after the first one — not yet supported.
                    error("Multiple MATCH clauses in EXISTS subquery are not yet supported");
                    return std::nullopt;
                }
            }
        }
    }
    const auto& exp_patterns = is_full_query ? full_query_patterns : exists.patterns;
    const auto& where_pred = is_full_query ? full_query_where : exists.where_pred;
    if (exp_patterns.empty()) {
        error("EXISTS subquery has no patterns");
        return std::nullopt;
    }

    // Determine correlation before saving context.
    const auto& first_node = exp_patterns[0].element.node;
    std::string start_var_name;
    if (first_node.variable.has_value()) {
        start_var_name = *first_node.variable;
    } else {
        start_var_name = "__anon_exists_start_" + std::to_string(nextAnonId());
    }

    // Save outer binding context before correlation check so saved_ctx
    // is available to look up variables registered in the parent scope
    // (needed by nested EXISTS with extra_corr_vars).
    auto saved_ctx = ctx_.save();

    bool is_correlated = false;
    ColumnInfo saved_outer_info;
    SlotId outer_slot = INVALID_SLOT_ID;
    if (auto* outer_col = ctx_.lookup(start_var_name)) {
        is_correlated = true;
        outer_slot = outer_col->slot_id;
        saved_outer_info = *outer_col;
    } else {
        // Check parent scope for nested EXISTS support.
        auto saved_it = saved_ctx.symbols.find(start_var_name);
        if (saved_it != saved_ctx.symbols.end()) {
            is_correlated = true;
            outer_slot = saved_it->second.slot_id;
            saved_outer_info = saved_it->second;
        } else {
            SlotId sid = ctx_.lookupBinding(start_var_name);
            if (sid != INVALID_SLOT_ID) {
                is_correlated = true;
                outer_slot = sid;
                saved_outer_info.name = start_var_name;
                saved_outer_info.type = BoundType::Vertex();
                saved_outer_info.slot_id = sid;
            }
        }
    }

    // Validate: all named variables in the pattern must exist in the outer
    // scope. Bare patterns like (n)-[r]->(a) where `a` or `r` are new should
    // raise UndefinedVariable (Pattern1 [10]).
    // Also, a bare node without a chain (e.g. (n)) is not a valid pattern
    // predicate — raise InvalidArgumentType (Pattern1 [11]).
    //
    // This strictness applies only to *bare* pattern predicates — explicit
    // `EXISTS { ... }` subqueries may introduce fresh local variables.
    if (exists.is_bare_predicate) {
        for (const auto& pp : exp_patterns) {
            if (pp.element.chain.empty()) {
                error("InvalidArgumentType: bare node pattern is not a valid predicate");
                return std::nullopt;
            }
            auto checkVar = [&](const std::optional<std::string>& var) {
                if (var.has_value() && !saved_ctx.symbols.count(*var) && ctx_.lookupBinding(*var) == INVALID_SLOT_ID) {
                    error("UndefinedVariable: variable '" + *var + "' not defined in pattern predicate");
                    return false;
                }
                return true;
            };
            if (!checkVar(pp.element.node.variable))
                return std::nullopt;
            for (const auto& [rel_pat, node_pat] : pp.element.chain) {
                if (!checkVar(rel_pat.variable))
                    return std::nullopt;
                if (!checkVar(node_pat.variable))
                    return std::nullopt;
            }
        }
    }

    // Reset to independent sub-scope
    ctx_.beginSubScope();

    // Parallel to `correlation`: the sub-scope variable name for each correlated
    // column. Carrying the name makes the CorrelatedSource construction
    // deterministic — the old code searched ctx_.symbols for a name whose slot
    // matched, and several names can sit on one slot (an alias chain), so the
    // chosen column depended on unordered_map iteration order.
    std::vector<std::string> correlation_names;

    // Explicit outer correlations from the caller (e.g. a reduce loop variable
    // referenced only from a pattern-comprehension WHERE). The generic EXISTS
    // path currently only collects these for full subqueries; a pattern
    // comprehension needs them for the current UNWIND element, so register
    // them here with their real (non-vertex) types.
    for (const auto& name : preset_corr_vars) {
        if (ctx_.lookup(name))
            continue;
        auto it = saved_ctx.symbols.find(name);
        if (it == saved_ctx.symbols.end())
            continue;
        ColumnInfo ci = it->second;
        ci.column_index = nextColumnIndex();
        ci.slot_id = it->second.slot_id;
        ctx_.symbols[name] = ci;
        bool dup = false;
        for (const auto& [outer, sub] : correlation) {
            if (outer == ci.slot_id) {
                dup = true;
                break;
            }
        }
        if (!dup) {
            correlation.emplace_back(ci.slot_id, ci.slot_id);
            correlation_names.push_back(name);
        }
    }

    // Register the start variable in sub-scope.
    uint32_t sub_idx;
    SlotId sub_slot = INVALID_SLOT_ID;
    if (is_correlated) {
        ColumnInfo sub_info = saved_outer_info;
        sub_info.column_index = nextColumnIndex();
        // Reuse the outer variable's slot_id rather than allocating a new one:
        // allocateNamedSlot would allocate a fresh slot for start_var_name
        // and break the left side's makeSlotLayout, which still needs the
        // original slot to find the column in the left TupleSlotLayout.
        sub_idx = sub_info.column_index;
        sub_slot = sub_info.slot_id;
        ctx_.symbols[start_var_name] = sub_info;
        correlation.emplace_back(outer_slot, sub_slot);
        correlation_names.push_back(start_var_name);
    } else {
        sub_idx = nextColumnIndex();
        ctx_.symbols[start_var_name] = makeColumnInfo(start_var_name, BoundType::Vertex());
    }

    // Correlated chain endpoints: `(n)-[]->(m)` where `m` is already bound in
    // the outer scope. The endpoint is bound straight to its destination column
    // (no fresh `__exists_dst_N` + post-Expand `id(dst) == id(saved)` filter,
    // which the optimizer then had to fold away). Because the column is
    // correlated, the SemiJoin injects the outer value into the sub-plan and the
    // Expand seeks that destination directly (dst=bound). Consumers of the chain
    // variable (the sub-plan WHERE, a second pattern leg) bind to the same
    // column, so no reference-count guard is needed either.
    struct SavedCorr {
        std::string orig_var;  // user-facing chain var (e.g. "m")
        std::string saved_var; // bound destination column (e.g. "__exists_saved_1")
    };
    std::vector<SavedCorr> saved_chain_corrs;

    // The destination column needs a fresh name: the outer variable's name is
    // already bound in this sub-scope (to the correlated start/extra column),
    // so reusing it would resolve the Expand's destination to a different
    // column than the injected value — two columns under one name, which
    // makeSlotLayout collapses onto a single slot.
    //
    // Names for the bound endpoint must be unique across the whole statement,
    // not just within this call. Two sub-plans bound in the same statement (say a
    // `NOT <pattern predicate>` in the WHERE and a pattern comprehension beside it)
    // used to both produce `__exists_saved_1`, and because both were registered in
    // ctx_.symbols the later sub-plan resolved against the earlier one's binding: the
    // comprehension then read the wrong value for its endpoint, silently dropped the
    // constraint, and counted every element (0 instead of 1 on the fixture above, and
    // complex-10's inflated commonPostCount on sf0.1). Deriving the suffix from the
    // binder-wide counter keeps each sub-plan's bindings its own.
    for (const auto& pp : exp_patterns) {
        for (auto& [rel_pat, node_pat] : pp.element.chain) {
            if (!node_pat.variable.has_value())
                continue;
            const auto& chain_var = *node_pat.variable;
            if (chain_var == start_var_name)
                continue;
            auto it = saved_ctx.symbols.find(chain_var);
            if (it == saved_ctx.symbols.end())
                continue;

            const auto& chain_outer = it->second;

            const uint32_t unique = nextAnonId();
            std::string saved_var = "__exists_saved_" + std::to_string(unique);
            uint32_t saved_col = nextColumnIndex();
            SlotId saved_slot = allocateNamedSlot(saved_var);
            ColumnInfo saved_info;
            saved_info.name = saved_var;
            saved_info.type = chain_outer.type;
            saved_info.column_index = saved_col;
            saved_info.slot_id = saved_slot;
            saved_info.source_labels = chain_outer.source_labels;
            ctx_.symbols[saved_var] = saved_info;
            // Correlated: the SemiJoin injects the outer endpoint value here.
            correlation.emplace_back(chain_outer.slot_id, saved_slot);
            correlation_names.push_back(saved_var);

            saved_chain_corrs.push_back({chain_var, saved_var});
        }
    }

    // Register extra grandparent-scope variables for nested EXISTS support.
    // These need to be in the correlation BEFORE source_op is created so the
    // CorrelatedSource includes them in its output schema.
    for (const auto& var_name : extra_corr_vars) {
        SlotId var_slot = ctx_.lookupBinding(var_name);
        if (var_slot == INVALID_SLOT_ID)
            continue;
        // Skip variables already in the current scope (e.g. start var).
        if (ctx_.lookup(var_name))
            continue;
        // Use the slot from saved_ctx (caller scope) as the correlation
        // left_slot. saved_ctx was captured before beginSubScope and holds
        // the caller's symbol table, which is what the SemiJoin left layout
        // will contain. lookupBinding resolves the nearest visible binding, which
        // is wrong for nested EXISTS (where the caller scope has a
        // different slot from the outermost scope).
        SlotId left_slot;
        auto saved_it = saved_ctx.symbols.find(var_name);
        if (saved_it != saved_ctx.symbols.end())
            left_slot = saved_it->second.slot_id;
        else
            left_slot = var_slot;
        bool dup = (is_correlated && outer_slot == left_slot);
        for (const auto& [os, _] : correlation)
            if (os == left_slot) {
                dup = true;
                break;
            }
        if (dup)
            continue;
        // Reuse the caller scope's slot rather than allocating a fresh one.
        // Using the same slot for this variable name across all scopes keeps
        // var_slots / PE plans / PropertyRef replay consistent (§extra_corr_slot).
        SlotId sub_slot = left_slot;
        ColumnInfo ci;
        ci.name = var_name;
        // Keep the correlated variable's real type (LIST / EDGE / VERTEX / ...).
        // Hardcoding Vertex() made downstream Unwind/Expand read a list or edge
        // column as a vertex.
        ci.type = saved_it != saved_ctx.symbols.end() ? BoundType::clone(saved_it->second.type) : BoundType::Vertex();
        ci.column_index = nextColumnIndex();
        ci.slot_id = sub_slot;
        ctx_.symbols[var_name] = ci;
        correlation.emplace_back(left_slot, sub_slot);
        correlation_names.push_back(var_name);
    }

    // Resolve start-node labels for a non-correlated anchor. The generic
    // EXISTS/PatternComprehension path used to emit a plain BoundScanOp here;
    // bindMatch then saw the variable as already bound and only added a
    // post-scan label filter, leaving an AllNodeScan for e.g. (a:Person).
    auto makeStartScan = [&]() -> BoundLogicalOperator {
        std::vector<LabelId> start_labels;
        for (const auto& label_name : first_node.labels) {
            LabelId lid = catalog_.labelNameToId(label_name);
            if (lid != INVALID_LABEL_ID)
                start_labels.push_back(lid);
        }
        if (!start_labels.empty() || !first_node.labels.empty()) {
            BoundLabelScanOp scan;
            scan.variable = start_var_name;
            scan.column_index = sub_idx;
            if (const auto* info = ctx_.lookup(start_var_name))
                scan.slot_id = info->slot_id;
            scan.label_ids = std::move(start_labels);
            scan.label_names = first_node.labels;
            return BoundLogicalOperator(scan);
        }
        BoundScanOp scan;
        scan.variable = start_var_name;
        scan.column_index = sub_idx;
        if (const auto* info = ctx_.lookup(start_var_name))
            scan.slot_id = info->slot_id;
        return BoundLogicalOperator(scan);
    };

    // Create the source leaf operator
    BoundLogicalOperator source_op;
    if (is_correlated || !correlation.empty() || !extra_corr_var.empty()) {
        BoundCorrelatedSourceOp source;
        for (size_t i = 0; i < correlation.size(); ++i) {
            const SlotId sub_slot = correlation[i].second;
            // The name is carried alongside the correlation entry; searching
            // ctx_.symbols for a slot match could pick another name that shares
            // the slot (alias chain) in unordered_map order.
            const std::string& name = i < correlation_names.size() ? correlation_names[i] : start_var_name;
            const auto* info = ctx_.lookup(name);
            if (info == nullptr)
                continue;
            source.variables.push_back(name);
            BoundType topo = BoundType::clone(info->type);
            BoundTypeKind tk = topologyCounterpart(info->type.kind);
            if (tk != info->type.kind)
                topo.kind = tk;
            source.types.push_back(std::move(topo));
            source.column_indices.push_back(info->column_index);
            source.slot_ids.push_back(sub_slot);
        }
        if (!extra_corr_var.empty()) {
            // Internal batch key used by PatternComprehensionApply; it is not
            // a user variable and has no outer column (column index 0 is a
            // placeholder for LogProp).
            source.variables.push_back(extra_corr_var);
            source.types.push_back(BoundType::Int64());
            source.column_indices.push_back(0);
            source.slot_ids.push_back(extra_corr_slot);
        }
        if (!is_correlated) {
            // Nested EXISTS: start var not correlated, but extra vars are.
            // CrossJoin CorrelatedSource(extras) + Scan(start_var).
            auto start_scan = makeStartScan();
            auto join = std::make_unique<BoundBinaryJoinOp>();
            join->join_type = JoinType::Cross;
            join->left = std::move(source);
            join->right = std::move(start_scan);
            source_op = BoundLogicalOperator(std::move(join));
            // start_var's column_index shifted by number of extra correlation cols.
            size_t extra_cols = correlation.size() + (extra_corr_var.empty() ? 0 : 1);
            if (auto* col = ctx_.lookup(start_var_name))
                const_cast<ColumnInfo*>(col)->column_index += static_cast<uint32_t>(extra_cols);
        } else {
            source_op = std::move(source);
        }
    } else {
        source_op = makeStartScan();
    }

    std::optional<BoundLogicalOperator> sub_plan;

    {
        // Construct synthetic MatchClause from patterns.
        // Deep-clone the EXISTS patterns into a synthetic MatchClause.
        // (Expression contains unique_ptr and cannot be trivially copied.)
        // For correlated chain nodes, the dst variable is rewritten to the bound
        // destination (saved_var) so Expand's dst reuses that column: the Expand
        // seeks the correlated endpoint instead of expanding the whole
        // neighbourhood and filtering it afterwards.
        std::unordered_map<std::string, std::string> chain_var_rewrite;
        for (const auto& sc : saved_chain_corrs)
            chain_var_rewrite[sc.orig_var] = sc.saved_var;

        cypher::MatchClause synthetic_match;
        synthetic_match.patterns.reserve(exp_patterns.size());
        for (const auto& pp : exp_patterns) {
            cypher::PatternPart cloned_pp;
            cloned_pp.variable = pp.variable;
            cloned_pp.element.node.variable =
                pp.element.node.variable.has_value() ? pp.element.node.variable : std::make_optional(start_var_name);
            cloned_pp.element.node.labels = pp.element.node.labels;
            if (pp.element.node.properties) {
                cloned_pp.element.node.properties = cypher::PropertiesMap{};
                for (const auto& [name, expr] : pp.element.node.properties->entries) {
                    cloned_pp.element.node.properties->entries.emplace_back(name, cloneExpression(expr));
                }
            }
            for (const auto& [rel_pat, node_pat] : pp.element.chain) {
                cypher::RelationshipPattern cloned_rel;
                cloned_rel.variable = rel_pat.variable;
                cloned_rel.rel_types = rel_pat.rel_types;
                cloned_rel.direction = rel_pat.direction;
                if (rel_pat.range) {
                    cloned_rel.range = {cloneExpression(rel_pat.range->first), cloneExpression(rel_pat.range->second)};
                }
                if (rel_pat.properties) {
                    cloned_rel.properties = cypher::PropertiesMap{};
                    for (const auto& [name, expr] : rel_pat.properties->entries) {
                        cloned_rel.properties->entries.emplace_back(name, cloneExpression(expr));
                    }
                }
                cypher::NodePattern cloned_node;
                if (node_pat.variable.has_value()) {
                    auto rw = chain_var_rewrite.find(*node_pat.variable);
                    if (rw != chain_var_rewrite.end())
                        cloned_node.variable = rw->second;
                    else
                        cloned_node.variable = node_pat.variable;
                }
                cloned_node.labels = node_pat.labels;
                if (node_pat.properties) {
                    cloned_node.properties = cypher::PropertiesMap{};
                    for (const auto& [name, expr] : node_pat.properties->entries) {
                        cloned_node.properties->entries.emplace_back(name, cloneExpression(expr));
                    }
                }
                cloned_pp.element.chain.emplace_back(std::move(cloned_rel), std::move(cloned_node));
            }
            synthetic_match.patterns.push_back(std::move(cloned_pp));
        }
        // Clone an expression, rewriting chain variable names to their bound
        // destination column names (e.g. m → __exists_saved_1) so the WHERE
        // clause reads the same column the Expand seeks.
        std::function<cypher::Expression(const cypher::Expression&)> cloneAndRewriteExpr;
        cloneAndRewriteExpr = [&](const cypher::Expression& expr) -> cypher::Expression {
            return std::visit(
                [&](const auto& ptr) -> cypher::Expression {
                    using T = std::decay_t<decltype(ptr)>;
                    using Elem = typename T::element_type;
                    if constexpr (std::is_same_v<Elem, cypher::Variable>) {
                        auto rw = chain_var_rewrite.find(ptr->name);
                        if (rw != chain_var_rewrite.end()) {
                            auto v = std::make_unique<cypher::Variable>();
                            v->name = rw->second;
                            return v;
                        }
                        return std::make_unique<cypher::Variable>(*ptr);
                    } else if constexpr (std::is_same_v<Elem, cypher::PropertyAccess>) {
                        auto c = std::make_unique<cypher::PropertyAccess>();
                        c->object = cloneAndRewriteExpr(ptr->object);
                        c->property = ptr->property;
                        return c;
                    } else if constexpr (std::is_same_v<Elem, cypher::BinaryOp>) {
                        auto c = std::make_unique<cypher::BinaryOp>();
                        c->op = ptr->op;
                        c->left = cloneAndRewriteExpr(ptr->left);
                        c->right = cloneAndRewriteExpr(ptr->right);
                        return c;
                    } else if constexpr (std::is_same_v<Elem, cypher::UnaryOp>) {
                        auto c = std::make_unique<cypher::UnaryOp>();
                        c->op = ptr->op;
                        c->operand = cloneAndRewriteExpr(ptr->operand);
                        return c;
                    } else if constexpr (std::is_same_v<Elem, cypher::FunctionCall>) {
                        auto c = std::make_unique<cypher::FunctionCall>();
                        c->name = ptr->name;
                        c->distinct = ptr->distinct;
                        for (const auto& a : ptr->args)
                            c->args.push_back(cloneAndRewriteExpr(a));
                        return c;
                    } else if constexpr (std::is_same_v<Elem, cypher::LabelCastExpr>) {
                        auto c = std::make_unique<cypher::LabelCastExpr>();
                        c->object = cloneAndRewriteExpr(ptr->object);
                        c->label = ptr->label;
                        return c;
                    }
                    // For everything else, use plain cloneExpression
                    return cloneExpression(expr);
                },
                expr);
        };

        if (is_full_query && full_query_where) {
            synthetic_match.where_pred = std::move(full_query_where);
        } else if (!is_full_query && where_pred) {
            synthetic_match.where_pred = cloneAndRewriteExpr(*where_pred);
        }

        sub_plan = bindMatch(synthetic_match, std::move(source_op), false);
    }
    if (!sub_plan)
        return std::nullopt;

    // For full EXISTS with WITH clause: bind the WITH on top of the sub-plan.
    // WITH may contain aggregation (e.g. count(*)) and a WHERE filter.
    if (full_query_with) {
        auto with_op = bindWith(*full_query_with, std::move(*sub_plan));
        if (!with_op)
            return std::nullopt;
        sub_plan = std::move(*with_op);
    }

    // No endpoint equality filter: the correlated endpoint was bound directly
    // above (chain variable -> saved_var), so the Expand below already carries
    // dst=saved_var and only emits rows whose neighbour is that value. The
    // optimizer annotates the resulting dst-bound Expand with the probe
    // strategy (see AnnotateCorrelatedEndpointProbe); it does not fold a filter.

    if (!is_correlated && where_pred) {
        auto ap = anchorPred(*where_pred, start_var_name);
        if (ap) {
            auto be = bindExpression(std::move(*ap));
            if (be) {
                BoundFilterOp f;
                f.predicate = std::move(*be);
                f.child = std::move(*sub_plan);
                sub_plan = std::make_unique<BoundFilterOp>(std::move(f));
            }
        }
    }

    // Restore outer binding context
    ctx_.restore(saved_ctx);

    return sub_plan;
}

std::optional<BoundLogicalOperator> Binder::bindExistsAsSemiJoin(const cypher::ExistsExpr& exists,
                                                                 BoundLogicalOperator child, bool anti) {
    std::vector<std::pair<uint32_t, uint32_t>> correlation;
    auto sub_plan = bindExistsSubPlan(exists, correlation);
    if (!sub_plan)
        return std::nullopt;

    auto semi_join = std::make_unique<BoundSemiJoinOp>();
    semi_join->left = std::move(child);
    semi_join->right = std::move(*sub_plan);
    semi_join->correlation = std::move(correlation);
    semi_join->anti = anti;
    return semi_join;
}

std::optional<BoundLogicalOperator>
Binder::bindExistsOrAsSemiJoin(const std::vector<std::pair<const cypher::ExistsExpr*, bool>>& terms,
                               BoundLogicalOperator child) {
    if (terms.empty()) {
        error("EXISTS disjunction has no terms");
        return std::nullopt;
    }

    auto saved = ctx_.save();

    // Collect the outer variables the disjunction correlates on. Bare-pattern
    // terms are walked precisely; full-subquery terms fall back to the whole
    // current scope (they may reference any in-scope variable).
    bool any_full_query = false;
    for (const auto& [ex, _] : terms)
        if (ex->full_query)
            any_full_query = true;

    std::vector<std::string> outer_names;
    if (any_full_query) {
        for (const auto& [name, _] : saved.symbols)
            outer_names.push_back(name);
    } else {
        std::function<void(const cypher::Expression&)> collectExprVars;
        collectExprVars = [&](const cypher::Expression& expr) { collectExpressionVariableNames(expr, outer_names); };
        auto collectPatternVars = [&](const cypher::PatternPart& pp) {
            if (pp.element.node.variable)
                outer_names.push_back(*pp.element.node.variable);
            for (const auto& [rel_pat, node_pat] : pp.element.chain) {
                if (rel_pat.variable)
                    outer_names.push_back(*rel_pat.variable);
                if (node_pat.variable)
                    outer_names.push_back(*node_pat.variable);
            }
        };
        for (const auto& [ex, _] : terms) {
            for (const auto& pp : ex->patterns)
                collectPatternVars(pp);
            if (ex->where_pred)
                collectExprVars(*ex->where_pred);
        }
    }

    // Deduplicate while preserving first-seen order.
    std::vector<std::string> unique_names;
    for (const auto& name : outer_names) {
        if (std::find(unique_names.begin(), unique_names.end(), name) == unique_names.end())
            unique_names.push_back(name);
    }

    // Build a correlated source for the disjunction's right sub-plan. It keeps
    // the outer slot ids so the final AntiSemiJoin resolves left columns by
    // slot, exactly like a normal EXISTS sub-plan.
    ctx_.beginSubScope();
    BoundCorrelatedSourceOp source;
    std::vector<std::pair<SlotId, SlotId>> correlation;
    uint32_t col = 0;
    for (const auto& name : unique_names) {
        auto saved_it = saved.symbols.find(name);
        if (saved_it == saved.symbols.end())
            continue;

        ColumnInfo ci = saved_it->second;
        ci.column_index = col++;
        ci.slot_id = saved_it->second.slot_id;
        ctx_.symbols[name] = ci;

        source.variables.push_back(name);
        BoundType topo = BoundType::clone(ci.type);
        BoundTypeKind tk = topologyCounterpart(ci.type.kind);
        if (tk != ci.type.kind)
            topo.kind = tk;
        source.types.push_back(std::move(topo));
        source.column_indices.push_back(ci.column_index);
        source.slot_ids.push_back(ci.slot_id);
        correlation.emplace_back(ci.slot_id, ci.slot_id);
    }
    if (correlation.empty()) {
        ctx_.restore(saved);
        error("EXISTS disjunction without outer correlation is not supported");
        return std::nullopt;
    }

    // right_sub = rows where every term is false:
    //   T=E      → AntiSemiJoin(E)   (drop source rows where E matches)
    //   T=NOT E  → SemiJoin(E)       (drop source rows where E does not match)
    BoundLogicalOperator right_sub = std::move(source);
    for (const auto& [ex, anti] : terms) {
        auto sj = bindExistsAsSemiJoin(*ex, std::move(right_sub), !anti);
        if (!sj) {
            ctx_.restore(saved);
            return std::nullopt;
        }
        right_sub = std::move(*sj);
    }

    ctx_.restore(saved);

    // Keep an outer row only when the right sub-plan produced no row, i.e. at
    // least one EXISTS term was true.
    auto outer = std::make_unique<BoundSemiJoinOp>();
    outer->left = std::move(child);
    outer->right = std::move(right_sub);
    outer->correlation = std::move(correlation);
    outer->anti = true;
    return outer;
}

// ==================== Pattern Comprehension Binding ====================

namespace {

/// Resolve a Variable/property/Literal from a PatternComprehension projection
/// AST into a BoundExpression. Since the sub-plan scope was already restored
/// by bindExistsSubPlan, we use ctx_.lookupBinding (scope chain) for slot_id
/// lookup and a map of sub-plan variable names → BoundType collected from
/// the pattern definition.
BoundExpression bindSimpleProjectionExpr(Binder& binder, const cypher::Expression& proj_ast,
                                         const cypher::PatternComprehension& pc) {
    // Build a map of sub-plan variable → BoundType from the pattern definition.
    // These are the names/names that bindExistsSubPlan registers in the sub-scope.
    std::unordered_map<std::string, BoundType> sub_var_types;
    if (pc.patterns.empty())
        return BoundExpression(BoundLiteral(int64_t(1)));

    const auto& pp = pc.patterns[0];
    // Path variable from PatternComprehension (e.g. `p` in `[p=(n)-->() | p]`)
    if (pc.variable.has_value())
        sub_var_types[*pc.variable] = BoundType::Path();
    // Also check PatternPart variable for shared AST patterns
    if (pp.variable.has_value())
        sub_var_types[*pp.variable] = BoundType::Path();
    // Chain node and edge variables (non-correlated ones keep their names)
    if (!pp.element.chain.empty()) {
        for (const auto& [rel_pat, node_pat] : pp.element.chain) {
            if (rel_pat.variable.has_value())
                sub_var_types[*rel_pat.variable] = BoundType::Edge();
            if (node_pat.variable.has_value())
                sub_var_types[*node_pat.variable] = BoundType::Vertex();
        }
    } else if (pp.element.node.variable.has_value()) {
        sub_var_types[*pp.element.node.variable] = BoundType::Vertex();
    }

    // Variable
    if (auto* var = std::get_if<std::unique_ptr<cypher::Variable>>(&proj_ast)) {
        const auto& name = (*var)->name;
        auto type_it = sub_var_types.find(name);
        SlotId sid = binder.ctx().lookupLatestBinding(name);
        if (type_it != sub_var_types.end() && sid != INVALID_SLOT_ID) {
            BoundType topo = BoundType::clone(type_it->second);
            BoundTypeKind tk = topologyCounterpart(topo.kind);
            if (tk != topo.kind)
                topo.kind = tk;
            return BoundExpression(BoundColumnRef(0, topo, name, sid));
        }
    }
    // Literal
    else if (auto* lit = std::get_if<std::unique_ptr<cypher::Literal>>(&proj_ast)) {
        const auto& v = (*lit)->value;
        if (std::holds_alternative<bool>(v))
            return BoundExpression(BoundLiteral(std::get<bool>(v)));
        if (std::holds_alternative<int64_t>(v))
            return BoundExpression(BoundLiteral(std::get<int64_t>(v)));
        if (std::holds_alternative<double>(v))
            return BoundExpression(BoundLiteral(std::get<double>(v)));
        if (std::holds_alternative<std::string>(v))
            return BoundExpression(BoundLiteral(std::get<std::string>(v)));
    }
    // PropertyAccess: e.g. b.name → look up b's slot, create BoundPropertyRef
    // with catalog-resolved candidates so the evaluator can find the property
    // and applyProjectionPushdown wires Expand to materialize the value.
    else if (auto* pr = std::get_if<std::unique_ptr<cypher::PropertyAccess>>(&proj_ast)) {
        auto obj_var = std::get_if<std::unique_ptr<cypher::Variable>>(&(*pr)->object);
        if (obj_var) {
            const auto& name = (*obj_var)->name;
            auto type_it = sub_var_types.find(name);
            SlotId sid = binder.ctx().lookupLatestBinding(name);
            if (type_it != sub_var_types.end() && sid != INVALID_SLOT_ID) {
                const auto& pname = (*pr)->property;
                auto prop_ref = std::make_unique<BoundPropertyRef>();
                prop_ref->property_name = pname;
                prop_ref->object = BoundExpression(BoundColumnRef(0, type_it->second, name, sid));

                if (type_it->second.kind == BoundTypeKind::VERTEX) {
                    // Resolve candidates across all labels so the evaluator
                    // knows which (label_id, prop_id) pairs to read. Also
                    // push property requirements so applyProjectionPushdown
                    // wires the Expand to materialize the destination.
                    LabelIdSet all_labels;
                    for (const auto& [lid, ldef] : binder.catalog().allLabels())
                        all_labels.insert(lid);
                    auto candidates = binder.catalog().lookupPropertyAcrossLabels(all_labels, pname);
                    BoundType merged = BoundType::Null();
                    for (auto& [lid, pd] : candidates) {
                        BoundPropertyRef::ResolvedProperty rp;
                        rp.label_id = lid;
                        rp.prop_id = pd->id;
                        rp.type = binder.propertyTypeToBoundType(pd->type);
                        merged = BoundType::merge(merged, rp.type);
                        prop_ref->candidates.push_back(rp);
                    }
                    prop_ref->result_type = candidates.empty() ? BoundType::Any() : merged;
                } else if (type_it->second.kind == BoundTypeKind::EDGE) {
                    // Edge property: resolve candidates across all edge labels.
                    // EdgeVariableRef is rare here; we set candidates so the
                    // evaluator's edge-property path can find the property.
                    BoundType merged = BoundType::Null();
                    for (const auto& [elid, eldef] : binder.catalog().allEdgeLabels()) {
                        for (const auto& pd : eldef.properties) {
                            if (pd.name == pname) {
                                BoundPropertyRef::ResolvedProperty rp;
                                rp.label_id = static_cast<LabelId>(elid);
                                rp.prop_id = pd.id;
                                rp.type = binder.propertyTypeToBoundType(pd.type);
                                merged = BoundType::merge(merged, rp.type);
                                prop_ref->candidates.push_back(rp);
                            }
                        }
                    }
                    prop_ref->result_type = prop_ref->candidates.empty() ? BoundType::Any() : merged;
                } else {
                    prop_ref->result_type = BoundType::Any();
                }
                return BoundExpression(std::move(prop_ref));
            }
        }
    }

    // Fallback: literal 1 (works for size([... | 1]) and similar)
    return BoundExpression(BoundLiteral(int64_t(1)));
}

} // namespace

// ==================== Pattern Comprehension Binding ====================

std::optional<BoundLogicalOperator>
Binder::bindPatternComprehension(const cypher::PatternComprehension& pc, BoundLogicalOperator child,
                                 std::vector<BoundPatternComprehensionApplyOp::Correlation>& correlation,
                                 SlotId& out_slot, std::string& out_name, BoundType& out_element_type,
                                 const std::vector<std::string>& preset_corr_vars) {
    // Reuse bindExistsSubPlan by synthesising an ExistsExpr wrapper. Pattern
    // binding, sub-scope management, and correlated-source wiring are
    // identical; we then append Project + Aggregate(collect) to collapse the
    // sub-plan into a single-row single-list result.
    if (pc.patterns.empty()) {
        error("PatternComprehension: empty pattern");
        return std::nullopt;
    }

    cypher::ExistsExpr synthetic;
    synthetic.is_bare_predicate = false;
    synthetic.patterns.reserve(pc.patterns.size());
    for (const auto& pp : pc.patterns) {
        cypher::PatternPart cloned_pp;
        // Propagate the path variable from pc.variable (PatternComprehension
        // level, e.g. `[p=(n)-->() | p]` stores `p` here), falling back to
        // pp.variable (PatternPart level, for shared AST patterns).
        cloned_pp.variable = pc.variable.has_value() ? pc.variable : pp.variable;
        cloned_pp.element.node.variable = pp.element.node.variable;
        cloned_pp.element.node.labels = pp.element.node.labels;
        if (pp.element.node.properties) {
            cloned_pp.element.node.properties = cypher::PropertiesMap{};
            for (const auto& [k, v] : pp.element.node.properties->entries)
                cloned_pp.element.node.properties->entries.emplace_back(k, cloneExpression(v));
        }
        for (const auto& [rel_pat, node_pat] : pp.element.chain) {
            cypher::RelationshipPattern cloned_rel;
            cloned_rel.variable = rel_pat.variable;
            cloned_rel.rel_types = rel_pat.rel_types;
            cloned_rel.direction = rel_pat.direction;
            if (rel_pat.range) {
                cloned_rel.range =
                    std::make_pair(cloneExpression(rel_pat.range->first), cloneExpression(rel_pat.range->second));
            }
            if (rel_pat.properties) {
                cloned_rel.properties = cypher::PropertiesMap{};
                for (const auto& [k, v] : rel_pat.properties->entries)
                    cloned_rel.properties->entries.emplace_back(k, cloneExpression(v));
            }
            cypher::NodePattern cloned_node;
            cloned_node.variable = node_pat.variable;
            cloned_node.labels = node_pat.labels;
            if (node_pat.properties) {
                cloned_node.properties = cypher::PropertiesMap{};
                for (const auto& [k, v] : node_pat.properties->entries)
                    cloned_node.properties->entries.emplace_back(k, cloneExpression(v));
            }
            cloned_pp.element.chain.emplace_back(std::move(cloned_rel), std::move(cloned_node));
        }
        synthetic.patterns.push_back(std::move(cloned_pp));
    }
    if (pc.where_pred)
        synthetic.where_pred = cloneExpression(*pc.where_pred);

    std::vector<std::pair<uint32_t, uint32_t>> exists_corr;
    const std::string batch_var = "__pc_batch_" + std::to_string(nextAnonId());
    const SlotId batch_slot = allocateNamedSlot(batch_var);
    const bool saved_correlated = ctx_.in_correlated_subplan;
    ctx_.in_correlated_subplan = true;
    auto sub_plan = bindExistsSubPlan(synthetic, exists_corr, preset_corr_vars, batch_var, batch_slot);
    ctx_.in_correlated_subplan = saved_correlated;
    if (!sub_plan)
        return std::nullopt;
    for (const auto& [l, r] : exists_corr) {
        BoundPatternComprehensionApplyOp::Correlation corr;
        corr.left_slot = static_cast<SlotId>(l);
        corr.right_slot = static_cast<SlotId>(r);
        for (const auto& [name, info] : ctx_.symbols) {
            if (info.slot_id == corr.left_slot) {
                corr.left_column = info.column_index;
                corr.left_var = name;
                break;
            }
        }
        correlation.push_back(std::move(corr));
    }

    // Bind projection expression. The sub-plan scope has been restored by
    // bindExistsSubPlan, so variables registered during spine construction
    // are no longer in ctx_.symbols. However, ctx_.scoped_bindings retain
    // their globally-unique slot_ids. We resolve the slot_id and type by
    // collecting from the pattern definition (path var, chain vars, etc.),
    // then build a BoundColumnRef. The column_index (currently 0) will be
    // resolved later by ExpressionCompiler using the slot_layout.
    BoundExpression proj_expr;
    if (pc.projection) {
        proj_expr = bindSimpleProjectionExpr(*this, *pc.projection, pc);
    } else {
        proj_expr = BoundExpression(BoundLiteral(int64_t(1)));
    }
    out_element_type = getBoundExprType(proj_expr);

    // Append Project → single column __pc_proj
    auto proj_op = std::make_unique<BoundProjectOp>();
    BoundProjectOp::ProjectItem item;
    item.expr = std::move(proj_expr);
    item.alias = "__pc_proj";
    item.result_type = out_element_type;
    item.slot = projectionSlotFor(item.expr, item.alias);
    proj_op->items.push_back(std::move(item));
    BoundProjectOp::ProjectItem batch_item;
    batch_item.expr = BoundColumnRef(1, BoundType::Int64(), batch_var, batch_slot);
    batch_item.alias = batch_var;
    batch_item.result_type = BoundType::Int64();
    batch_item.slot = projectionSlotFor(batch_item.expr, batch_item.alias);
    proj_op->items.push_back(std::move(batch_item));
    proj_op->child = std::move(*sub_plan);
    sub_plan = std::move(proj_op);

    // Append Aggregate → single collect() over __pc_proj
    auto agg_op = std::make_unique<BoundAggregateOp>();
    const function::FunctionDef* collect_fn = func_registry_.lookup("collect", {out_element_type});
    if (!collect_fn) {
        // Fall back to ANY-typed collect if a typed overload is missing.
        collect_fn = func_registry_.lookup("collect", {BoundType::Any()});
    }
    if (!collect_fn) {
        error("PatternComprehension: collect() not registered");
        return std::nullopt;
    }
    BoundAggregateOp::AggregateItem agg_item;
    agg_item.func_def = collect_fn;
    agg_item.function_name = "collect";
    agg_item.arguments.push_back(BoundExpression(BoundColumnRef(0, out_element_type, "__pc_proj", INVALID_SLOT_ID)));
    agg_item.alias = "__pc_list";
    agg_item.result_type = BoundType::List(out_element_type);
    agg_item.is_internal = false; // must be visible — PCApply reads this column directly
    agg_item.keeps_nulls = true;  // collect() must retain nulls for pattern comprehension
    agg_op->aggregates.push_back(std::move(agg_item));
    agg_op->group_keys.push_back(BoundExpression(BoundColumnRef(1, BoundType::Int64(), batch_var, batch_slot)));
    agg_op->output_names.push_back(batch_var);
    agg_op->output_names.push_back("__pc_list");
    agg_op->child = std::move(*sub_plan);
    sub_plan = std::move(agg_op);

    // Allocate output slot and wrap in the Apply op. The unique name ties
    // together: the scoped binding entry, the Apply op's Output struct (used by
    // extraction lowering to register the slot for downstream name resolution), and
    // the placeholder's output_name (used by extraction lowering to rewrite the
    // placeholder to a BoundColumnRef).
    out_name = "__pc_" + std::to_string(nextAnonId());
    out_slot = allocateNamedSlot(out_name);

    auto apply = std::make_unique<BoundPatternComprehensionApplyOp>();
    apply->left = std::move(child);
    apply->right = std::move(*sub_plan);
    apply->correlation = std::move(correlation);
    BoundPatternComprehensionApplyOp::Output out;
    out.slot_id = out_slot;
    out.name = out_name;
    out.element_type = out_element_type;
    apply->outputs.push_back(std::move(out));
    apply->batch_enabled = true;
    apply->batch_slot_id = batch_slot;
    apply->batch_var = batch_var;
    return BoundLogicalOperator(std::move(apply));
}

// ==================== OPTIONAL MATCH Binding ====================

std::optional<BoundLogicalOperator> Binder::bindOptionalMatch(const cypher::MatchClause& match,
                                                              BoundLogicalOperator current) {
    if (match.patterns.empty()) {
        error("OPTIONAL MATCH clause has no patterns");
        return std::nullopt;
    }

    // If the pattern's tail is already bound but its head is fresh, reverse the
    // fixed-length chain before the optional-match correlation decision. This
    // turns `WITH forum ... OPTIONAL MATCH (friend)<-...-(forum)` into a
    // forum-driven traversal instead of AllNodeScan(friend) + CrossProduct.
    cypher::MatchClause normalized_match;
    const cypher::MatchClause* effective_match = &match;
    for (const auto& pp : match.patterns) {
        if (pp.variable || pp.element.chain.empty())
            continue;
        bool fixed_length = true;
        for (const auto& [rel, node] : pp.element.chain) {
            (void)node;
            if (rel.range.has_value()) {
                fixed_length = false;
                break;
            }
        }
        if (!fixed_length || !pp.element.node.variable.has_value() ||
            !pp.element.chain.back().second.variable.has_value())
            continue;
        const auto& head = *pp.element.node.variable;
        const auto& tail = *pp.element.chain.back().second.variable;
        if (ctx_.lookup(tail) != nullptr && ctx_.lookup(head) == nullptr) {
            normalized_match.optional = match.optional;
            if (match.where_pred)
                normalized_match.where_pred = cloneExpression(*match.where_pred);
            normalized_match.patterns.reserve(match.patterns.size());
            for (const auto& part : match.patterns) {
                const bool reverse = !part.variable && !part.element.chain.empty() &&
                                     part.element.node.variable.has_value() &&
                                     part.element.chain.back().second.variable.has_value() &&
                                     ctx_.lookup(*part.element.chain.back().second.variable) != nullptr &&
                                     ctx_.lookup(*part.element.node.variable) == nullptr;
                normalized_match.patterns.push_back(reverse ? reverseFixedPattern(part) : clonePatternPart(part));
            }
            effective_match = &normalized_match;
            break;
        }
    }
    const auto& m = *effective_match;

    MatchPatternGraph graph = MatchPatternGraphBuilder{}.build(m);

    // Collect every variable from the outer scope that appears in this
    // OPTIONAL MATCH pattern. Correlating all of them avoids re-scanning a
    // node that is already bound later in the chain.
    struct BoundPatternVar {
        std::string name;
        ColumnInfo info;
        bool is_node;
    };
    std::vector<BoundPatternVar> bound_vars;
    std::unordered_set<std::string> seen;
    auto collect = [&](const std::string& name, bool is_node) {
        if (name.empty() || seen.count(name))
            return;
        const ColumnInfo* col = ctx_.lookup(name);
        if (!col || !isCompatibleForPatternUse(col->type, is_node ? BoundType::Vertex() : BoundType::Edge()))
            return;
        seen.insert(name);
        bound_vars.push_back({name, *col, is_node});
    };
    for (const auto& node : graph.nodes)
        collect(node.variable, true);
    for (const auto& rel : graph.relationships)
        collect(rel.variable, false);

    // Variables referenced by OPTIONAL MATCH WHERE are part of the right
    // sub-plan semantics too; they must be correlated even when they do not
    // appear in the pattern graph itself (e.g. WHERE r <> r2).
    std::unordered_set<std::string> where_names;
    std::function<void(const cypher::Expression&)> collect_where_vars = [&](const cypher::Expression& expr) {
        std::vector<std::string> vars;
        collectExpressionVariableNames(expr, vars);
        for (const auto& name : vars)
            where_names.insert(name);
    };
    if (m.where_pred)
        collect_where_vars(*m.where_pred);

    std::vector<BoundPatternVar> where_outer_vars;
    for (const auto& name : where_names) {
        if (seen.count(name) != 0)
            continue;
        const ColumnInfo* col = ctx_.lookup(name);
        if (!col)
            continue;
        where_outer_vars.push_back({name, *col, false});
        seen.insert(name);
    }

    std::vector<BoundPatternVar> corr_vars = bound_vars;
    corr_vars.insert(corr_vars.end(), where_outer_vars.begin(), where_outer_vars.end());

    const bool first_node_bound =
        graph.parts.empty() || graph.parts[0].ordered_elements.empty()
            ? false
            : graph.nodes[graph.parts[0].ordered_elements.front()].bound ||
                  (!graph.nodes[graph.parts[0].ordered_elements.front()].variable.empty() &&
                   ctx_.lookup(graph.nodes[graph.parts[0].ordered_elements.front()].variable) != nullptr);

    // If the start node is already bound, continue the pattern from it even
    // when the other endpoint is bound too: Expand can check a bound
    // destination via dst_bound. Re-scanning the start node and joining the
    // two endpoints with CrossProduct turns a bounded lookup into a much
    // larger AllNodeScan/CrossProduct plan (see TCK Match7[9] and SHORT-7).
    if (!bound_vars.empty() && first_node_bound) {
        auto saved_ctx = ctx_.save();
        ctx_.beginSubScope();

        // The first correlated variable must be the pattern's start node so
        // that bindMatch(parent) can continue the chain from it.
        auto start_var = graph.nodes[graph.parts[0].ordered_elements.front()].variable;
        auto start_it = std::find_if(bound_vars.begin(), bound_vars.end(),
                                     [&](const BoundPatternVar& v) { return v.name == start_var; });
        if (start_it != bound_vars.end())
            std::iter_swap(bound_vars.begin(), start_it);

        std::vector<BoundLeftJoinOp::Correlation> correlation;
        BoundCorrelatedSourceOp source;
        for (const auto& bound : corr_vars) {
            ColumnInfo sub_info = bound.info;
            sub_info.column_index = nextColumnIndex();
            uint32_t sub_idx = sub_info.column_index;
            ctx_.symbols[bound.name] = sub_info;
            BoundLeftJoinOp::Correlation corr;
            corr.left_slot = bound.info.slot_id;
            corr.left_column = bound.info.column_index;
            corr.left_var = bound.name;
            corr.right_column = sub_idx;
            correlation.push_back(std::move(corr));
            source.variables.push_back(bound.name);
            source.types.push_back(sub_info.type);
            source.column_indices.push_back(sub_idx);
        }

        BoundLogicalOperator parent_op = std::move(source);
        auto sub_plan = bindMatch(m, std::move(parent_op), /*skip_where=*/false);
        if (!sub_plan)
            return std::nullopt;

        std::vector<std::pair<std::string, ColumnInfo>> new_vars;
        for (const auto& [name, info] : ctx_.symbols) {
            if (seen.count(name) == 0)
                new_vars.emplace_back(name, info);
        }

        ctx_.restore(saved_ctx);

        uint32_t col_offset = ctx_.next_column_index;
        for (auto& [name, info] : new_vars) {
            info.column_index += col_offset;
            ctx_.symbols[name] = std::move(info);
        }
        ctx_.next_column_index = col_offset + static_cast<uint32_t>(new_vars.size());

        auto left_join = std::make_unique<BoundLeftJoinOp>();
        left_join->left = std::move(current);
        left_join->right = std::move(*sub_plan);
        left_join->correlation = std::move(correlation);
        return left_join;
    }

    // First node is new but later variables are bound. Carry the bound
    // variables through a CorrelatedSource, bind the pattern independently and
    // constrain the two sides with the shared cross-join equality helper.
    if (!bound_vars.empty() && !first_node_bound) {
        auto saved_ctx = ctx_.save();
        ctx_.beginSubScope();

        std::vector<BoundLeftJoinOp::Correlation> correlation;
        BoundCorrelatedSourceOp source;
        for (const auto& bound : corr_vars) {
            ColumnInfo sub_info = bound.info;
            // CorrelatedSource must keep topology values for vertices:
            // declaring semantic Vertex makes ProjectionExtract promote the
            // left column to an object slot and LeftJoin injects a
            // default-invalid object (id 0) instead of the raw VertexRef.
            if (sub_info.type.kind == BoundTypeKind::VERTEX)
                sub_info.type = BoundType::VertexRef();
            sub_info.column_index = nextColumnIndex();
            uint32_t sub_idx = sub_info.column_index;
            ctx_.symbols[bound.name] = sub_info;
            BoundLeftJoinOp::Correlation corr;
            corr.left_slot = bound.info.slot_id;
            corr.left_column = bound.info.column_index;
            corr.left_var = bound.name;
            corr.right_column = sub_idx;
            correlation.push_back(std::move(corr));
            source.variables.push_back(bound.name);
            source.types.push_back(sub_info.type);
            source.column_indices.push_back(sub_idx);
        }
        BindContext::Snapshot source_scope = ctx_.save();
        uint32_t source_cols = source_scope.next_column_index;

        ctx_.beginSubScope();
        auto pattern_plan = bindMatch(m, std::nullopt, /*skip_where=*/true);
        if (!pattern_plan)
            return std::nullopt;
        BindContext::Snapshot pattern_scope = ctx_.save();

        ctx_.restore(source_scope);
        for (const auto& [name, info] : pattern_scope.symbols) {
            if (seen.count(name) == 0) {
                ColumnInfo merged = info;
                merged.column_index += source_cols;
                ctx_.symbols[name] = std::move(merged);
            }
        }
        ctx_.next_column_index = source_cols + pattern_scope.next_column_index;

        auto joined = bindCrossWithEqualities(BoundLogicalOperator(std::move(source)), std::move(*pattern_plan),
                                              source_scope, pattern_scope);
        if (!joined)
            return std::nullopt;
        BoundLogicalOperator right_plan = std::move(*joined);

        if (m.where_pred) {
            auto where_op = bindWhere(*m.where_pred, std::move(right_plan));
            if (!where_op)
                return std::nullopt;
            right_plan = std::move(*where_op);
        }

        std::vector<std::pair<std::string, ColumnInfo>> new_vars;
        for (const auto& [name, info] : pattern_scope.symbols) {
            if (seen.count(name) == 0)
                new_vars.emplace_back(name, info);
        }
        ctx_.restore(saved_ctx);

        uint32_t col_offset = ctx_.next_column_index + source_cols;
        for (auto& [name, info] : new_vars) {
            info.column_index += col_offset;
            ctx_.symbols[name] = std::move(info);
        }
        ctx_.next_column_index = col_offset + pattern_scope.next_column_index;

        auto left_join = std::make_unique<BoundLeftJoinOp>();
        left_join->left = std::move(current);
        left_join->right = std::move(right_plan);
        left_join->correlation = std::move(correlation);
        return left_join;
    }

    // Fallback: previous behavior for patterns whose first node is not
    // correlated, or when no variable is bound yet.
    const auto& first_node = m.patterns[0].element.node;
    bool correlated = false;
    std::string corr_var_name;
    const ColumnInfo* outer_col = nullptr;

    if (first_node.variable) {
        outer_col = ctx_.lookup(*first_node.variable);
        if (outer_col) {
            correlated = true;
            corr_var_name = *first_node.variable;
        }
    }

    if (correlated) {
        ColumnInfo saved_outer_info = *outer_col;
        auto saved_ctx = ctx_.save();
        ctx_.beginSubScope();
        ColumnInfo sub_info = saved_outer_info;
        sub_info.column_index = nextColumnIndex();
        uint32_t sub_idx = sub_info.column_index;
        ctx_.symbols[corr_var_name] = sub_info;
        std::vector<BoundLeftJoinOp::Correlation> correlation;
        BoundLeftJoinOp::Correlation corr;
        corr.left_slot = outer_col->slot_id;
        corr.left_column = outer_col->column_index;
        corr.left_var = corr_var_name;
        corr.right_column = sub_idx;
        correlation.push_back(std::move(corr));
        BoundCorrelatedSourceOp source;
        source.variables.push_back(corr_var_name);
        source.types.push_back(sub_info.type);
        source.column_indices.push_back(sub_idx);
        BoundLogicalOperator parent_op = std::move(source);
        auto sub_plan = bindMatch(m, std::move(parent_op), /*skip_where=*/false);
        if (!sub_plan)
            return std::nullopt;
        std::vector<std::pair<std::string, ColumnInfo>> new_vars;
        for (const auto& [name, info] : ctx_.symbols) {
            if (name != corr_var_name)
                new_vars.emplace_back(name, info);
        }
        ctx_.restore(saved_ctx);
        uint32_t col_offset = ctx_.next_column_index;
        for (auto& [name, info] : new_vars) {
            info.column_index += col_offset;
            ctx_.symbols[name] = std::move(info);
        }
        ctx_.next_column_index = col_offset + static_cast<uint32_t>(new_vars.size());
        auto left_join = std::make_unique<BoundLeftJoinOp>();
        left_join->left = std::move(current);
        left_join->right = std::move(*sub_plan);
        left_join->correlation = std::move(correlation);
        return left_join;
    }

    auto saved_ctx = ctx_.save();
    ctx_.beginSubScope();
    auto sub_plan = bindMatch(m, std::nullopt, /*skip_where=*/false);
    if (!sub_plan)
        return std::nullopt;
    std::vector<std::pair<std::string, ColumnInfo>> new_vars;
    for (const auto& [name, info] : ctx_.symbols)
        new_vars.emplace_back(name, info);
    ctx_.restore(saved_ctx);
    uint32_t col_offset = ctx_.next_column_index;
    for (auto& [name, info] : new_vars) {
        info.column_index += col_offset;
        ctx_.symbols[name] = std::move(info);
    }
    ctx_.next_column_index = col_offset + static_cast<uint32_t>(new_vars.size());
    auto left_join = std::make_unique<BoundLeftJoinOp>();
    left_join->left = std::move(current);
    left_join->right = std::move(*sub_plan);
    return left_join;
}
} // namespace binder
} // namespace eugraph
