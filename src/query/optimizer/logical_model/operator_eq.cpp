#include "query/optimizer/logical_model/operator_eq.hpp"
#include "query/planner/logical_plan/operator/bound_index_probe_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_index_probe_op.hpp"

#include "query/dataset/row.hpp"
#include "query/function/function_def.hpp"
#include "query/parser/ast.hpp"
#include "query/planner/bound_expression/bound_expression.hpp"
#include "query/planner/bound_type.hpp"
#include "query/planner/logical_plan/operator/bound_aggregate_op.hpp"
#include "query/planner/logical_plan/operator/bound_binary_join_op.hpp"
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

#include <optional>
#include <string>
#include <utility>
#include <variant>

namespace eugraph {
namespace optimizer {
namespace {

template <typename> inline constexpr bool kAlwaysFalse = false;

bool eqBoundType(const binder::BoundType& a, const binder::BoundType& b) {
    if (a.kind != b.kind)
        return false;
    if (a.element_type && b.element_type) {
        if (!eqBoundType(*a.element_type, *b.element_type))
            return false;
    } else if (a.element_type || b.element_type) {
        return false;
    }
    if (a.map_value_type && b.map_value_type) {
        if (!eqBoundType(*a.map_value_type, *b.map_value_type))
            return false;
    } else if (a.map_value_type || b.map_value_type) {
        return false;
    }
    return true;
}

bool eqOptExpr(const std::optional<binder::BoundExpression>& a, const std::optional<binder::BoundExpression>& b) {
    if (a.has_value() != b.has_value())
        return false;
    if (!a)
        return true;
    return equalBoundExpression(*a, *b);
}

bool eqSetItem(const binder::BoundSetOp::SetItem& a, const binder::BoundSetOp::SetItem& b) {
    if (a.kind != b.kind)
        return false;
    if (a.target_variable != b.target_variable)
        return false;
    if (a.target_slot != b.target_slot)
        return false;
    if (a.prop_name != b.prop_name)
        return false;
    if (a.label != b.label)
        return false;
    if (a.prop_id != b.prop_id)
        return false;
    if (!eqOptExpr(a.value_expr, b.value_expr))
        return false;
    if (a.label_id != b.label_id)
        return false;
    if (a.strong_mode != b.strong_mode)
        return false;
    return a.is_add_assign == b.is_add_assign;
}

// IndexProbe descriptor equality. Shared by BoundIndexProbeOp and the inline
// probe mirror of BoundIndexProbeJoinOp so the two branches cannot drift; two
// different access paths must never compare equal (memo dedup would collapse
// them into one group).
bool equalIndexProbe(const binder::BoundIndexProbeOp& a, const binder::BoundIndexProbeOp& b) {
    return a.source_variable == b.source_variable && a.target_variable == b.target_variable &&
           a.target_slot_id == b.target_slot_id && a.edge_variable == b.edge_variable &&
           a.edge_label_ids == b.edge_label_ids && a.direction == b.direction &&
           a.target_label_ids == b.target_label_ids && a.index_id == b.index_id && a.index_prop == b.index_prop &&
           a.index_property_name == b.index_property_name && a.equality == b.equality && a.lower == b.lower &&
           a.upper == b.upper && a.lower_inclusive == b.lower_inclusive && a.upper_inclusive == b.upper_inclusive &&
           a.reverse_scan == b.reverse_scan && a.require_probe_stream == b.require_probe_stream;
}

} // namespace

bool equalBoundExpression(const binder::BoundExpression& a, const binder::BoundExpression& b) {
    if (a.index() != b.index())
        return false;
    return std::visit(
        [&b](const auto& av) -> bool {
            using T = std::decay_t<decltype(av)>;
            const auto& bv = std::get<T>(b);
            if constexpr (std::is_same_v<T, binder::BoundLiteral>) {
                return av.value == bv.value && eqBoundType(av.type, bv.type);
            } else if constexpr (std::is_same_v<T, binder::BoundColumnRef>) {
                return av.column_index == bv.column_index && av.slot_id == bv.slot_id && av.scope_id == bv.scope_id &&
                       av.name == bv.name && eqBoundType(av.type, bv.type);
            } else if constexpr (std::is_same_v<T, binder::BoundVariableRef>) {
                return av.name == bv.name && eqBoundType(av.type, bv.type);
            } else if constexpr (std::is_same_v<T, binder::BoundParameter>) {
                return av.name == bv.name && eqBoundType(av.expected_type, bv.expected_type);
            } else if constexpr (std::is_same_v<T, binder::BoundPatternComprehension>) {
                if (av.output_slot != bv.output_slot)
                    return false;
                if (av.output_name != bv.output_name)
                    return false;
                if (!eqBoundType(av.result_type, bv.result_type))
                    return false;
                // ast pointer identity — same AST node means same expression
                return av.ast == bv.ast;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->op != bv->op)
                    return false;
                if (!equalBoundExpression(av->left, bv->left))
                    return false;
                if (!equalBoundExpression(av->right, bv->right))
                    return false;
                return eqBoundType(av->result_type, bv->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnaryOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->op != bv->op)
                    return false;
                if (!equalBoundExpression(av->operand, bv->operand))
                    return false;
                return eqBoundType(av->result_type, bv->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->func_def != bv->func_def)
                    return false;
                if (av->args.size() != bv->args.size())
                    return false;
                for (size_t i = 0; i < av->args.size(); ++i)
                    if (!equalBoundExpression(av->args[i], bv->args[i]))
                        return false;
                if (!eqBoundType(av->return_type, bv->return_type))
                    return false;
                return av->distinct == bv->distinct;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundList>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->elements.size() != bv->elements.size())
                    return false;
                for (size_t i = 0; i < av->elements.size(); ++i)
                    if (!equalBoundExpression(av->elements[i], bv->elements[i]))
                        return false;
                if (!eqBoundType(av->element_type, bv->element_type))
                    return false;
                return eqBoundType(av->result_type, bv->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMap>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->entries.size() != bv->entries.size())
                    return false;
                for (size_t i = 0; i < av->entries.size(); ++i) {
                    if (av->entries[i].first != bv->entries[i].first)
                        return false;
                    if (!equalBoundExpression(av->entries[i].second, bv->entries[i].second))
                        return false;
                }
                return eqBoundType(av->result_type, bv->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCase>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (!eqOptExpr(av->subject, bv->subject))
                    return false;
                if (av->when_thens.size() != bv->when_thens.size())
                    return false;
                for (size_t i = 0; i < av->when_thens.size(); ++i) {
                    if (!equalBoundExpression(av->when_thens[i].first, bv->when_thens[i].first))
                        return false;
                    if (!equalBoundExpression(av->when_thens[i].second, bv->when_thens[i].second))
                        return false;
                }
                if (!eqOptExpr(av->else_expr, bv->else_expr))
                    return false;
                return eqBoundType(av->result_type, bv->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSubscript>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (!equalBoundExpression(av->list, bv->list))
                    return false;
                if (!equalBoundExpression(av->index, bv->index))
                    return false;
                return eqBoundType(av->result_type, bv->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSlice>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (!equalBoundExpression(av->list, bv->list))
                    return false;
                if (!eqOptExpr(av->from, bv->from))
                    return false;
                if (!eqOptExpr(av->to, bv->to))
                    return false;
                return eqBoundType(av->result_type, bv->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (!equalBoundExpression(av->object, bv->object))
                    return false;
                if (av->property != bv->property)
                    return false;
                return eqBoundType(av->result_type, bv->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->property_name != bv->property_name)
                    return false;
                if (av->strong_mode != bv->strong_mode)
                    return false;
                if (!equalBoundExpression(av->object, bv->object))
                    return false;
                if (av->candidates.size() != bv->candidates.size())
                    return false;
                for (size_t i = 0; i < av->candidates.size(); ++i) {
                    if (av->candidates[i].label_id != bv->candidates[i].label_id)
                        return false;
                    if (av->candidates[i].prop_id != bv->candidates[i].prop_id)
                        return false;
                    if (!eqBoundType(av->candidates[i].type, bv->candidates[i].type))
                        return false;
                }
                return eqBoundType(av->result_type, bv->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLabelCast>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (!equalBoundExpression(av->object, bv->object))
                    return false;
                if (av->label_id != bv->label_id)
                    return false;
                return eqBoundType(av->result_type, bv->result_type);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAllExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundAnyExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundNoneExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSingleExpr>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundListComprehension>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->variable != bv->variable)
                    return false;
                if (av->loop_column_index != bv->loop_column_index)
                    return false;
                if (!equalBoundExpression(av->list_expr, bv->list_expr))
                    return false;
                if (!eqOptExpr(av->where_pred, bv->where_pred))
                    return false;
                if (!eqBoundType(av->result_type, bv->result_type))
                    return false;
                if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundListComprehension>>)
                    return equalBoundExpression(av->projection, bv->projection);
                return true;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundReduceExpr>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->accumulator != bv->accumulator ||
                    av->accumulator_column_index != bv->accumulator_column_index ||
                    av->accumulator_slot != bv->accumulator_slot || av->variable != bv->variable ||
                    av->loop_column_index != bv->loop_column_index || av->loop_slot != bv->loop_slot ||
                    av->index_slot != bv->index_slot)
                    return false;
                if (!equalBoundExpression(av->init, bv->init) || !equalBoundExpression(av->list_expr, bv->list_expr) ||
                    !equalBoundExpression(av->expr, bv->expr))
                    return false;
                return eqBoundType(av->result_type, bv->result_type);
            } else {
                static_assert(kAlwaysFalse<T>, "Unhandled BoundExpression variant in equalBoundExpression");
            }
        },
        a);
}

bool equalBoundLogicalOperator(const binder::BoundLogicalOperator& a, const binder::BoundLogicalOperator& b) {
    if (a.index() != b.index())
        return false;
    return std::visit(
        [&b](const auto& av) -> bool {
            using T = std::decay_t<decltype(av)>;
            const auto& bv = std::get<T>(b);
            if constexpr (std::is_same_v<T, binder::BoundSingletonOp>) {
                return true;
            } else if constexpr (std::is_same_v<T, binder::BoundCorrelatedSourceOp>) {
                if (av.variables != bv.variables)
                    return false;
                if (av.types.size() != bv.types.size())
                    return false;
                for (size_t i = 0; i < av.types.size(); ++i)
                    if (!eqBoundType(av.types[i], bv.types[i]))
                        return false;
                return av.column_indices == bv.column_indices && av.slot_ids == bv.slot_ids;
            } else if constexpr (std::is_same_v<T, binder::BoundScanOp>) {
                if (av.variable != bv.variable)
                    return false;
                if (av.column_index != bv.column_index)
                    return false;
                return av.slot_id == bv.slot_id;
            } else if constexpr (std::is_same_v<T, binder::BoundLabelScanOp>) {
                if (av.variable != bv.variable)
                    return false;
                if (av.column_index != bv.column_index)
                    return false;
                if (av.slot_id != bv.slot_id)
                    return false;
                if (av.label_ids != bv.label_ids)
                    return false;
                if (av.label_names != bv.label_names)
                    return false;
                return av.index_scan == bv.index_scan && av.reverse_scan == bv.reverse_scan &&
                       av.index_prefix == bv.index_prefix && av.index_id == bv.index_id &&
                       av.cost_cardinality_hint == bv.cost_cardinality_hint && av.index_prop_ids == bv.index_prop_ids &&
                       av.index_eq_values == bv.index_eq_values && av.index_lower == bv.index_lower &&
                       av.index_upper == bv.index_upper && av.index_lower_inclusive == bv.index_lower_inclusive &&
                       av.index_upper_inclusive == bv.index_upper_inclusive;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeJoinOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                // Child groups are compared by the caller; the inline anchor is
                // only tree transport and must not affect equivalence.
                return equalIndexProbe(av->probe, bv->probe);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                return equalIndexProbe(*av, *bv);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->uniqueness_scope != bv->uniqueness_scope)
                    return false;
                return equalBoundExpression(av->predicate, bv->predicate);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->items.size() != bv->items.size())
                    return false;
                for (size_t i = 0; i < av->items.size(); ++i) {
                    if (!equalBoundExpression(av->items[i].expr, bv->items[i].expr))
                        return false;
                    if (av->items[i].alias != bv->items[i].alias)
                        return false;
                    if (!eqBoundType(av->items[i].result_type, bv->items[i].result_type))
                        return false;
                }
                return true;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->group_keys.size() != bv->group_keys.size())
                    return false;
                for (size_t i = 0; i < av->group_keys.size(); ++i)
                    if (!equalBoundExpression(av->group_keys[i], bv->group_keys[i]))
                        return false;
                if (av->aggregates.size() != bv->aggregates.size())
                    return false;
                for (size_t i = 0; i < av->aggregates.size(); ++i) {
                    const auto& x = av->aggregates[i];
                    const auto& y = bv->aggregates[i];
                    if (x.function_name != y.function_name)
                        return false;
                    if (x.arguments.size() != y.arguments.size())
                        return false;
                    for (size_t k = 0; k < x.arguments.size(); ++k)
                        if (!equalBoundExpression(x.arguments[k], y.arguments[k]))
                            return false;
                    if (x.alias != y.alias)
                        return false;
                    if (!eqBoundType(x.result_type, y.result_type))
                        return false;
                    if (x.func_def != y.func_def)
                        return false;
                    if (x.distinct != y.distinct)
                        return false;
                    if (x.is_internal != y.is_internal)
                        return false;
                    if (x.keeps_nulls != y.keeps_nulls)
                        return false;
                }
                return av->output_names == bv->output_names;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->items.size() != bv->items.size())
                    return false;
                for (size_t i = 0; i < av->items.size(); ++i) {
                    if (!equalBoundExpression(av->items[i].expr, bv->items[i].expr))
                        return false;
                    if (av->items[i].direction != bv->items[i].direction)
                        return false;
                }
                if (av->top_n.has_value() != bv->top_n.has_value())
                    return false;
                if (av->top_n && (av->top_n->capacity != bv->top_n->capacity || av->top_n->offset != bv->top_n->offset))
                    return false;
                return av->input_ordered == bv->input_ordered && av->input_ordered_prefix == bv->input_ordered_prefix &&
                       av->ordered_probe_verified == bv->ordered_probe_verified;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSkipOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->constant != bv->constant)
                    return false;
                if (av->expr.has_value() != bv->expr.has_value())
                    return false;
                if (av->expr && !equalBoundExpression(*av->expr, *bv->expr))
                    return false;
                return av->absorbed_by_top_n == bv->absorbed_by_top_n;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLimitOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->constant != bv->constant)
                    return false;
                if (av->expr.has_value() != bv->expr.has_value())
                    return false;
                if (av->expr && !equalBoundExpression(*av->expr, *bv->expr))
                    return false;
                return av->absorbed_by_top_n == bv->absorbed_by_top_n;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDistinctOp>>) {
                return static_cast<bool>(av) == static_cast<bool>(bv);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->src_variable != bv->src_variable)
                    return false;
                if (av->src_column_index != bv->src_column_index)
                    return false;
                if (av->src_slot_id != bv->src_slot_id)
                    return false;
                if (av->edge_variable != bv->edge_variable)
                    return false;
                if (av->edge_column_index != bv->edge_column_index)
                    return false;
                if (av->edge_slot_id != bv->edge_slot_id)
                    return false;
                if (av->dst_variable != bv->dst_variable)
                    return false;
                if (av->dst_column_index != bv->dst_column_index)
                    return false;
                if (av->dst_slot_id != bv->dst_slot_id)
                    return false;
                if (av->edge_label_ids != bv->edge_label_ids)
                    return false;
                if (av->all_edge_labels != bv->all_edge_labels)
                    return false;
                if (av->direction != bv->direction)
                    return false;
                if (av->dst_label_ids != bv->dst_label_ids)
                    return false;
                return true;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->src_variable != bv->src_variable)
                    return false;
                if (av->src_column_index != bv->src_column_index)
                    return false;
                if (av->src_slot_id != bv->src_slot_id)
                    return false;
                if (av->edge_slot_id != bv->edge_slot_id)
                    return false;
                if (av->dst_variable != bv->dst_variable)
                    return false;
                if (av->dst_column_index != bv->dst_column_index)
                    return false;
                if (av->dst_slot_id != bv->dst_slot_id)
                    return false;
                if (av->edge_label_ids != bv->edge_label_ids)
                    return false;
                if (av->all_edge_labels != bv->all_edge_labels)
                    return false;
                if (av->direction != bv->direction)
                    return false;
                if (av->min_hops != bv->min_hops)
                    return false;
                if (av->max_hops != bv->max_hops)
                    return false;
                if (av->dst_label_ids != bv->dst_label_ids)
                    return false;
                if (av->dst_label_missing != bv->dst_label_missing)
                    return false;
                if (av->anchor_at_destination != bv->anchor_at_destination)
                    return false;
                if (av->path_variable != bv->path_variable)
                    return false;
                if (av->path_column_index != bv->path_column_index)
                    return false;
                if (av->path_handled_by_varlen != bv->path_handled_by_varlen)
                    return false;
                if (av->path_topology_only != bv->path_topology_only)
                    return false;
                if (av->edge_list_unused != bv->edge_list_unused)
                    return false;
                if (av->prune_unique_endpoints != bv->prune_unique_endpoints)
                    return false;
                if (av->path_node_loop_column != bv->path_node_loop_column ||
                    av->path_node_intermediate_only != bv->path_node_intermediate_only)
                    return false;
                if (av->path_node_predicate != nullptr || bv->path_node_predicate != nullptr) {
                    if (!av->path_node_predicate || !bv->path_node_predicate ||
                        !equalBoundExpression(*av->path_node_predicate, *bv->path_node_predicate))
                        return false;
                }
                if (av->shortest_path != bv->shortest_path || av->all_shortest_paths != bv->all_shortest_paths)
                    return false;
                if (av->edge_variable != bv->edge_variable)
                    return false;
                if (av->edge_column_index != bv->edge_column_index)
                    return false;
                if (av->edge_slot_id != bv->edge_slot_id)
                    return false;
                if (av->edge_variable_internal != bv->edge_variable_internal)
                    return false;
                if (av->bound_edge_list != bv->bound_edge_list)
                    return false;
                if (av->bound_edge_list_col_index != bv->bound_edge_list_col_index)
                    return false;
                if (av->prev_edge_var != bv->prev_edge_var)
                    return false;
                if (av->prev_edge_col_index != bv->prev_edge_col_index)
                    return false;
                if (av->src_filter_index_id != bv->src_filter_index_id ||
                    av->src_filter_value != bv->src_filter_value ||
                    av->dst_filter_index_id != bv->dst_filter_index_id || av->dst_filter_value != bv->dst_filter_value)
                    return false;
                if (av->edge_prop_filters != bv->edge_prop_filters)
                    return false;
                if (av->edge_prop_filter_exprs.size() != bv->edge_prop_filter_exprs.size())
                    return false;
                for (const auto& [label_id, filters] : av->edge_prop_filter_exprs) {
                    auto it = bv->edge_prop_filter_exprs.find(label_id);
                    if (it == bv->edge_prop_filter_exprs.end() || it->second.size() != filters.size())
                        return false;
                    for (size_t i = 0; i < filters.size(); ++i) {
                        if (filters[i].first != it->second[i].first)
                            return false;
                        if (!filters[i].second || !it->second[i].second ||
                            !equalBoundExpression(*filters[i].second, *it->second[i].second))
                            return false;
                    }
                }
                return true;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPathCountOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                return av->source_variable == bv->source_variable && av->dst_variable == bv->dst_variable &&
                       av->previous_edge_variables == bv->previous_edge_variables &&
                       av->edge_label_ids == bv->edge_label_ids && av->dst_label_ids == bv->dst_label_ids &&
                       av->edge_reuse_impossible == bv->edge_reuse_impossible && av->direction == bv->direction &&
                       av->output_name == bv->output_name;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPathBuildOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->path_variable != bv->path_variable)
                    return false;
                if (av->path_column_index != bv->path_column_index)
                    return false;
                return av->element_variables == bv->element_variables;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (!equalBoundExpression(av->list_expr, bv->list_expr))
                    return false;
                if (av->variable != bv->variable)
                    return false;
                if (av->variable_slot_id != bv->variable_slot_id)
                    return false;
                return av->variable_column_index == bv->variable_column_index;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (!equalBoundExpression(av->list_expr, bv->list_expr))
                    return false;
                if (av->variable != bv->variable)
                    return false;
                if (!eqBoundType(av->element_type, bv->element_type))
                    return false;
                if (av->element_column != bv->element_column)
                    return false;
                return av->input_columns == bv->input_columns; // child + body: memo child groups
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCallOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->procedure_name != bv->procedure_name)
                    return false;
                if (av->arguments.size() != bv->arguments.size())
                    return false;
                for (size_t i = 0; i < av->arguments.size(); ++i)
                    if (!equalBoundExpression(av->arguments[i], bv->arguments[i]))
                        return false;
                return av->yield_items == bv->yield_items && av->output_names == bv->output_names &&
                       av->output_types == bv->output_types;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->variable != bv->variable)
                    return false;
                if (av->variable_slot != bv->variable_slot)
                    return false;
                if (av->label_ids != bv->label_ids)
                    return false;
                if (av->label_names != bv->label_names)
                    return false;
                if (av->label_properties.size() != bv->label_properties.size())
                    return false;
                for (size_t i = 0; i < av->label_properties.size(); ++i) {
                    if (av->label_properties[i].first != bv->label_properties[i].first)
                        return false;
                    const auto& pl = av->label_properties[i].second;
                    const auto& pr = bv->label_properties[i].second;
                    if (pl.size() != pr.size())
                        return false;
                    for (size_t j = 0; j < pl.size(); ++j) {
                        if (pl[j].first != pr[j].first)
                            return false;
                        if (!equalBoundExpression(pl[j].second, pr[j].second))
                            return false;
                    }
                }
                if (av->pending_props.size() != bv->pending_props.size())
                    return false;
                for (size_t i = 0; i < av->pending_props.size(); ++i) {
                    if (av->pending_props[i].first != bv->pending_props[i].first)
                        return false;
                    if (!equalBoundExpression(av->pending_props[i].second, bv->pending_props[i].second))
                        return false;
                }
                return true;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->variable != bv->variable)
                    return false;
                if (av->variable_slot != bv->variable_slot)
                    return false;
                if (av->label_id != bv->label_id)
                    return false;
                if (av->label_name != bv->label_name)
                    return false;
                if (av->src_variable != bv->src_variable)
                    return false;
                if (av->dst_variable != bv->dst_variable)
                    return false;
                if (av->properties.size() != bv->properties.size())
                    return false;
                for (size_t i = 0; i < av->properties.size(); ++i) {
                    if (av->properties[i].first != bv->properties[i].first)
                        return false;
                    if (!equalBoundExpression(av->properties[i].second, bv->properties[i].second))
                        return false;
                }
                if (av->pending_props.size() != bv->pending_props.size())
                    return false;
                for (size_t i = 0; i < av->pending_props.size(); ++i) {
                    if (av->pending_props[i].first != bv->pending_props[i].first)
                        return false;
                    if (!equalBoundExpression(av->pending_props[i].second, bv->pending_props[i].second))
                        return false;
                }
                return true;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->items.size() != bv->items.size())
                    return false;
                for (size_t i = 0; i < av->items.size(); ++i) {
                    const auto& x = av->items[i];
                    const auto& y = bv->items[i];
                    if (x.kind != y.kind)
                        return false;
                    if (x.target_variable != y.target_variable)
                        return false;
                    if (x.target_slot != y.target_slot)
                        return false;
                    if (x.prop_name != y.prop_name)
                        return false;
                    if (x.prop_id != y.prop_id)
                        return false;
                    if (!eqOptExpr(x.value_expr, y.value_expr))
                        return false;
                    if (x.label_id != y.label_id)
                        return false;
                    if (x.strong_mode != y.strong_mode)
                        return false;
                    if (x.is_add_assign != y.is_add_assign)
                        return false;
                }
                return true;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundRemoveOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->items.size() != bv->items.size())
                    return false;
                for (size_t i = 0; i < av->items.size(); ++i) {
                    const auto& x = av->items[i];
                    const auto& y = bv->items[i];
                    if (x.kind != y.kind)
                        return false;
                    if (x.target_variable != y.target_variable)
                        return false;
                    if (x.target_slot != y.target_slot)
                        return false;
                    if (x.prop_name != y.prop_name)
                        return false;
                    if (x.prop_id != y.prop_id)
                        return false;
                    if (x.label_id != y.label_id)
                        return false;
                    if (x.strong_mode != y.strong_mode)
                        return false;
                }
                return true;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->detach != bv->detach)
                    return false;
                if (av->targets.size() != bv->targets.size())
                    return false;
                for (size_t i = 0; i < av->targets.size(); ++i) {
                    if (av->targets[i].kind != bv->targets[i].kind)
                        return false;
                    if (av->targets[i].variable_name != bv->targets[i].variable_name)
                        return false;
                    if (av->targets[i].variable_slot != bv->targets[i].variable_slot)
                        return false;
                    if (av->targets[i].expr.has_value() != bv->targets[i].expr.has_value())
                        return false;
                    if (av->targets[i].expr && !equalBoundExpression(*av->targets[i].expr, *bv->targets[i].expr))
                        return false;
                }
                return true;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->join_type != bv->join_type || av->join_conditions.size() != bv->join_conditions.size())
                    return false;
                if (av->endpoint_probe_edge_var != bv->endpoint_probe_edge_var)
                    return false;
                if (av->allow_build_spill != bv->allow_build_spill)
                    return false;
                for (size_t i = 0; i < av->join_conditions.size(); ++i) {
                    if (!equalBoundExpression(av->join_conditions[i], bv->join_conditions[i]))
                        return false;
                }
                return true;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                return av->correlation == bv->correlation;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSemiJoinOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->correlation != bv->correlation)
                    return false;
                return av->anti == bv->anti;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->correlation != bv->correlation)
                    return false;
                if (av->outputs.size() != bv->outputs.size())
                    return false;
                for (size_t i = 0; i < av->outputs.size(); ++i) {
                    if (av->outputs[i].slot_id != bv->outputs[i].slot_id)
                        return false;
                    if (av->outputs[i].name != bv->outputs[i].name)
                        return false;
                    if (!eqBoundType(av->outputs[i].element_type, bv->outputs[i].element_type))
                        return false;
                }
                return true;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionForkOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                // Sub-plan payloads are child groups, not operator data; only
                // the fork descriptor is compared here.
                if (av->correlation != bv->correlation)
                    return false;
                if (av->batch_enabled != bv->batch_enabled)
                    return false;
                if (av->batch_slot_id != bv->batch_slot_id || av->batch_var != bv->batch_var)
                    return false;
                if (av->outputs.size() != bv->outputs.size())
                    return false;
                for (size_t i = 0; i < av->outputs.size(); ++i) {
                    if (av->outputs[i].slot_id != bv->outputs[i].slot_id)
                        return false;
                    if (av->outputs[i].name != bv->outputs[i].name)
                        return false;
                    if (!eqBoundType(av->outputs[i].element_type, bv->outputs[i].element_type))
                        return false;
                }
                return true;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnionOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                return av->all == bv->all;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->path_variable != bv->path_variable)
                    return false;
                if (av->start_var != bv->start_var)
                    return false;
                if (av->start_slot != bv->start_slot)
                    return false;
                if (av->start_pre_bound != bv->start_pre_bound)
                    return false;
                if (av->start_labels != bv->start_labels)
                    return false;
                if (av->start_prop_filters.size() != bv->start_prop_filters.size())
                    return false;
                for (size_t i = 0; i < av->start_prop_filters.size(); ++i) {
                    if (av->start_prop_filters[i].first != bv->start_prop_filters[i].first)
                        return false;
                    if (!equalBoundExpression(av->start_prop_filters[i].second, bv->start_prop_filters[i].second))
                        return false;
                }
                if (av->start_pending_props.size() != bv->start_pending_props.size())
                    return false;
                for (size_t i = 0; i < av->start_pending_props.size(); ++i) {
                    if (av->start_pending_props[i].first != bv->start_pending_props[i].first)
                        return false;
                    if (!equalBoundExpression(av->start_pending_props[i].second, bv->start_pending_props[i].second))
                        return false;
                }
                if (av->has_relationship != bv->has_relationship)
                    return false;
                if (av->edge_var != bv->edge_var)
                    return false;
                if (av->edge_slot != bv->edge_slot)
                    return false;
                if (av->edge_label_id != bv->edge_label_id)
                    return false;
                if (av->edge_label_name != bv->edge_label_name)
                    return false;
                if (av->direction != bv->direction)
                    return false;
                if (av->edge_prop_filters.size() != bv->edge_prop_filters.size())
                    return false;
                for (size_t i = 0; i < av->edge_prop_filters.size(); ++i) {
                    if (av->edge_prop_filters[i].first != bv->edge_prop_filters[i].first)
                        return false;
                    if (!equalBoundExpression(av->edge_prop_filters[i].second, bv->edge_prop_filters[i].second))
                        return false;
                }
                if (av->edge_pending_props.size() != bv->edge_pending_props.size())
                    return false;
                for (size_t i = 0; i < av->edge_pending_props.size(); ++i) {
                    if (av->edge_pending_props[i].first != bv->edge_pending_props[i].first)
                        return false;
                    if (!equalBoundExpression(av->edge_pending_props[i].second, bv->edge_pending_props[i].second))
                        return false;
                }
                if (av->end_var != bv->end_var)
                    return false;
                if (av->end_slot != bv->end_slot)
                    return false;
                if (av->end_pre_bound != bv->end_pre_bound)
                    return false;
                if (av->end_labels != bv->end_labels)
                    return false;
                if (av->end_prop_filters.size() != bv->end_prop_filters.size())
                    return false;
                for (size_t i = 0; i < av->end_prop_filters.size(); ++i) {
                    if (av->end_prop_filters[i].first != bv->end_prop_filters[i].first)
                        return false;
                    if (!equalBoundExpression(av->end_prop_filters[i].second, bv->end_prop_filters[i].second))
                        return false;
                }
                if (av->end_pending_props.size() != bv->end_pending_props.size())
                    return false;
                for (size_t i = 0; i < av->end_pending_props.size(); ++i) {
                    if (av->end_pending_props[i].first != bv->end_pending_props[i].first)
                        return false;
                    if (!equalBoundExpression(av->end_pending_props[i].second, bv->end_pending_props[i].second))
                        return false;
                }
                if (av->on_create_items.size() != bv->on_create_items.size())
                    return false;
                for (size_t i = 0; i < av->on_create_items.size(); ++i)
                    if (!eqSetItem(av->on_create_items[i], bv->on_create_items[i]))
                        return false;
                if (av->on_match_items.size() != bv->on_match_items.size())
                    return false;
                for (size_t i = 0; i < av->on_match_items.size(); ++i)
                    if (!eqSetItem(av->on_match_items[i], bv->on_match_items[i]))
                        return false;
                return true;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexJoinOp>>) {
                if (!av || !bv)
                    return !av && !bv;
                if (av->source_variable != bv->source_variable || av->target_variable != bv->target_variable ||
                    av->target_label != bv->target_label || av->index_id != bv->index_id ||
                    av->index_prop != bv->index_prop || av->index_property_name != bv->index_property_name ||
                    av->equality != bv->equality || av->lower != bv->lower || av->upper != bv->upper ||
                    av->lower_inclusive != bv->lower_inclusive || av->upper_inclusive != bv->upper_inclusive ||
                    av->dynamic_key != bv->dynamic_key || av->dynamic_key_variable != bv->dynamic_key_variable ||
                    av->build_left != bv->build_left || av->chain.size() != bv->chain.size())
                    return false;
                for (size_t i = 0; i < av->chain.size(); ++i) {
                    const auto& sa = av->chain[i];
                    const auto& sb = bv->chain[i];
                    if (sa.src_variable != sb.src_variable || sa.dst_variable != sb.dst_variable ||
                        sa.edge_variable != sb.edge_variable || sa.edge_label_ids != sb.edge_label_ids ||
                        sa.direction != sb.direction || sa.dst_label_ids != sb.dst_label_ids)
                        return false;
                }
                return true;
            } else {
                static_assert(kAlwaysFalse<T>, "Unhandled BoundLogicalOperator variant in equalBoundLogicalOperator");
            }
        },
        a);
}

} // namespace optimizer
} // namespace eugraph
