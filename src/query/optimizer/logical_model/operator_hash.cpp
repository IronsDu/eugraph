#include "query/optimizer/logical_model/operator_hash.hpp"
#include "query/planner/logical_plan/operator/bound_index_probe_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_index_probe_op.hpp"

#include "query/dataset/row.hpp"
#include "query/function/function_def.hpp"
#include "query/parser/ast.hpp"
#include "query/planner/bound_expression/bound_expression.hpp"
#include "query/planner/bound_type.hpp"
#include "query/planner/logical_plan/operator/bound_aggregate_op.hpp"
#include "query/planner/logical_plan/operator/bound_binary_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_call_op.hpp"
#include "query/planner/logical_plan/operator/bound_correlated_source_op.hpp"
#include "query/planner/logical_plan/operator/bound_create_edge_op.hpp"
#include "query/planner/logical_plan/operator/bound_create_node_op.hpp"
#include "query/planner/logical_plan/operator/bound_delete_op.hpp"
#include "query/planner/logical_plan/operator/bound_distinct_op.hpp"
#include "query/planner/logical_plan/operator/bound_expand_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_foreach_op.hpp"
#include "query/planner/logical_plan/operator/bound_index_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_left_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_limit_op.hpp"
#include "query/planner/logical_plan/operator/bound_merge_op.hpp"
#include "query/planner/logical_plan/operator/bound_path_build_op.hpp"
#include "query/planner/logical_plan/operator/bound_path_count_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_apply_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_fork_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_remove_op.hpp"
#include "query/planner/logical_plan/operator/bound_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_semi_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_set_op.hpp"
#include "query/planner/logical_plan/operator/bound_singleton_op.hpp"
#include "query/planner/logical_plan/operator/bound_skip_op.hpp"
#include "query/planner/logical_plan/operator/bound_sort_op.hpp"
#include "query/planner/logical_plan/operator/bound_union_op.hpp"
#include "query/planner/logical_plan/operator/bound_unwind_op.hpp"
#include "query/planner/logical_plan/operator/bound_varlen_expand_op.hpp"
#include "query/planner/logical_plan/operator/join_type.hpp"

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

namespace eugraph {
namespace optimizer {
namespace {

template <typename> inline constexpr bool kAlwaysFalse = false;

uint64_t combine(uint64_t seed, uint64_t v) {
    // FNV-1a
    return (seed ^ v) * 1099511628211ULL;
}

uint64_t hashBytes(uint64_t seed, const std::string& s) {
    for (unsigned char c : s)
        seed = combine(seed, c);
    return seed;
}

uint64_t hashBytes(uint64_t seed, const char* data, size_t n) {
    for (size_t i = 0; i < n; ++i)
        seed = combine(seed, static_cast<unsigned char>(data[i]));
    return seed;
}

template <typename T> uint64_t hashScalar(uint64_t seed, const T& v) {
    return combine(seed, static_cast<uint64_t>(std::hash<T>{}(v)));
}

uint64_t hashBoundType(uint64_t seed, const binder::BoundType& t) {
    seed = combine(seed, static_cast<uint64_t>(t.kind));
    if (t.element_type)
        seed = hashBoundType(seed, *t.element_type);
    if (t.map_value_type)
        seed = hashBoundType(seed, *t.map_value_type);
    return seed;
}

// PropertyValue (graph_types.hpp) is a variant of primitives + vectors.
uint64_t hashPropertyValue(uint64_t seed, const PropertyValue& v) {
    seed = combine(seed, static_cast<uint64_t>(v.index()));
    std::visit(
        [&seed](const auto& x) {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, std::monostate>) {
                return;
            } else if constexpr (std::is_same_v<T, bool>) {
                seed = combine(seed, x ? 1u : 0u);
            } else if constexpr (std::is_same_v<T, int64_t>) {
                seed = combine(seed, static_cast<uint64_t>(x));
            } else if constexpr (std::is_same_v<T, double>) {
                seed = hashScalar(seed, x);
            } else if constexpr (std::is_same_v<T, std::string>) {
                seed = hashBytes(seed, x);
            } else if constexpr (std::is_same_v<T, DateTimeValue> || std::is_same_v<T, TimeValue> ||
                                 std::is_same_v<T, DurationValue>) {
                seed = hashBytes(seed, reinterpret_cast<const char*>(&x), sizeof(x));
            } else {
                // vector<T>
                for (const auto& e : x) {
                    if constexpr (std::is_same_v<typename T::value_type, int64_t>)
                        seed = combine(seed, static_cast<uint64_t>(e));
                    else if constexpr (std::is_same_v<typename T::value_type, double>)
                        seed = hashScalar(seed, e);
                    else if constexpr (std::is_same_v<typename T::value_type, std::string>)
                        seed = hashBytes(seed, e);
                    else
                        seed = hashBytes(seed, reinterpret_cast<const char*>(&e), sizeof(e));
                }
            }
        },
        v);
    return seed;
}

uint64_t hashValue(uint64_t seed, const Value& v) {
    seed = combine(seed, static_cast<uint64_t>(v.index()));
    std::visit(
        [&seed](const auto& x) {
            using T = std::decay_t<decltype(x)>;
            if constexpr (std::is_same_v<T, std::monostate>) {
                return;
            } else if constexpr (std::is_same_v<T, bool>) {
                seed = combine(seed, x ? 1u : 0u);
            } else if constexpr (std::is_same_v<T, int64_t>) {
                seed = combine(seed, static_cast<uint64_t>(x));
            } else if constexpr (std::is_same_v<T, double>) {
                seed = hashScalar(seed, x);
            } else if constexpr (std::is_same_v<T, std::string>) {
                seed = hashBytes(seed, x);
            } else if constexpr (std::is_same_v<T, VertexValuePtr>) {
                // 打包后实体在 Value 里是持有式；此前写成 VertexValue/EdgeValue，
                // 分支永远不成立 → 实体的 DISTINCT / 分组 / join 全部落到下面的兜底。
                if (x)
                    seed = combine(seed, x->id);
            } else if constexpr (std::is_same_v<T, EdgeValuePtr>) {
                if (x) {
                    seed = combine(seed, x->id);
                    seed = combine(seed, x->src_id);
                    seed = combine(seed, x->dst_id);
                    seed = combine(seed, static_cast<uint64_t>(x->label_id));
                }
            } else {
                // PathValue / ListValue / MapValue / temporal
                // Use the existing operator==. We don't deep-hash these — they
                // rarely appear in BoundExpression at plan time, and full
                // deep hashing is out of scope for the optimizer's dedup.
                seed = combine(seed, 0);
            }
        },
        v);
    return seed;
}

uint64_t hashOptExpr(uint64_t seed, const std::optional<binder::BoundExpression>& e) {
    seed = combine(seed, e.has_value() ? 1u : 0u);
    if (e)
        seed = combine(seed, hashBoundExpression(*e));
    return seed;
}

uint64_t hashSetItem(uint64_t seed, const binder::BoundSetOp::SetItem& it) {
    seed = combine(seed, static_cast<uint64_t>(it.kind));
    seed = hashBytes(seed, it.target_variable);
    seed = combine(seed, it.target_slot);
    seed = hashBytes(seed, it.prop_name);
    seed = hashBytes(seed, it.label);
    seed = combine(seed, it.prop_id.has_value() ? static_cast<uint64_t>(*it.prop_id) : 0xFFFFu);
    seed = hashOptExpr(seed, it.value_expr);
    seed = combine(seed, it.label_id.has_value() ? static_cast<uint64_t>(*it.label_id) : 0u);
    seed = combine(seed, it.strong_mode ? 1u : 0u);
    seed = combine(seed, it.is_add_assign ? 1u : 0u);
    return seed;
}

} // namespace

uint64_t hashBoundExpression(const binder::BoundExpression& expr) {
    uint64_t seed = 14695981039346656037ULL;
    seed = combine(seed, expr.index());
    std::visit(
        [&seed](const auto& val) {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, binder::BoundLiteral>) {
                seed = hashValue(seed, val.value);
                seed = hashBoundType(seed, val.type);
            } else if constexpr (std::is_same_v<T, binder::BoundColumnRef>) {
                seed = combine(seed, val.column_index);
                seed = combine(seed, val.slot_id);
                seed = combine(seed, val.scope_id);
                seed = hashBytes(seed, val.name);
                seed = hashBoundType(seed, val.type);
            } else if constexpr (std::is_same_v<T, binder::BoundVariableRef>) {
                seed = hashBytes(seed, val.name);
                seed = hashBoundType(seed, val.type);
            } else if constexpr (std::is_same_v<T, binder::BoundParameter>) {
                seed = hashBytes(seed, val.name);
                seed = hashBoundType(seed, val.expected_type);
            } else if constexpr (std::is_same_v<T, binder::BoundPatternComprehension>) {
                seed = combine(seed, val.output_slot);
                seed = hashBytes(seed, val.output_name);
                seed = hashBoundType(seed, val.result_type);
                seed = hashScalar(seed, reinterpret_cast<uintptr_t>(val.ast));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryOp>>) {
                if (!val)
                    return;
                seed = combine(seed, static_cast<uint64_t>(val->op));
                seed = combine(seed, hashBoundExpression(val->left));
                seed = combine(seed, hashBoundExpression(val->right));
                seed = hashBoundType(seed, val->result_type);
                // fallback_fn is determined by op — skip
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnaryOp>>) {
                if (!val)
                    return;
                seed = combine(seed, static_cast<uint64_t>(val->op));
                seed = combine(seed, hashBoundExpression(val->operand));
                seed = hashBoundType(seed, val->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                if (!val)
                    return;
                // func_def: registry singleton — pointer identity is stable
                seed = hashScalar(seed, reinterpret_cast<uintptr_t>(val->func_def));
                for (const auto& a : val->args)
                    seed = combine(seed, hashBoundExpression(a));
                seed = hashBoundType(seed, val->return_type);
                seed = combine(seed, val->distinct ? 1u : 0u);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundList>>) {
                if (!val)
                    return;
                for (const auto& e : val->elements)
                    seed = combine(seed, hashBoundExpression(e));
                seed = hashBoundType(seed, val->element_type);
                seed = hashBoundType(seed, val->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMap>>) {
                if (!val)
                    return;
                for (const auto& [k, v] : val->entries) {
                    seed = hashBytes(seed, k);
                    seed = combine(seed, hashBoundExpression(v));
                }
                seed = hashBoundType(seed, val->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCase>>) {
                if (!val)
                    return;
                seed = hashOptExpr(seed, val->subject);
                for (const auto& [w, t] : val->when_thens) {
                    seed = combine(seed, hashBoundExpression(w));
                    seed = combine(seed, hashBoundExpression(t));
                }
                seed = hashOptExpr(seed, val->else_expr);
                seed = hashBoundType(seed, val->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSubscript>>) {
                if (!val)
                    return;
                seed = combine(seed, hashBoundExpression(val->list));
                seed = combine(seed, hashBoundExpression(val->index));
                seed = hashBoundType(seed, val->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSlice>>) {
                if (!val)
                    return;
                seed = combine(seed, hashBoundExpression(val->list));
                seed = hashOptExpr(seed, val->from);
                seed = hashOptExpr(seed, val->to);
                seed = hashBoundType(seed, val->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>>) {
                if (!val)
                    return;
                seed = combine(seed, hashBoundExpression(val->object));
                seed = hashBytes(seed, val->property);
                seed = hashBoundType(seed, val->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                if (!val)
                    return;
                seed = hashBytes(seed, val->property_name);
                seed = combine(seed, static_cast<uint64_t>(val->strong_mode));
                seed = combine(seed, hashBoundExpression(val->object));
                for (const auto& c : val->candidates) {
                    seed = combine(seed, static_cast<uint64_t>(c.label_id));
                    seed = combine(seed, static_cast<uint64_t>(c.prop_id));
                    seed = hashBoundType(seed, c.type);
                }
                seed = hashBoundType(seed, val->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLabelCast>>) {
                if (!val)
                    return;
                seed = combine(seed, hashBoundExpression(val->object));
                seed = combine(seed, static_cast<uint64_t>(val->label_id));
                seed = hashBoundType(seed, val->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAllExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundAnyExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundNoneExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSingleExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundListComprehension>>) {
                if (!val)
                    return;
                seed = hashBytes(seed, val->variable);
                seed = combine(seed, val->loop_column_index);
                seed = combine(seed, hashBoundExpression(val->list_expr));
                seed = hashOptExpr(seed, val->where_pred);
                seed = hashBoundType(seed, val->result_type);
                if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundListComprehension>>)
                    seed = combine(seed, hashBoundExpression(val->projection));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundReduceExpr>>) {
                if (!val)
                    return;
                seed = hashBytes(seed, val->accumulator);
                seed = combine(seed, val->accumulator_column_index);
                seed = combine(seed, val->accumulator_slot);
                seed = hashBytes(seed, val->variable);
                seed = combine(seed, val->loop_column_index);
                seed = combine(seed, val->loop_slot);
                seed = combine(seed, val->index_slot);
                seed = combine(seed, hashBoundExpression(val->init));
                seed = combine(seed, hashBoundExpression(val->list_expr));
                seed = combine(seed, hashBoundExpression(val->expr));
                seed = hashBoundType(seed, val->result_type);
            } else {
                static_assert(kAlwaysFalse<T>, "Unhandled BoundExpression variant in hashBoundExpression");
            }
        },
        expr);
    return seed;
}

namespace {

// IndexProbe descriptor content. Shared by BoundIndexProbeOp (logical leaf) and
// BoundIndexProbeJoinOp (its inline probe mirror) so the two hash branches
// cannot drift apart; a stale mirror would let two different access paths
// dedup into one memo group.
uint64_t hashIndexProbe(uint64_t seed, const binder::BoundIndexProbeOp& p) {
    seed = hashBytes(seed, p.source_variable);
    seed = hashBytes(seed, p.target_variable);
    seed = combine(seed, static_cast<uint64_t>(p.target_slot_id));
    seed = hashBytes(seed, p.edge_variable);
    seed = hashBytes(seed, p.index_property_name);
    for (auto l : p.edge_label_ids)
        seed = combine(seed, static_cast<uint64_t>(l));
    for (auto l : p.target_label_ids)
        seed = combine(seed, static_cast<uint64_t>(l));
    seed = combine(seed, static_cast<uint64_t>(p.direction));
    seed = combine(seed, p.index_id);
    seed = combine(seed, p.index_prop);
    if (p.equality)
        seed = hashPropertyValue(seed, *p.equality);
    if (p.lower)
        seed = hashPropertyValue(seed, *p.lower);
    if (p.upper)
        seed = hashPropertyValue(seed, *p.upper);
    seed = combine(seed, (p.lower_inclusive ? 1u : 0u) | (p.upper_inclusive ? 2u : 0u));
    seed = combine(seed, p.reverse_scan ? 1u : 0u);
    seed = combine(seed, p.require_probe_stream ? 1u : 0u);
    return seed;
}

} // namespace

uint64_t hashBoundLogicalOperator(const binder::BoundLogicalOperator& op) {
    uint64_t seed = 14695981039346656037ULL;
    seed = combine(seed, op.index());
    std::visit(
        [&seed](const auto& val) {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, binder::BoundSingletonOp>) {
                return;
            } else if constexpr (std::is_same_v<T, binder::BoundCorrelatedSourceOp>) {
                for (const auto& v : val.variables)
                    seed = hashBytes(seed, v);
                for (const auto& t : val.types)
                    seed = hashBoundType(seed, t);
                for (auto c : val.column_indices)
                    seed = combine(seed, c);
                for (auto sid : val.slot_ids)
                    seed = combine(seed, sid);
            } else if constexpr (std::is_same_v<T, binder::BoundScanOp>) {
                seed = hashBytes(seed, val.variable);
                seed = combine(seed, val.column_index);
                seed = combine(seed, val.slot_id);
            } else if constexpr (std::is_same_v<T, binder::BoundLabelScanOp>) {
                seed = hashBytes(seed, val.variable);
                seed = combine(seed, val.column_index);
                seed = combine(seed, val.slot_id);
                for (auto l : val.label_ids)
                    seed = combine(seed, static_cast<uint64_t>(l));
                for (const auto& n : val.label_names)
                    seed = hashBytes(seed, n);
                seed = combine(seed, val.index_scan ? 1 : 0);
                seed = combine(seed, val.reverse_scan ? 1 : 0);
                seed = combine(seed, val.index_prefix ? 1 : 0);
                seed = combine(seed, val.index_id);
                seed = combine(seed, static_cast<uint64_t>(std::hash<double>{}(val.cost_cardinality_hint)));
                for (auto p : val.index_prop_ids)
                    seed = combine(seed, p);
                for (const auto& v : val.index_eq_values)
                    seed = hashPropertyValue(seed, v);
                if (val.index_lower)
                    seed = hashPropertyValue(seed, *val.index_lower);
                if (val.index_upper)
                    seed = hashPropertyValue(seed, *val.index_upper);
                seed = combine(seed, (val.index_lower_inclusive ? 1 : 0) | (val.index_upper_inclusive ? 2 : 0));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeJoinOp>>) {
                if (!val)
                    return;
                // Child groups are hashed by Memo::computeHash; only the probe
                // descriptor is operator content here.
                seed = hashIndexProbe(seed, val->probe);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeOp>>) {
                if (!val)
                    return;
                seed = hashIndexProbe(seed, *val);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>>) {
                if (!val)
                    return;
                seed = combine(seed, static_cast<uint64_t>(val->uniqueness_scope));
                seed = combine(seed, hashBoundExpression(val->predicate));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                if (!val)
                    return;
                for (const auto& it : val->items) {
                    seed = combine(seed, hashBoundExpression(it.expr));
                    seed = hashBytes(seed, it.alias);
                    seed = hashBoundType(seed, it.result_type);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>>) {
                if (!val)
                    return;
                for (const auto& gk : val->group_keys)
                    seed = combine(seed, hashBoundExpression(gk));
                for (const auto& a : val->aggregates) {
                    seed = hashBytes(seed, a.function_name);
                    for (const auto& arg : a.arguments)
                        seed = combine(seed, hashBoundExpression(arg));
                    seed = hashBytes(seed, a.alias);
                    seed = hashBoundType(seed, a.result_type);
                    seed = hashScalar(seed, reinterpret_cast<uintptr_t>(a.func_def));
                    seed = combine(seed, a.distinct ? 1u : 0u);
                    seed = combine(seed, a.is_internal ? 1u : 0u);
                    seed = combine(seed, a.keeps_nulls ? 1u : 0u);
                }
                for (const auto& n : val->output_names)
                    seed = hashBytes(seed, n);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>>) {
                if (!val)
                    return;
                for (const auto& it : val->items) {
                    seed = combine(seed, hashBoundExpression(it.expr));
                    seed = combine(seed, static_cast<uint64_t>(it.direction));
                }
                if (val->top_n) {
                    seed = combine(seed, val->top_n->capacity);
                    seed = combine(seed, val->top_n->offset);
                }
                seed = combine(seed, val->input_ordered ? 1u : 0u);
                seed = combine(seed, val->input_ordered_prefix ? 1u : 0u);
                seed = combine(seed, val->ordered_probe_verified ? 1u : 0u);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSkipOp>>) {
                if (!val)
                    return;
                seed = combine(seed, static_cast<uint64_t>(val->constant.value_or(-1)));
                if (val->expr)
                    seed = combine(seed, hashBoundExpression(*val->expr));
                seed = combine(seed, val->absorbed_by_top_n ? 1u : 0u);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLimitOp>>) {
                if (!val)
                    return;
                seed = combine(seed, static_cast<uint64_t>(val->constant.value_or(-1)));
                if (val->expr)
                    seed = combine(seed, hashBoundExpression(*val->expr));
                seed = combine(seed, val->absorbed_by_top_n ? 1u : 0u);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDistinctOp>>) {
                return;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                if (!val)
                    return;
                seed = hashBytes(seed, val->src_variable);
                seed = combine(seed, val->src_column_index);
                seed = combine(seed, val->src_slot_id);
                seed = hashBytes(seed, val->edge_variable);
                seed = combine(seed, val->edge_column_index);
                seed = combine(seed, val->edge_slot_id);
                seed = hashBytes(seed, val->dst_variable);
                seed = combine(seed, val->dst_column_index);
                seed = combine(seed, val->dst_slot_id);
                for (auto l : val->edge_label_ids)
                    seed = combine(seed, static_cast<uint64_t>(l));
                seed = combine(seed, val->all_edge_labels ? 1u : 0u);
                seed = combine(seed, static_cast<uint64_t>(val->direction));
                for (auto l : val->dst_label_ids)
                    seed = combine(seed, static_cast<uint64_t>(l));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                if (!val)
                    return;
                seed = hashBytes(seed, val->src_variable);
                seed = combine(seed, val->src_column_index);
                seed = combine(seed, val->src_slot_id);
                seed = combine(seed, static_cast<uint64_t>(std::hash<double>{}(val->cost_cardinality_hint)));
                seed = hashBytes(seed, val->dst_variable);
                seed = combine(seed, val->dst_column_index);
                seed = combine(seed, val->dst_slot_id);
                for (auto l : val->edge_label_ids)
                    seed = combine(seed, static_cast<uint64_t>(l));
                seed = combine(seed, val->all_edge_labels ? 1u : 0u);
                seed = combine(seed, static_cast<uint64_t>(val->direction));
                seed = combine(seed, static_cast<uint64_t>(val->min_hops));
                seed = combine(seed, static_cast<uint64_t>(val->max_hops));
                for (auto l : val->dst_label_ids)
                    seed = combine(seed, static_cast<uint64_t>(l));
                seed = hashBytes(seed, val->path_variable);
                seed = combine(seed, val->path_column_index);
                seed = combine(seed, val->path_handled_by_varlen ? 1u : 0u);
                seed = combine(seed, val->path_topology_only ? 1u : 0u);
                seed = combine(seed, val->edge_list_unused ? 1u : 0u);
                seed = combine(seed, val->prune_unique_endpoints ? 1u : 0u);
                seed = combine(seed, val->path_node_loop_column);
                seed = combine(seed, val->path_node_intermediate_only ? 1u : 0u);
                if (val->path_node_predicate)
                    seed = combine(seed, hashBoundExpression(*val->path_node_predicate));
                seed = combine(seed, val->shortest_path ? 1u : 0u);
                seed = combine(seed, val->all_shortest_paths ? 1u : 0u);
                seed = combine(seed, val->dst_label_missing ? 1u : 0u);
                seed = combine(seed, val->anchor_at_destination ? 1u : 0u);
                seed = hashBytes(seed, val->edge_variable);
                seed = combine(seed, val->edge_column_index);
                seed = combine(seed, val->edge_slot_id);
                seed = combine(seed, val->edge_variable_internal ? 1u : 0u);
                seed = combine(seed, val->bound_edge_list ? 1u : 0u);
                seed = combine(seed, val->bound_edge_list_col_index);
                seed = hashBytes(seed, val->prev_edge_var);
                seed = combine(seed, val->prev_edge_col_index);
                seed = combine(seed, val->src_filter_index_id);
                seed = hashPropertyValue(seed, val->src_filter_value);
                seed = combine(seed, val->dst_filter_index_id);
                seed = hashPropertyValue(seed, val->dst_filter_value);
                for (const auto& [lid, pids] : val->edge_prop_filters) {
                    seed = combine(seed, static_cast<uint64_t>(lid));
                    for (const auto& [pid, pv] : pids) {
                        seed = combine(seed, pid);
                        seed = hashPropertyValue(seed, pv);
                    }
                }
                for (const auto& [lid, filters] : val->edge_prop_filter_exprs) {
                    seed = combine(seed, static_cast<uint64_t>(lid));
                    for (const auto& [pid, expr] : filters) {
                        seed = combine(seed, pid);
                        if (expr)
                            seed = combine(seed, hashBoundExpression(*expr));
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPathCountOp>>) {
                if (!val)
                    return;
                seed = hashBytes(seed, val->source_variable);
                seed = hashBytes(seed, val->dst_variable);
                for (const auto& name : val->previous_edge_variables)
                    seed = hashBytes(seed, name);
                for (auto lid : val->edge_label_ids)
                    seed = combine(seed, static_cast<uint64_t>(lid));
                for (auto lid : val->dst_label_ids)
                    seed = combine(seed, static_cast<uint64_t>(lid));
                seed = combine(seed, val->edge_reuse_impossible ? 1u : 0u);
                seed = combine(seed, static_cast<uint64_t>(val->direction));
                seed = hashBytes(seed, val->output_name);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPathBuildOp>>) {
                if (!val)
                    return;
                seed = hashBytes(seed, val->path_variable);
                seed = combine(seed, val->path_column_index);
                for (const auto& ev : val->element_variables)
                    seed = hashBytes(seed, ev);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>>) {
                if (!val)
                    return;
                seed = combine(seed, hashBoundExpression(val->list_expr));
                seed = hashBytes(seed, val->variable);
                seed = combine(seed, val->variable_slot_id);
                seed = combine(seed, val->variable_column_index);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>>) {
                if (!val)
                    return;
                seed = combine(seed, hashBoundExpression(val->list_expr));
                seed = hashBytes(seed, val->variable);
                seed = hashBoundType(seed, val->element_type);
                seed = combine(seed, val->element_column);
                for (uint32_t col : val->input_columns)
                    seed = combine(seed, col);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCallOp>>) {
                if (!val)
                    return;
                seed = hashBytes(seed, val->procedure_name);
                for (const auto& arg : val->arguments)
                    seed = combine(seed, hashBoundExpression(arg));
                for (const auto& yi : val->yield_items)
                    seed = hashBytes(seed, yi);
                for (const auto& n : val->output_names)
                    seed = hashBytes(seed, n);
                for (const auto& t : val->output_types)
                    seed = hashBoundType(seed, t);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                if (!val)
                    return;
                seed = hashBytes(seed, val->variable);
                seed = combine(seed, val->variable_slot);
                for (auto l : val->label_ids)
                    seed = combine(seed, static_cast<uint64_t>(l));
                for (const auto& n : val->label_names)
                    seed = hashBytes(seed, n);
                for (const auto& [lid, props] : val->label_properties) {
                    seed = combine(seed, static_cast<uint64_t>(lid));
                    for (const auto& [pid, expr] : props) {
                        seed = combine(seed, pid);
                        seed = combine(seed, hashBoundExpression(expr));
                    }
                }
                for (const auto& [n, expr] : val->pending_props) {
                    seed = hashBytes(seed, n);
                    seed = combine(seed, hashBoundExpression(expr));
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>>) {
                if (!val)
                    return;
                seed = hashBytes(seed, val->variable);
                seed = combine(seed, val->variable_slot);
                seed = combine(seed, val->label_id.has_value() ? static_cast<uint64_t>(*val->label_id) : 0u);
                if (val->label_name)
                    seed = hashBytes(seed, *val->label_name);
                seed = hashBytes(seed, val->src_variable);
                seed = hashBytes(seed, val->dst_variable);
                for (const auto& [pid, expr] : val->properties) {
                    seed = combine(seed, pid);
                    seed = combine(seed, hashBoundExpression(expr));
                }
                for (const auto& [n, expr] : val->pending_props) {
                    seed = hashBytes(seed, n);
                    seed = combine(seed, hashBoundExpression(expr));
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>>) {
                if (!val)
                    return;
                for (const auto& it : val->items)
                    seed = hashSetItem(seed, it);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundRemoveOp>>) {
                if (!val)
                    return;
                for (const auto& it : val->items) {
                    seed = combine(seed, static_cast<uint64_t>(it.kind));
                    seed = hashBytes(seed, it.target_variable);
                    seed = combine(seed, it.target_slot);
                    seed = hashBytes(seed, it.prop_name);
                    seed = combine(seed, it.prop_id);
                    seed = combine(seed, it.label_id.has_value() ? static_cast<uint64_t>(*it.label_id) : 0u);
                    seed = combine(seed, it.strong_mode ? 1u : 0u);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>>) {
                if (!val)
                    return;
                seed = combine(seed, val->detach ? 1u : 0u);
                for (const auto& t : val->targets) {
                    seed = combine(seed, static_cast<uint64_t>(t.kind.has_value() ? static_cast<int>(*t.kind) : 0));
                    seed = hashBytes(seed, t.variable_name);
                    seed = combine(seed, t.variable_slot);
                    if (t.expr)
                        seed = combine(seed, hashBoundExpression(*t.expr));
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>>) {
                if (!val)
                    return;
                seed = combine(seed, static_cast<uint64_t>(val->join_type));
                seed = hashBytes(seed, val->endpoint_probe_edge_var);
                seed = combine(seed, val->allow_build_spill ? 1u : 0u);
                for (const auto& cond : val->join_conditions)
                    seed = combine(seed, hashBoundExpression(cond));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>>) {
                if (!val)
                    return;
                for (const auto& c : val->correlation) {
                    seed = combine(seed, c.left_slot);
                    seed = combine(seed, c.left_column);
                    seed = hashBytes(seed, c.left_var);
                    seed = combine(seed, c.right_column);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSemiJoinOp>>) {
                if (!val)
                    return;
                for (const auto& [l, r] : val->correlation) {
                    seed = combine(seed, l);
                    seed = combine(seed, r);
                }
                seed = combine(seed, val->anti ? 1u : 0u);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>) {
                if (!val)
                    return;
                for (const auto& c : val->correlation) {
                    seed = combine(seed, c.left_slot);
                    seed = combine(seed, c.left_column);
                    seed = hashBytes(seed, c.left_var);
                    seed = combine(seed, c.right_slot);
                }
                for (const auto& o : val->outputs) {
                    seed = combine(seed, o.slot_id);
                    seed = hashBytes(seed, o.name);
                    seed = hashBoundType(seed, o.element_type);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionForkOp>>) {
                if (!val)
                    return;
                // Sub-plan payloads are child groups, not operator data.
                for (const auto& c : val->correlation) {
                    seed = combine(seed, c.left_slot);
                    seed = combine(seed, c.left_column);
                    seed = hashBytes(seed, c.left_var);
                    seed = combine(seed, c.right_slot);
                }
                seed = combine(seed, val->batch_enabled ? 1u : 0u);
                seed = combine(seed, val->batch_slot_id);
                seed = hashBytes(seed, val->batch_var);
                for (const auto& o : val->outputs) {
                    seed = combine(seed, o.slot_id);
                    seed = hashBytes(seed, o.name);
                    seed = hashBoundType(seed, o.element_type);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnionOp>>) {
                if (!val)
                    return;
                seed = combine(seed, val->all ? 1u : 0u);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>>) {
                if (!val)
                    return;
                if (val->path_variable)
                    seed = hashBytes(seed, *val->path_variable);
                seed = hashBytes(seed, val->start_var);
                seed = combine(seed, val->start_slot);
                seed = combine(seed, val->start_pre_bound ? 1u : 0u);
                for (auto l : val->start_labels)
                    seed = combine(seed, static_cast<uint64_t>(l));
                for (const auto& [pid, expr] : val->start_prop_filters) {
                    seed = combine(seed, pid);
                    seed = combine(seed, hashBoundExpression(expr));
                }
                for (const auto& [n, expr] : val->start_pending_props) {
                    seed = hashBytes(seed, n);
                    seed = combine(seed, hashBoundExpression(expr));
                }
                seed = combine(seed, val->has_relationship ? 1u : 0u);
                seed = hashBytes(seed, val->edge_var);
                seed = combine(seed, val->edge_slot);
                seed = combine(seed, val->edge_label_id.has_value() ? static_cast<uint64_t>(*val->edge_label_id) : 0u);
                if (val->edge_label_name)
                    seed = hashBytes(seed, *val->edge_label_name);
                seed = combine(seed, static_cast<uint64_t>(val->direction));
                for (const auto& [pid, expr] : val->edge_prop_filters) {
                    seed = combine(seed, pid);
                    seed = combine(seed, hashBoundExpression(expr));
                }
                for (const auto& [n, expr] : val->edge_pending_props) {
                    seed = hashBytes(seed, n);
                    seed = combine(seed, hashBoundExpression(expr));
                }
                seed = hashBytes(seed, val->end_var);
                seed = combine(seed, val->end_slot);
                seed = combine(seed, val->end_pre_bound ? 1u : 0u);
                for (auto l : val->end_labels)
                    seed = combine(seed, static_cast<uint64_t>(l));
                for (const auto& [pid, expr] : val->end_prop_filters) {
                    seed = combine(seed, pid);
                    seed = combine(seed, hashBoundExpression(expr));
                }
                for (const auto& [n, expr] : val->end_pending_props) {
                    seed = hashBytes(seed, n);
                    seed = combine(seed, hashBoundExpression(expr));
                }
                for (const auto& item : val->on_create_items)
                    seed = hashSetItem(seed, item);
                for (const auto& item : val->on_match_items)
                    seed = hashSetItem(seed, item);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexJoinOp>>) {
                if (!val)
                    return;
                seed = hashBytes(seed, val->source_variable);
                seed = hashBytes(seed, val->target_variable);
                seed = combine(seed, static_cast<uint64_t>(val->target_label));
                seed = combine(seed, val->index_id);
                seed = combine(seed, val->index_prop);
                seed = hashBytes(seed, val->index_property_name);
                if (val->equality)
                    seed = hashPropertyValue(seed, *val->equality);
                if (val->lower)
                    seed = hashPropertyValue(seed, *val->lower);
                if (val->upper)
                    seed = hashPropertyValue(seed, *val->upper);
                seed = combine(seed, (val->lower_inclusive ? 1u : 0u) | (val->upper_inclusive ? 2u : 0u));
                seed = combine(seed, val->dynamic_key ? 1u : 0u);
                seed = hashBytes(seed, val->dynamic_key_variable);
                seed = combine(seed, val->build_left ? 1u : 0u);
                for (const auto& step : val->chain) {
                    seed = hashBytes(seed, step.src_variable);
                    seed = hashBytes(seed, step.dst_variable);
                    seed = hashBytes(seed, step.edge_variable);
                    for (auto l : step.edge_label_ids)
                        seed = combine(seed, static_cast<uint64_t>(l));
                    seed = combine(seed, static_cast<uint64_t>(step.direction));
                    for (auto l : step.dst_label_ids)
                        seed = combine(seed, static_cast<uint64_t>(l));
                }
            } else {
                static_assert(kAlwaysFalse<T>, "Unhandled BoundLogicalOperator variant in hashBoundLogicalOperator");
            }
        },
        op);
    return seed;
}

} // namespace optimizer
} // namespace eugraph
