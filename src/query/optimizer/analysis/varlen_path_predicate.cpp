#include "query/optimizer/analysis/varlen_path_predicate.hpp"
#include "query/optimizer/logical_model/operator_clone.hpp"

#include "query/optimizer/analysis/plan_refs.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/planner/bound_expression/bound_expression.hpp"
#include "query/planner/bound_expression/bound_expression_walk.hpp"
#include "query/planner/logical_plan/operator/bound_aggregate_op.hpp"
#include "query/planner/logical_plan/operator/bound_correlated_source_op.hpp"
#include "query/planner/logical_plan/operator/bound_expand_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_apply_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_unwind_op.hpp"
#include "query/planner/logical_plan/operator/bound_varlen_expand_op.hpp"

#include <algorithm>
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

struct NodesPathList {
    std::string path_name;
    binder::SlotId path_slot = binder::INVALID_SLOT_ID;
    VarlenPathNodeFilter::Scope scope = VarlenPathNodeFilter::Scope::AllNodes;
};

/// Exact `nodes(path)` or `nodes(path)[1..-1]`, including the path slot.
std::optional<NodesPathList> classifyNodesPathList(const binder::BoundExpression& expr) {
    VarlenPathNodeFilter::Scope scope = VarlenPathNodeFilter::Scope::AllNodes;
    if (!quantifierScope(expr, scope))
        return std::nullopt;
    std::string path_name;
    if (!nodesPathVariable(expr, path_name))
        return std::nullopt;

    const binder::BoundExpression* nodes_expr = &expr;
    if (const auto* slice = std::get_if<std::unique_ptr<binder::BoundSlice>>(&expr)) {
        if (!slice || !*slice)
            return std::nullopt;
        nodes_expr = &(*slice)->list;
    }
    const auto* call = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(nodes_expr);
    if (!call || !*call || (*call)->args.size() != 1)
        return std::nullopt;
    const auto* ref = std::get_if<binder::BoundColumnRef>(&(*call)->args.front());
    if (ref == nullptr || ref->slot_id == binder::INVALID_SLOT_ID || ref->name != path_name)
        return std::nullopt;

    NodesPathList result;
    result.path_name = std::move(path_name);
    result.path_slot = ref->slot_id;
    result.scope = scope;
    return result;
}

const binder::BoundFunctionCall* sizeCall(const binder::BoundExpression& expr) {
    const auto* call = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&expr);
    if (!call || !*call || !(*call)->func_def || (*call)->func_def->name != "size" || (*call)->args.size() != 1)
        return nullptr;
    return call->get();
}

bool sizeCallOfColumn(const binder::BoundExpression& expr, binder::SlotId slot, const std::string& name) {
    const auto* call = sizeCall(expr);
    if (call == nullptr)
        return false;
    const auto* ref = std::get_if<binder::BoundColumnRef>(&call->args.front());
    return ref != nullptr && ref->slot_id == slot && ref->name == name;
}

bool sizeCallOfNodesPath(const binder::BoundExpression& expr, const NodesPathList& expected) {
    const auto* call = sizeCall(expr);
    if (call == nullptr)
        return false;
    const auto list = classifyNodesPathList(call->args.front());
    return list && list->path_name == expected.path_name && list->path_slot == expected.path_slot &&
           list->scope == expected.scope;
}

bool isSizeEquality(const binder::BoundExpression& expr, binder::SlotId list_slot, const std::string& list_name,
                    const NodesPathList& list) {
    const auto* bin = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&expr);
    if (!bin || !*bin || (*bin)->op != cypher::BinaryOperator::EQ)
        return false;
    return (sizeCallOfColumn((*bin)->left, list_slot, list_name) && sizeCallOfNodesPath((*bin)->right, list)) ||
           (sizeCallOfColumn((*bin)->right, list_slot, list_name) && sizeCallOfNodesPath((*bin)->left, list));
}

void collectAndLeaves(const binder::BoundExpression& expr, std::vector<const binder::BoundExpression*>& out) {
    const auto* bin = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&expr);
    if (bin && *bin && (*bin)->op == cypher::BinaryOperator::AND) {
        collectAndLeaves((*bin)->left, out);
        collectAndLeaves((*bin)->right, out);
        return;
    }
    out.push_back(&expr);
}

bool patternLabelsCoveredByPath(const binder::BoundVarLenExpandOp& vle, const binder::BoundExpandOp& expand) {
    if (expand.all_edge_labels)
        return true; // `-[]-` matches every path edge
    if (expand.edge_label_ids.empty() || vle.all_edge_labels || vle.edge_label_ids.empty())
        return false;
    for (const auto label : vle.edge_label_ids) {
        if (std::find(expand.edge_label_ids.begin(), expand.edge_label_ids.end(), label) == expand.edge_label_ids.end())
            return false;
    }
    return true;
}

bool correlatedSourceHasSlot(const binder::BoundCorrelatedSourceOp& source, binder::SlotId slot) {
    return slot != binder::INVALID_SLOT_ID &&
           std::find(source.slot_ids.begin(), source.slot_ids.end(), slot) != source.slot_ids.end();
}

bool correlatedSourceHasName(const binder::BoundCorrelatedSourceOp& source, const std::string& name) {
    return !name.empty() && std::find(source.variables.begin(), source.variables.end(), name) != source.variables.end();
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

std::optional<VarlenPathPatternQuantifierTautology>
proveVarlenPathPatternQuantifierTautology(const binder::BoundFilterOp& filter,
                                          const binder::BoundLogicalOperator& child) {
    if (filter.uniqueness_scope != binder::BoundFilterOp::UniquenessScope::None)
        return std::nullopt;

    const auto* apply_holder = std::get_if<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(&child);
    if (apply_holder == nullptr || !*apply_holder)
        return std::nullopt;
    const auto& apply = **apply_holder;
    if (apply.batch_enabled || apply.existence_only || apply.outputs.size() != 1)
        return std::nullopt;
    const auto& list_output = apply.outputs.front();
    if (list_output.slot_id == binder::INVALID_SLOT_ID)
        return std::nullopt;

    const auto* vle_holder = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&apply.left);
    if (vle_holder == nullptr || !*vle_holder)
        return std::nullopt;
    const auto& vle = **vle_holder;
    if (vle.path_variable.empty() || !vle.path_handled_by_varlen || vle.path_slot_id == binder::INVALID_SLOT_ID ||
        vle.shortest_path || vle.all_shortest_paths || vle.anchor_at_destination || vle.bound_edge_list ||
        vle.min_hops < 0 || vle.max_hops < vle.min_hops)
        return std::nullopt;

    bool path_correlated = false;
    for (const auto& corr : apply.correlation) {
        if (corr.left_slot == vle.path_slot_id) {
            path_correlated = true;
            break;
        }
    }
    if (!path_correlated)
        return std::nullopt;

    const auto* outer_agg_holder = std::get_if<std::unique_ptr<binder::BoundAggregateOp>>(&apply.right);
    if (outer_agg_holder == nullptr || !*outer_agg_holder)
        return std::nullopt;
    const auto& outer_agg = **outer_agg_holder;
    if (!outer_agg.group_keys.empty() || outer_agg.aggregates.size() != 1)
        return std::nullopt;
    const auto& collect_item = outer_agg.aggregates.front();
    if (collect_item.function_name != "collect" || collect_item.distinct || collect_item.arguments.size() != 1)
        return std::nullopt;
    const auto* collected_literal = std::get_if<binder::BoundLiteral>(&collect_item.arguments.front());
    if (collected_literal == nullptr)
        return std::nullopt;
    const auto* collected_bool = std::get_if<bool>(&collected_literal->value);
    if (collected_bool == nullptr || !*collected_bool)
        return std::nullopt;

    const auto* inner_filter_holder = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&outer_agg.child);
    if (inner_filter_holder == nullptr || !*inner_filter_holder)
        return std::nullopt;
    const auto& inner_filter = **inner_filter_holder;
    if (inner_filter.uniqueness_scope != binder::BoundFilterOp::UniquenessScope::None)
        return std::nullopt;
    const auto* inner_apply_holder =
        std::get_if<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(&inner_filter.child);
    if (inner_apply_holder == nullptr || !*inner_apply_holder)
        return std::nullopt;
    const auto& inner_apply = **inner_apply_holder;
    if (!inner_apply.existence_only || !inner_apply.batch_enabled ||
        inner_apply.batch_slot_id == binder::INVALID_SLOT_ID || inner_apply.outputs.size() != 1)
        return std::nullopt;
    const auto& inner_output = inner_apply.outputs.front();
    if (inner_output.slot_id == binder::INVALID_SLOT_ID)
        return std::nullopt;

    // Inner Filter must be exactly `size(inner_list) > 0`.
    const auto* inner_pred = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&inner_filter.predicate);
    if (inner_pred == nullptr || !*inner_pred || (*inner_pred)->op != cypher::BinaryOperator::GT ||
        !sizeCallOfColumn((*inner_pred)->left, inner_output.slot_id, inner_output.name))
        return std::nullopt;
    const auto* zero_literal = std::get_if<binder::BoundLiteral>(&(*inner_pred)->right);
    if (zero_literal == nullptr)
        return std::nullopt;
    const auto* zero = std::get_if<int64_t>(&zero_literal->value);
    if (zero == nullptr || *zero != 0)
        return std::nullopt;

    // Inner Apply left: UNWIND nodes(path)[...] AS loop_var over the correlated
    // path source.
    const auto* unwind_holder = std::get_if<std::unique_ptr<binder::BoundUnwindOp>>(&inner_apply.left);
    if (unwind_holder == nullptr || !*unwind_holder)
        return std::nullopt;
    const auto& unwind = **unwind_holder;
    if (unwind.variable_slot_id == binder::INVALID_SLOT_ID)
        return std::nullopt;
    const auto unwind_list = classifyNodesPathList(unwind.list_expr);
    if (!unwind_list || unwind_list->path_slot != vle.path_slot_id || unwind_list->path_name != vle.path_variable)
        return std::nullopt;
    const auto* input_source_holder = std::get_if<binder::BoundCorrelatedSourceOp>(&unwind.child);
    if (input_source_holder == nullptr || !correlatedSourceHasSlot(*input_source_holder, vle.path_slot_id))
        return std::nullopt;

    // Inner Apply right: Aggregate(collect, groupBy=batch) -> Project ->
    // Expand(src=loop_var) -> CorrelatedSource. Any extra Filter/Expand/Join
    // means the pattern has node/edge constraints or more than one hop.
    const auto* inner_agg_holder = std::get_if<std::unique_ptr<binder::BoundAggregateOp>>(&inner_apply.right);
    if (inner_agg_holder == nullptr || !*inner_agg_holder)
        return std::nullopt;
    const auto& inner_agg = **inner_agg_holder;
    if (inner_agg.group_keys.size() != 1 || inner_agg.aggregates.size() != 1)
        return std::nullopt;
    const auto* batch_key = std::get_if<binder::BoundColumnRef>(&inner_agg.group_keys.front());
    if (batch_key == nullptr || batch_key->slot_id != inner_apply.batch_slot_id)
        return std::nullopt;
    const auto& inner_collect = inner_agg.aggregates.front();
    if (inner_collect.function_name != "collect" || inner_collect.arguments.size() != 1)
        return std::nullopt;
    const auto* project_holder = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&inner_agg.child);
    if (project_holder == nullptr || !*project_holder)
        return std::nullopt;
    const auto* expand_holder = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(&(*project_holder)->child);
    if (expand_holder == nullptr || !*expand_holder)
        return std::nullopt;
    const auto& expand = **expand_holder;
    if (expand.src_slot_id != unwind.variable_slot_id || expand.src_variable != unwind.variable)
        return std::nullopt;
    const auto* pattern_source_holder = std::get_if<binder::BoundCorrelatedSourceOp>(&expand.child);
    if (pattern_source_holder == nullptr || !correlatedSourceHasSlot(*pattern_source_holder, expand.src_slot_id))
        return std::nullopt;
    if (correlatedSourceHasSlot(*pattern_source_holder, expand.dst_slot_id) ||
        correlatedSourceHasName(*pattern_source_holder, expand.dst_variable))
        return std::nullopt; // the other endpoint is bound/correlated
    if (!expand.dst_label_ids.empty())
        return std::nullopt;
    if (!patternLabelsCoveredByPath(vle, expand))
        return std::nullopt;

    const bool pattern_unoriented = expand.direction == cypher::RelationshipDirection::UNDIRECTED;
    const bool path_unoriented = vle.direction == cypher::RelationshipDirection::UNDIRECTED;
    const bool intermediate = unwind_list->scope == VarlenPathNodeFilter::Scope::IntermediateNodes;
    if (intermediate) {
        // A directed path gives every intermediate node both an incoming and
        // an outgoing path edge. An unoriented path cannot guarantee a
        // directed pattern, so only the unoriented pattern form is covered.
        if (!pattern_unoriented && path_unoriented)
            return std::nullopt;
    } else {
        // Every node of a non-empty path is incident to a path edge, but a
        // zero-hop path's only node is the anchor and may have no such edge.
        if (!pattern_unoriented || vle.min_hops < 1)
            return std::nullopt;
    }

    std::vector<const binder::BoundExpression*> conjuncts;
    collectAndLeaves(filter.predicate, conjuncts);
    const binder::BoundExpression* matched = nullptr;
    for (const auto* conjunct : conjuncts) {
        if (!isSizeEquality(*conjunct, list_output.slot_id, list_output.name, *unwind_list))
            continue;
        if (matched != nullptr)
            return std::nullopt;
        matched = conjunct;
    }
    if (matched == nullptr)
        return std::nullopt;

    VarlenPathPatternQuantifierTautology fact;
    fact.tautological_conjunct = matched;
    fact.list_column = list_output.name;
    fact.list_slot = list_output.slot_id;
    fact.path_variable = vle.path_variable;
    fact.path_slot = vle.path_slot_id;
    fact.intermediate_nodes = intermediate;
    return fact;
}

} // namespace optimizer
} // namespace eugraph
