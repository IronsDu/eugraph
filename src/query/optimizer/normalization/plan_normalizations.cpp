#include "query/optimizer/normalization/plan_normalizations.hpp"

#include "common/config/env_vars.hpp"
#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/optimizer/analysis/plan_refs.hpp"
#include "query/optimizer/analysis/varlen_endpoint_distinct.hpp"
#include "query/optimizer/analysis/varlen_path_predicate.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_dynamic_property_ref.hpp"
#include "query/planner/bound_expression/bound_expression_walk.hpp"
#include "query/planner/bound_expression/bound_function_call.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/bound_expression/bound_variable_ref.hpp"
#include "query/planner/logical_plan/operator/bound_aggregate_op.hpp"
#include "query/planner/logical_plan/operator/bound_binary_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_correlated_source_op.hpp"
#include "query/planner/logical_plan/operator/bound_create_edge_op.hpp"
#include "query/planner/logical_plan/operator/bound_create_node_op.hpp"
#include "query/planner/logical_plan/operator/bound_delete_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_foreach_op.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_limit_op.hpp"
#include "query/planner/logical_plan/operator/bound_merge_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_apply_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_remove_op.hpp"
#include "query/planner/logical_plan/operator/bound_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_set_op.hpp"
#include "query/planner/logical_plan/operator/bound_skip_op.hpp"
#include "query/planner/logical_plan/operator/bound_sort_op.hpp"
#include "query/planner/logical_plan/operator/bound_varlen_expand_op.hpp"

#include <spdlog/spdlog.h>

#include <cassert>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace eugraph {
namespace optimizer {
namespace {
using binder::BoundLogicalOperator;

void collectExprVars(const binder::BoundExpression& expr, std::unordered_set<std::string>& out) {
    std::visit(
        [&](const auto& val) {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, binder::BoundColumnRef>) {
                out.insert(val.name);
            } else if constexpr (std::is_same_v<T, binder::BoundVariableRef>) {
                out.insert(val.name);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                if (val)
                    collectExprVars(val->object, out);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>>) {
                if (val)
                    collectExprVars(val->object, out);
            } else {
                binder::forEachSubExpr(expr, [&](const binder::BoundExpression& c) { collectExprVars(c, out); });
            }
        },
        expr);
}

void collectOpVars(const BoundLogicalOperator& op, std::unordered_set<std::string>& out) {
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, binder::BoundLabelScanOp>) {
                out.insert(v.variable);
            } else if constexpr (std::is_same_v<T, binder::BoundScanOp>) {
                out.insert(v.variable);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                if (v) {
                    if (!v->src_variable.empty())
                        out.insert(v->src_variable);
                    if (!v->dst_variable.empty())
                        out.insert(v->dst_variable);
                    if (!v->edge_variable.empty())
                        out.insert(v->edge_variable);
                }
            }
        },
        op);
    forEachLogicalChild(op, [&](const BoundLogicalOperator& c) { collectOpVars(c, out); });
}

void splitAnd(const binder::BoundExpression& expr, std::vector<const binder::BoundExpression*>& out) {
    if (auto* bin = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&expr)) {
        if (*bin && (*bin)->op == cypher::BinaryOperator::AND) {
            splitAnd((*bin)->left, out);
            splitAnd((*bin)->right, out);
            return;
        }
    }
    out.push_back(&expr);
}

bool isJoinEquality(const binder::BoundExpression& expr, const std::unordered_set<std::string>& left_vars,
                    const std::unordered_set<std::string>& right_vars) {
    const auto* bin = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&expr);
    if (!bin || !*bin || (*bin)->op != cypher::BinaryOperator::EQ)
        return false;
    std::unordered_set<std::string> lv;
    std::unordered_set<std::string> rv;
    collectExprVars((*bin)->left, lv);
    collectExprVars((*bin)->right, rv);
    auto subset = [](const auto& a, const auto& b) {
        for (const auto& v : a)
            if (b.find(v) == b.end())
                return false;
        return true;
    };
    return (!lv.empty() && !rv.empty()) &&
           ((subset(lv, left_vars) && subset(rv, right_vars)) || (subset(lv, right_vars) && subset(rv, left_vars)));
}

bool isFilterOp(const binder::BoundLogicalOperator& op) {
    const auto* fp = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&op);
    return fp != nullptr && *fp;
}

void extractJoinConditions(binder::BoundLogicalOperator& op, bool inside_filter_chain = false) {
    const bool op_is_filter = isFilterOp(op);
    forEachLogicalChild(op, [&](binder::BoundLogicalOperator& child) {
        // A contiguous Filter chain is owned by its outermost Filter; nested
        // Filters in the same chain are visited from there.
        extractJoinConditions(child, op_is_filter && isFilterOp(child));
    });
    if (!op_is_filter || inside_filter_chain)
        return;

    // The binder may split one WHERE into nested Filters (e.g. to push a
    // variable-local conjunct below an Expand). Every Filter in a contiguous
    // chain evaluates on the join's output rows, so all of their equality
    // conjuncts belong to the same join descriptor. The Filters themselves
    // stay untouched as the residual predicates.
    std::vector<const binder::BoundExpression*> predicates;
    binder::BoundLogicalOperator* node = &op;
    while (isFilterOp(*node)) {
        auto* fp = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(node);
        predicates.push_back(&(*fp)->predicate);
        node = &(*fp)->child;
    }
    auto* jp = std::get_if<std::unique_ptr<binder::BoundBinaryJoinOp>>(node);
    if (!jp || !*jp)
        return;
    auto& join = **jp;
    if (!join.join_conditions.empty())
        return;
    if (join.join_type != binder::JoinType::Cross && join.join_type != binder::JoinType::Inner)
        return;
    std::unordered_set<std::string> lv;
    std::unordered_set<std::string> rv;
    collectOpVars(join.left, lv);
    collectOpVars(join.right, rv);
    // `predicates` is outer-to-inner; the binder's conjunct split emits later
    // conjuncts further out, so walk bottom-up to preserve the WHERE order.
    for (auto it = predicates.rbegin(); it != predicates.rend(); ++it) {
        std::vector<const binder::BoundExpression*> conjuncts;
        splitAnd(**it, conjuncts);
        for (const auto* c : conjuncts) {
            if (isJoinEquality(*c, lv, rv))
                join.join_conditions.push_back(cloneBoundExpression(*c));
        }
    }
}

bool subtreeNeedsConservativeJoinOrder(const binder::BoundLogicalOperator& op) {
    bool unsafe = false;
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundRemoveOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>) {
                unsafe = true;
            }
        },
        op);
    if (unsafe)
        return true;
    forEachLogicalChild(op, [&](const binder::BoundLogicalOperator& child) {
        if (!unsafe)
            unsafe = subtreeNeedsConservativeJoinOrder(child);
    });
    return unsafe;
}

/// `a.id` (property "id" of the column `var`) or `id(a)`. The property may be
/// resolved statically (BoundPropertyRef) or dynamically (BoundDynamicPropertyRef,
/// e.g. on an ANY-typed function result).
bool isVertexIdOf(const binder::BoundExpression& expr, const std::string& var) {
    if (const auto* prop = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&expr)) {
        if (!*prop || (*prop)->property_name != "id")
            return false;
        const auto* ref = std::get_if<binder::BoundColumnRef>(&(*prop)->object);
        return ref != nullptr && ref->name == var;
    }
    if (const auto* dyn = std::get_if<std::unique_ptr<binder::BoundDynamicPropertyRef>>(&expr)) {
        if (!*dyn || (*dyn)->property != "id")
            return false;
        const auto* ref = std::get_if<binder::BoundColumnRef>(&(*dyn)->object);
        return ref != nullptr && ref->name == var;
    }
    if (const auto* call = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&expr)) {
        if (!*call || !(*call)->func_def || (*call)->func_def->name != "id" || (*call)->args.size() != 1)
            return false;
        const auto* ref = std::get_if<binder::BoundColumnRef>(&(*call)->args[0]);
        return ref != nullptr && ref->name == var;
    }
    return false;
}

/// `startNode(r)` / `endNode(r)` → r.
bool endpointEdgeVar(const binder::BoundExpression& expr, std::string& edge_var) {
    const auto* call = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&expr);
    if (call == nullptr || !*call || !(*call)->func_def || (*call)->args.size() != 1)
        return false;
    const auto& name = (*call)->func_def->name;
    if (name != "startNode" && name != "endNode")
        return false;
    const auto* ref = std::get_if<binder::BoundColumnRef>(&(*call)->args[0]);
    if (ref == nullptr)
        return false;
    edge_var = ref->name;
    return true;
}

/// `startNode(r).id` / `endNode(r).id` / `id(startNode(r))`.
bool isEndpointIdOf(const binder::BoundExpression& expr, std::string& edge_var) {
    if (const auto* prop = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&expr)) {
        if (!*prop || (*prop)->property_name != "id")
            return false;
        return endpointEdgeVar((*prop)->object, edge_var);
    }
    if (const auto* dyn = std::get_if<std::unique_ptr<binder::BoundDynamicPropertyRef>>(&expr)) {
        if (!*dyn || (*dyn)->property != "id")
            return false;
        return endpointEdgeVar((*dyn)->object, edge_var);
    }
    if (const auto* call = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&expr)) {
        if (!*call || !(*call)->func_def || (*call)->func_def->name != "id" || (*call)->args.size() != 1)
            return false;
        return endpointEdgeVar((*call)->args[0], edge_var);
    }
    return false;
}

/// The predicate implies `vertex.id ∈ {startNode(edge).id, endNode(edge).id}`:
/// every OR branch must imply it, one conjunct of an AND suffices.
bool impliesEndpointRestriction(const binder::BoundExpression& pred, const std::string& vertex_var,
                                std::string& edge_var) {
    const auto* bin = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&pred);
    if (bin == nullptr || !*bin)
        return false;
    if ((*bin)->op == cypher::BinaryOperator::OR) {
        std::string left_edge;
        std::string right_edge;
        if (!impliesEndpointRestriction((*bin)->left, vertex_var, left_edge) ||
            !impliesEndpointRestriction((*bin)->right, vertex_var, right_edge))
            return false;
        if (left_edge.empty() || left_edge != right_edge)
            return false;
        edge_var = left_edge;
        return true;
    }
    if ((*bin)->op == cypher::BinaryOperator::AND)
        return impliesEndpointRestriction((*bin)->left, vertex_var, edge_var) ||
               impliesEndpointRestriction((*bin)->right, vertex_var, edge_var);
    if ((*bin)->op != cypher::BinaryOperator::EQ)
        return false;
    std::string edge;
    if (isVertexIdOf((*bin)->left, vertex_var) && isEndpointIdOf((*bin)->right, edge)) {
        edge_var = std::move(edge);
        return true;
    }
    if (isVertexIdOf((*bin)->right, vertex_var) && isEndpointIdOf((*bin)->left, edge)) {
        edge_var = std::move(edge);
        return true;
    }
    return false;
}

/// Mark `CrossProduct(CorrelatedSource(edge), LabelScan(v))` joins where a filter
/// above them (possibly several levels up, e.g. above the enclosing correlated
/// apply) restricts `v` to the edge's endpoints. Carrying ancestor predicates
/// down is sound: those filters are evaluated on rows that contain the same
/// edge/vertex values, so any pair the probe would drop is rejected above anyway.
void annotateEndpointProbeJoins(binder::BoundLogicalOperator& op,
                                std::vector<const binder::BoundExpression*>& ancestors) {
    if (auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&op)) {
        if (*filter) {
            ancestors.push_back(&(*filter)->predicate);
            annotateEndpointProbeJoins((*filter)->child, ancestors);
            ancestors.pop_back();
            return;
        }
    }
    if (auto* join = std::get_if<std::unique_ptr<binder::BoundBinaryJoinOp>>(&op)) {
        if (join && *join && std::holds_alternative<binder::BoundCorrelatedSourceOp>((*join)->left) &&
            std::holds_alternative<binder::BoundLabelScanOp>((*join)->right)) {
            const auto& scan = std::get<binder::BoundLabelScanOp>((*join)->right);
            for (auto it = ancestors.rbegin(); it != ancestors.rend(); ++it) {
                std::string edge;
                if (impliesEndpointRestriction(**it, scan.variable, edge)) {
                    (*join)->endpoint_probe_edge_var = std::move(edge);
                    break;
                }
            }
        }
    }
    eugraph::optimizer::forEachLogicalChild(
        op, [&ancestors](binder::BoundLogicalOperator& child) { annotateEndpointProbeJoins(child, ancestors); });
}

/// Annotate dst-bound Expands whose destination column is supplied by a
/// CorrelatedSource below: the operator may materialise that destination's
/// adjacency once per batch instead of seeking from every source row. This is
/// an execution-strategy annotation only — the shape already comes from the
/// binder (P2) and no cost comparison happens here (degree statistics are P3).
void annotateCorrelatedEndpointProbe(BoundLogicalOperator& op, bool allow_probe) {
    if (allow_probe) {
        std::visit(
            [&](auto& v) {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                    if (!v || v->dst_variable.empty())
                        return;
                    // Only a directed pattern can flip the traversal: the
                    // probe reads the destination's adjacency in the opposite
                    // direction. Undirected keeps the exact-seek path.
                    if (v->direction == cypher::RelationshipDirection::UNDIRECTED)
                        return;
                    // The destination must be the correlated outer value
                    // injected by the sub-plan source, not an ordinary column.
                    if (!subtreeProvidesCorrelatedVariable(v->child, v->dst_variable))
                        return;
                    v->probe_bound_dst = true;
                }
            },
            op);
    }
    forEachLogicalChild(
        op, [&](binder::BoundLogicalOperator& child) { annotateCorrelatedEndpointProbe(child, allow_probe); });
}

} // namespace

void AnnotateEndpointProbeNormalization::apply(binder::BoundLogicalOperator& root, NormalizationContext&) const {
    std::vector<const binder::BoundExpression*> ancestors;
    annotateEndpointProbeJoins(root, ancestors);
}

void AnnotateCorrelatedEndpointProbeNormalization::apply(binder::BoundLogicalOperator& root,
                                                         NormalizationContext&) const {
    // The probe keeps a destination's adjacency for the batch and assumes the
    // statement's snapshot is stable, so write plans keep exact seeks. The
    // shape (dst-bound) is produced by the binder either way.
    annotateCorrelatedEndpointProbe(root, !planHasWriteOperator(root));
}

void JoinConditionNormalization::apply(binder::BoundLogicalOperator& root, NormalizationContext&) const {
    extractJoinConditions(root);
}

void JoinSafetyNormalization::apply(binder::BoundLogicalOperator& root, NormalizationContext& ctx) const {
    ctx.commute_safe = !subtreeNeedsConservativeJoinOrder(root);
}

namespace {

/// Match the Top-N shape: constant LIMIT > 0, optional constant SKIP, zero or
/// more row-preserving Projects, then a Sort.
struct TopNMatch {
    binder::BoundSortOp* sort = nullptr;
    binder::BoundSkipOp* skip = nullptr;
    uint64_t offset = 0;
};

std::optional<TopNMatch> matchTopN(binder::BoundLimitOp& limit) {
    if (!limit.constant.has_value() || *limit.constant <= 0)
        return std::nullopt; // LIMIT 0 keeps Limit's side-effect drain contract.
    binder::BoundLogicalOperator* cur = &limit.child;
    TopNMatch match;
    if (auto* skip = std::get_if<std::unique_ptr<binder::BoundSkipOp>>(cur); skip && *skip) {
        if (!(*skip)->constant.has_value() || *(*skip)->constant < 0)
            return std::nullopt;
        match.skip = skip->get();
        match.offset = static_cast<uint64_t>(*(*skip)->constant);
        cur = &(*skip)->child;
    }
    // Projects only reshape columns (one row in, one row out) and sort keys are
    // evaluated below them, so they do not block the window.
    while (true) {
        auto* project = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(cur);
        if (project == nullptr || !*project)
            break;
        cur = &(*project)->child;
    }
    auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(cur);
    if (sort == nullptr || !*sort || (*sort)->items.empty())
        return std::nullopt;
    match.sort = sort->get();
    return match;
}

/// Annotate one Limit subtree. The nodes stay in the logical tree: the LIMIT
/// boundary is still needed by extraction's LateMaterialize split and by
/// FilterPushdown as a barrier; physical lowering absorbs them via the flags.
void annotateTopN(binder::BoundLogicalOperator& node) {
    if (auto* limit = std::get_if<std::unique_ptr<binder::BoundLimitOp>>(&node); limit && *limit) {
        if (const auto match = matchTopN(**limit); match.has_value()) {
            const uint64_t rows = static_cast<uint64_t>(*(*limit)->constant);
            const uint64_t capacity = rows > std::numeric_limits<uint64_t>::max() - match->offset
                                          ? std::numeric_limits<uint64_t>::max()
                                          : rows + match->offset;
            match->sort->top_n = binder::BoundSortOp::TopNWindow{capacity, match->offset};
            (*limit)->absorbed_by_top_n = true;
            if (match->skip != nullptr)
                match->skip->absorbed_by_top_n = true;
        }
    }
    forEachLogicalChild(node, [](binder::BoundLogicalOperator& child) { annotateTopN(child); });
}

} // namespace

void AnnotateTopNNormalization::apply(binder::BoundLogicalOperator& root, NormalizationContext& /*ctx*/) const {
    if (std::getenv("EUGRAPH_TOPN_OFF") != nullptr)
        return;
    annotateTopN(root);
}

namespace {

void annotateVarlenPathTopology(binder::BoundLogicalOperator& node, const PlanRefIndex& refs) {
    if (auto* vle = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&node); vle && *vle) {
        auto& op = **vle;
        if (!op.path_variable.empty() && op.path_handled_by_varlen && !op.shortest_path && !op.all_shortest_paths &&
            !op.anchor_at_destination) {
            const auto total_it = refs.expr_refs.find(op.path_variable);
            const int total_refs = total_it == refs.expr_refs.end() ? 0 : total_it->second;
            const auto length_it = refs.length_arg_refs.find(op.path_variable);
            const int length_refs = length_it == refs.length_arg_refs.end() ? 0 : length_it->second;
            const auto nodes_it = refs.path_nodes_quantifier_refs.find(op.path_variable);
            const int nodes_refs = nodes_it == refs.path_nodes_quantifier_refs.end() ? 0 : nodes_it->second;
            // `nodes(path)` inside a boolean quantifier can stay topology-only:
            // the quantifier consumes each vertex only through identity/property
            // reads that the evaluator's lazy vertex-data prefetch serves. Any
            // other use (returned path, nodes(p) result, order key, ...) or a
            // correlated reference still requires full PathValue materialization.
            if (total_refs == length_refs + nodes_refs && refs.correlation_refs.count(op.path_variable) == 0)
                op.path_topology_only = true;
        }
        // A named path on a single VLE already builds its edges inside the
        // VLE; the binder's anonymous edge-list column is only needed when a
        // PathBuild or a hidden uniqueness filter observes it.
        if (!op.edge_variable.empty() && !op.path_variable.empty() && op.path_handled_by_varlen &&
            !op.bound_edge_list && op.edge_variable_internal && refs.correlation_refs.count(op.edge_variable) == 0) {
            const auto ref_it = refs.expr_refs.find(op.edge_variable);
            if (ref_it == refs.expr_refs.end() || ref_it->second == 0)
                op.edge_list_unused = true;
        }
    }
    forEachLogicalChild(node, [&](binder::BoundLogicalOperator& child) { annotateVarlenPathTopology(child, refs); });
}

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

/// A direct Aggregate over VLE can ignore duplicates of the same traversal row
/// only when every aggregate is DISTINCT. Deterministic group keys and
/// aggregate arguments make the duplicate rows identical on every observed
/// column once the unobserved path/edge columns are removed.
bool aggregateAllowsVarlenEndpointPrune(const binder::BoundAggregateOp& agg) {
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
    // First increment: bounded multi-hop traversals with no path predicate /
    // bound-edge-list / OR-filter / inline edge-property filter. These are
    // deliberate guards keeping the pruning DFS semantically equivalent.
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

void pruneRedundantEndpointDistinctNormalization(binder::BoundLogicalOperator& node, const catalog::Catalog& catalog) {
    if (auto* agg = std::get_if<std::unique_ptr<binder::BoundAggregateOp>>(&node); agg && *agg) {
        const auto fact = analyzeVarlenEndpointDistinct(**agg, catalog);
        if (fact) {
            for (const size_t index : fact->redundant_aggregate_indices) {
                if (index < (*agg)->aggregates.size())
                    (*agg)->aggregates[index].distinct = false;
            }
        }
    }
    forEachLogicalChild(node, [&](binder::BoundLogicalOperator& child) {
        pruneRedundantEndpointDistinctNormalization(child, catalog);
    });
}

void annotateVarlenEndpointPrune(binder::BoundLogicalOperator& node, const PlanRefIndex& refs) {
    if (auto* agg = std::get_if<std::unique_ptr<binder::BoundAggregateOp>>(&node); agg && *agg) {
        if (aggregateAllowsVarlenEndpointPrune(**agg)) {
            if (auto* vle = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&(*agg)->child);
                vle && *vle && varlenCanPruneUniqueEndpoints(**vle, refs))
                (*vle)->prune_unique_endpoints = true;
        }
    }
    forEachLogicalChild(node, [&](binder::BoundLogicalOperator& child) { annotateVarlenEndpointPrune(child, refs); });
}

struct RemoveConjunctResult {
    bool removed = false;
    std::optional<binder::BoundExpression> residual;
};

binder::BoundExpression combineAnd(binder::BoundExpression left, binder::BoundExpression right,
                                   const binder::BoundBinaryOp& like) {
    auto bin = std::make_unique<binder::BoundBinaryOp>();
    bin->op = cypher::BinaryOperator::AND;
    bin->left = std::move(left);
    bin->right = std::move(right);
    bin->result_type = like.result_type;
    bin->fallback_fn = like.fallback_fn;
    return binder::BoundExpression(std::move(bin));
}

/// Remove the top-level AND conjunct at `target`, cloning the residual
/// predicate. Returns `removed=false` when `target` is not in the predicate.
RemoveConjunctResult removeConjunct(const binder::BoundExpression& expr, const binder::BoundExpression* target) {
    if (&expr == target)
        return {true, std::nullopt};
    const auto* bin = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&expr);
    if (bin && *bin && (*bin)->op == cypher::BinaryOperator::AND) {
        RemoveConjunctResult left = removeConjunct((*bin)->left, target);
        RemoveConjunctResult right = removeConjunct((*bin)->right, target);
        if (!left.removed && !right.removed)
            return {false, cloneBoundExpression(expr)};
        if (!left.residual)
            return {true, std::move(right.residual)};
        if (!right.residual)
            return {true, std::move(left.residual)};
        return {true, combineAnd(std::move(*left.residual), std::move(*right.residual), **bin)};
    }
    return {false, cloneBoundExpression(expr)};
}

bool tryPruneTautologicalPathPatternFilter(binder::BoundLogicalOperator& node, const PlanRefIndex& refs) {
    auto* filter_holder = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&node);
    if (filter_holder == nullptr || !*filter_holder)
        return false;
    auto& filter = **filter_holder;
    const auto fact = proveVarlenPathPatternQuantifierTautology(filter, filter.child);
    if (!fact)
        return false;
    if (refs.correlation_refs.count(fact->list_column) != 0)
        return false;
    const auto slot_it = refs.slot_refs.find(fact->list_slot);
    if (slot_it == refs.slot_refs.end() || slot_it->second != 1)
        return false;
    const auto name_it = refs.expr_refs.find(fact->list_column);
    if (name_it == refs.expr_refs.end() || name_it->second != 1)
        return false;
    auto* apply_holder = std::get_if<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(&filter.child);
    if (apply_holder == nullptr || !*apply_holder)
        return false;
    RemoveConjunctResult removal = removeConjunct(filter.predicate, fact->tautological_conjunct);
    if (!removal.removed)
        return false;
    binder::BoundLogicalOperator replacement = std::move((*apply_holder)->left);
    if (removal.residual) {
        filter.predicate = std::move(*removal.residual);
        filter.child = std::move(replacement);
    } else {
        node = std::move(replacement);
    }
    return true;
}

void pruneTautologicalPathPatternFilters(binder::BoundLogicalOperator& node, const PlanRefIndex& refs) {
    tryPruneTautologicalPathPatternFilter(node, refs);
    forEachLogicalChild(node,
                        [&](binder::BoundLogicalOperator& child) { pruneTautologicalPathPatternFilters(child, refs); });
}

} // namespace

void AnnotateVarlenPathTopologyNormalization::apply(binder::BoundLogicalOperator& root,
                                                    NormalizationContext& /*ctx*/) const {
    if (std::getenv(config::kEnvVlePathTopologyOff) != nullptr)
        return;
    const PlanRefIndex refs = collectPlanRefs(root);
    if (!refs.complete)
        return;
    annotateVarlenPathTopology(root, refs);
}

void PruneVarlenPathPatternQuantifierNormalization::apply(binder::BoundLogicalOperator& root,
                                                          NormalizationContext& /*ctx*/) const {
    if (std::getenv(config::kEnvVlePathPatternQuantifierOff) != nullptr)
        return;
    const PlanRefIndex refs = collectPlanRefs(root);
    if (!refs.complete)
        return;
    pruneTautologicalPathPatternFilters(root, refs);
}

void AnnotateVarlenEndpointPruneNormalization::apply(binder::BoundLogicalOperator& root,
                                                     NormalizationContext& /*ctx*/) const {
    if (std::getenv(config::kEnvVleEndpointPruneOff) != nullptr)
        return;
    const PlanRefIndex refs = collectPlanRefs(root);
    if (!refs.complete)
        return;
    annotateVarlenEndpointPrune(root, refs);
}

void PruneRedundantVarlenEndpointDistinctNormalization::apply(binder::BoundLogicalOperator& root,
                                                              NormalizationContext& /*ctx*/) const {
    if (catalog_ == nullptr || std::getenv(config::kEnvVleGroupedDistinctOff) != nullptr)
        return;
    pruneRedundantEndpointDistinctNormalization(root, *catalog_);
}

} // namespace optimizer
} // namespace eugraph
