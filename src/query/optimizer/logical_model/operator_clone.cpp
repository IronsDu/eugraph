#include "query/optimizer/logical_model/operator_clone.hpp"

#include "query/planner/bound_expression/bound_expression.hpp"
#include "query/planner/bound_logical_plan.hpp"

#include <memory>
#include <optional>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

namespace eugraph {
namespace optimizer {
namespace {

template <typename> inline constexpr bool kAlwaysFalse = false;

binder::BoundSetOp::SetItem cloneSetItem(const binder::BoundSetOp::SetItem& item) {
    binder::BoundSetOp::SetItem ci;
    ci.kind = item.kind;
    ci.target_variable = item.target_variable;
    ci.target_slot = item.target_slot;
    ci.prop_name = item.prop_name;
    ci.label = item.label;
    ci.prop_id = item.prop_id;
    ci.value_expr = item.value_expr.has_value()
                        ? std::optional<binder::BoundExpression>(cloneBoundExpression(*item.value_expr))
                        : std::nullopt;
    ci.label_id = item.label_id;
    ci.strong_mode = item.strong_mode;
    ci.is_add_assign = item.is_add_assign;
    return ci;
}

std::optional<binder::BoundExpression> cloneOptExpr(const std::optional<binder::BoundExpression>& opt) {
    if (opt.has_value())
        return cloneBoundExpression(*opt);
    return std::nullopt;
}

} // namespace

binder::BoundLogicalOperator cloneBoundLogicalOperator(const binder::BoundLogicalOperator& op) {
    return std::visit(
        [](const auto& val) -> binder::BoundLogicalOperator {
            using T = std::decay_t<decltype(val)>;
            // Value types (leaf operators): trivially copyable
            if constexpr (std::is_same_v<T, binder::BoundSingletonOp> ||
                          std::is_same_v<T, binder::BoundCorrelatedSourceOp> ||
                          std::is_same_v<T, binder::BoundScanOp> || std::is_same_v<T, binder::BoundLabelScanOp>) {
                return val;
            }
            // All unique_ptr types below — child/left/right fields intentionally skipped
            else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                if (!val)
                    return binder::BoundScanOp{};
                auto c = std::make_unique<binder::BoundExpandOp>();
                c->src_variable = val->src_variable;
                c->src_column_index = val->src_column_index;
                c->src_slot_id = val->src_slot_id;
                c->edge_variable = val->edge_variable;
                c->edge_column_index = val->edge_column_index;
                c->edge_slot_id = val->edge_slot_id;
                c->dst_variable = val->dst_variable;
                c->dst_column_index = val->dst_column_index;
                c->dst_slot_id = val->dst_slot_id;
                c->edge_label_ids = val->edge_label_ids;
                c->all_edge_labels = val->all_edge_labels;
                c->direction = val->direction;
                c->dst_label_ids = val->dst_label_ids;
                c->probe_bound_dst = val->probe_bound_dst;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSkipOp>>) {
                auto c = std::make_unique<binder::BoundSkipOp>();
                c->constant = val->constant;
                if (val->expr)
                    c->expr = cloneBoundExpression(*val->expr);
                c->absorbed_by_top_n = val->absorbed_by_top_n;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLimitOp>>) {
                auto c = std::make_unique<binder::BoundLimitOp>();
                c->constant = val->constant;
                if (val->expr)
                    c->expr = cloneBoundExpression(*val->expr);
                c->absorbed_by_top_n = val->absorbed_by_top_n;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDistinctOp>>) {
                return std::make_unique<binder::BoundDistinctOp>();
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundRemoveOp>>) {
                auto c = std::make_unique<binder::BoundRemoveOp>();
                c->items = val->items;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>>) {
                auto c = std::make_unique<binder::BoundDeleteOp>();
                c->detach = val->detach;
                for (const auto& t : val->targets) {
                    binder::BoundDeleteOp::DeleteTarget ct;
                    ct.kind = t.kind;
                    ct.variable_name = t.variable_name;
                    ct.variable_slot = t.variable_slot;
                    if (t.expr)
                        ct.expr = cloneBoundExpression(*t.expr);
                    c->targets.push_back(std::move(ct));
                }
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPathCountOp>>) {
                auto c = std::make_unique<binder::BoundPathCountOp>();
                c->source_variable = val->source_variable;
                c->dst_variable = val->dst_variable;
                c->previous_edge_variables = val->previous_edge_variables;
                c->edge_label_ids = val->edge_label_ids;
                c->dst_label_ids = val->dst_label_ids;
                c->edge_reuse_impossible = val->edge_reuse_impossible;
                c->direction = val->direction;
                c->output_name = val->output_name;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPathBuildOp>>) {
                auto c = std::make_unique<binder::BoundPathBuildOp>();
                c->path_variable = val->path_variable;
                c->path_column_index = val->path_column_index;
                c->element_variables = val->element_variables;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                auto c = std::make_unique<binder::BoundVarLenExpandOp>();
                c->src_variable = val->src_variable;
                c->src_column_index = val->src_column_index;
                c->src_slot_id = val->src_slot_id;
                c->dst_variable = val->dst_variable;
                c->dst_column_index = val->dst_column_index;
                c->dst_slot_id = val->dst_slot_id;
                c->cost_cardinality_hint = val->cost_cardinality_hint;
                c->edge_label_ids = val->edge_label_ids;
                c->all_edge_labels = val->all_edge_labels;
                c->direction = val->direction;
                c->min_hops = val->min_hops;
                c->max_hops = val->max_hops;
                c->dst_label_ids = val->dst_label_ids;
                c->dst_label_missing = val->dst_label_missing;
                c->anchor_at_destination = val->anchor_at_destination;
                c->path_variable = val->path_variable;
                c->path_column_index = val->path_column_index;
                c->path_slot_id = val->path_slot_id;
                c->path_handled_by_varlen = val->path_handled_by_varlen;
                c->path_topology_only = val->path_topology_only;
                c->edge_list_unused = val->edge_list_unused;
                c->prune_unique_endpoints = val->prune_unique_endpoints;
                c->path_node_predicate = val->path_node_predicate;
                c->path_node_loop_column = val->path_node_loop_column;
                c->path_node_intermediate_only = val->path_node_intermediate_only;
                c->shortest_path = val->shortest_path;
                c->all_shortest_paths = val->all_shortest_paths;
                c->edge_variable = val->edge_variable;
                c->edge_column_index = val->edge_column_index;
                c->edge_slot_id = val->edge_slot_id;
                c->edge_variable_internal = val->edge_variable_internal;
                c->bound_edge_list = val->bound_edge_list;
                c->bound_edge_list_col_index = val->bound_edge_list_col_index;
                c->prev_edge_var = val->prev_edge_var;
                c->prev_edge_col_index = val->prev_edge_col_index;
                c->src_filter_index_id = val->src_filter_index_id;
                c->src_filter_value = val->src_filter_value;
                c->dst_filter_index_id = val->dst_filter_index_id;
                c->dst_filter_value = val->dst_filter_value;
                c->edge_prop_filters = val->edge_prop_filters;
                c->edge_prop_filter_exprs = val->edge_prop_filter_exprs;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>>) {
                auto c = std::make_unique<binder::BoundBinaryJoinOp>();
                c->join_type = val->join_type;
                c->endpoint_probe_edge_var = val->endpoint_probe_edge_var;
                c->allow_build_spill = val->allow_build_spill;
                c->join_conditions.reserve(val->join_conditions.size());
                for (const auto& cond : val->join_conditions)
                    c->join_conditions.push_back(cloneBoundExpression(cond));
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>>) {
                auto c = std::make_unique<binder::BoundLeftJoinOp>();
                c->correlation = val->correlation;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSemiJoinOp>>) {
                auto c = std::make_unique<binder::BoundSemiJoinOp>();
                c->correlation = val->correlation;
                c->anti = val->anti;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnionOp>>) {
                auto c = std::make_unique<binder::BoundUnionOp>();
                c->all = val->all;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>) {
                auto c = std::make_unique<binder::BoundPatternComprehensionApplyOp>();
                c->correlation = val->correlation;
                c->batch_enabled = val->batch_enabled;
                c->batch_slot_id = val->batch_slot_id;
                c->batch_var = val->batch_var;
                c->size_only_output = val->size_only_output;
                for (const auto& out : val->outputs) {
                    binder::BoundPatternComprehensionApplyOp::Output co;
                    co.slot_id = out.slot_id;
                    co.name = out.name;
                    co.element_type = out.element_type;
                    c->outputs.push_back(std::move(co));
                }
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>>) {
                auto c = std::make_unique<binder::BoundFilterOp>();
                c->predicate = cloneBoundExpression(val->predicate);
                c->uniqueness_scope = val->uniqueness_scope;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>>) {
                auto c = std::make_unique<binder::BoundSortOp>();
                for (const auto& item : val->items) {
                    typename binder::BoundSortOp::SortItem ci;
                    ci.expr = cloneBoundExpression(item.expr);
                    ci.direction = item.direction;
                    c->items.push_back(std::move(ci));
                }
                c->top_n = val->top_n;
                c->input_ordered = val->input_ordered;
                c->input_ordered_prefix = val->input_ordered_prefix;
                c->ordered_probe_verified = val->ordered_probe_verified;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                auto c = std::make_unique<binder::BoundProjectOp>();
                for (const auto& item : val->items) {
                    typename binder::BoundProjectOp::ProjectItem ci;
                    ci.expr = cloneBoundExpression(item.expr);
                    ci.alias = item.alias;
                    ci.result_type = item.result_type;
                    ci.slot = item.slot;
                    c->items.push_back(std::move(ci));
                }
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>>) {
                auto c = std::make_unique<binder::BoundAggregateOp>();
                for (const auto& gk : val->group_keys)
                    c->group_keys.push_back(cloneBoundExpression(gk));
                for (const auto& agg : val->aggregates) {
                    typename binder::BoundAggregateOp::AggregateItem ca;
                    ca.function_name = agg.function_name;
                    for (const auto& arg : agg.arguments)
                        ca.arguments.push_back(cloneBoundExpression(arg));
                    ca.alias = agg.alias;
                    ca.result_type = agg.result_type;
                    ca.func_def = agg.func_def;
                    ca.distinct = agg.distinct;
                    ca.is_internal = agg.is_internal;
                    ca.keeps_nulls = agg.keeps_nulls;
                    c->aggregates.push_back(std::move(ca));
                }
                c->output_names = val->output_names;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                auto c = std::make_unique<binder::BoundCreateNodeOp>();
                c->variable = val->variable;
                c->variable_slot = val->variable_slot;
                c->label_ids = val->label_ids;
                c->label_names = val->label_names;
                for (const auto& [label_id, props] : val->label_properties) {
                    std::vector<std::pair<uint16_t, binder::BoundExpression>> cloned_props;
                    for (const auto& [prop_id, expr] : props)
                        cloned_props.emplace_back(prop_id, cloneBoundExpression(expr));
                    c->label_properties.emplace_back(label_id, std::move(cloned_props));
                }
                for (const auto& [name, expr] : val->pending_props)
                    c->pending_props.emplace_back(name, cloneBoundExpression(expr));
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>>) {
                auto c = std::make_unique<binder::BoundCreateEdgeOp>();
                c->variable = val->variable;
                c->variable_slot = val->variable_slot;
                c->label_id = val->label_id;
                c->label_name = val->label_name;
                c->src_variable = val->src_variable;
                c->dst_variable = val->dst_variable;
                for (const auto& [prop_id, expr] : val->properties)
                    c->properties.emplace_back(prop_id, cloneBoundExpression(expr));
                for (const auto& [name, expr] : val->pending_props)
                    c->pending_props.emplace_back(name, cloneBoundExpression(expr));
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>>) {
                auto c = std::make_unique<binder::BoundSetOp>();
                for (const auto& item : val->items)
                    c->items.push_back(cloneSetItem(item));
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>>) {
                auto c = std::make_unique<binder::BoundMergeOp>();
                c->path_variable = val->path_variable;
                c->start_var = val->start_var;
                c->start_slot = val->start_slot;
                c->start_pre_bound = val->start_pre_bound;
                c->start_labels = val->start_labels;
                for (const auto& [prop_id, expr] : val->start_prop_filters)
                    c->start_prop_filters.emplace_back(prop_id, cloneBoundExpression(expr));
                for (const auto& [name, expr] : val->start_pending_props)
                    c->start_pending_props.emplace_back(name, cloneBoundExpression(expr));
                c->has_relationship = val->has_relationship;
                c->edge_var = val->edge_var;
                c->edge_slot = val->edge_slot;
                c->edge_label_id = val->edge_label_id;
                c->edge_label_name = val->edge_label_name;
                c->direction = val->direction;
                for (const auto& [prop_id, expr] : val->edge_prop_filters)
                    c->edge_prop_filters.emplace_back(prop_id, cloneBoundExpression(expr));
                for (const auto& [name, expr] : val->edge_pending_props)
                    c->edge_pending_props.emplace_back(name, cloneBoundExpression(expr));
                c->end_var = val->end_var;
                c->end_slot = val->end_slot;
                c->end_pre_bound = val->end_pre_bound;
                c->end_labels = val->end_labels;
                for (const auto& [prop_id, expr] : val->end_prop_filters)
                    c->end_prop_filters.emplace_back(prop_id, cloneBoundExpression(expr));
                for (const auto& [name, expr] : val->end_pending_props)
                    c->end_pending_props.emplace_back(name, cloneBoundExpression(expr));
                for (const auto& item : val->on_create_items)
                    c->on_create_items.push_back(cloneSetItem(item));
                for (const auto& item : val->on_match_items)
                    c->on_match_items.push_back(cloneSetItem(item));
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>>) {
                auto c = std::make_unique<binder::BoundUnwindOp>();
                c->list_expr = cloneBoundExpression(val->list_expr);
                c->variable = val->variable;
                c->variable_column_index = val->variable_column_index;
                c->variable_slot_id = val->variable_slot_id;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexJoinOp>>) {
                auto c = std::make_unique<binder::BoundIndexJoinOp>();
                c->source_variable = val->source_variable;
                c->target_variable = val->target_variable;
                c->target_label = val->target_label;
                c->index_id = val->index_id;
                c->index_prop = val->index_prop;
                c->index_property_name = val->index_property_name;
                c->equality = val->equality;
                c->lower = val->lower;
                c->upper = val->upper;
                c->lower_inclusive = val->lower_inclusive;
                c->upper_inclusive = val->upper_inclusive;
                c->dynamic_key = val->dynamic_key;
                c->dynamic_key_variable = val->dynamic_key_variable;
                c->build_left = val->build_left;
                c->chain = val->chain;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeJoinOp>>) {
                auto c = std::make_unique<binder::BoundIndexProbeJoinOp>();
                c->probe = val->probe;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionForkOp>>) {
                auto c = std::make_unique<binder::BoundPatternComprehensionForkOp>();
                c->correlation = val->correlation;
                c->batch_enabled = val->batch_enabled;
                c->batch_slot_id = val->batch_slot_id;
                c->batch_var = val->batch_var;
                c->outputs = val->outputs;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeOp>>) {
                auto c = std::make_unique<binder::BoundIndexProbeOp>();
                c->source_variable = val->source_variable;
                c->target_variable = val->target_variable;
                c->target_slot_id = val->target_slot_id;
                c->edge_variable = val->edge_variable;
                c->edge_label_ids = val->edge_label_ids;
                c->direction = val->direction;
                c->target_label_ids = val->target_label_ids;
                c->index_id = val->index_id;
                c->index_prop = val->index_prop;
                c->index_property_name = val->index_property_name;
                c->equality = val->equality;
                c->lower = val->lower;
                c->upper = val->upper;
                c->lower_inclusive = val->lower_inclusive;
                c->upper_inclusive = val->upper_inclusive;
                c->reverse_scan = val->reverse_scan;
                c->require_probe_stream = val->require_probe_stream;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>>) {
                auto c = std::make_unique<binder::BoundForeachOp>();
                c->list_expr = cloneBoundExpression(val->list_expr);
                c->variable = val->variable;
                c->element_type = binder::BoundType::clone(val->element_type);
                c->element_column = val->element_column;
                c->input_columns = val->input_columns;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCallOp>>) {
                auto c = std::make_unique<binder::BoundCallOp>();
                c->procedure_name = val->procedure_name;
                for (const auto& arg : val->arguments)
                    c->arguments.push_back(cloneBoundExpression(arg));
                c->yield_items = val->yield_items;
                c->output_names = val->output_names;
                c->output_types = val->output_types;
                return c;
            } else {
                static_assert(kAlwaysFalse<T>, "Unhandled BoundLogicalOperator variant in cloneBoundLogicalOperator");
            }
        },
        op);
}

binder::BoundExpression cloneBoundExpression(const binder::BoundExpression& expr) {
    return std::visit(
        [](const auto& val) -> binder::BoundExpression {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, binder::BoundLiteral> || std::is_same_v<T, binder::BoundColumnRef> ||
                          std::is_same_v<T, binder::BoundVariableRef> || std::is_same_v<T, binder::BoundParameter> ||
                          std::is_same_v<T, binder::BoundPatternComprehension>) {
                return val;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryOp>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundBinaryOp>();
                c->op = val->op;
                c->left = cloneBoundExpression(val->left);
                c->right = cloneBoundExpression(val->right);
                c->result_type = val->result_type;
                c->fallback_fn = val->fallback_fn;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnaryOp>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundUnaryOp>();
                c->op = val->op;
                c->operand = cloneBoundExpression(val->operand);
                c->result_type = val->result_type;
                c->fallback_fn = val->fallback_fn;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundFunctionCall>();
                c->func_def = val->func_def;
                for (const auto& arg : val->args)
                    c->args.push_back(cloneBoundExpression(arg));
                c->return_type = val->return_type;
                c->distinct = val->distinct;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundList>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundList>();
                for (const auto& elem : val->elements)
                    c->elements.push_back(cloneBoundExpression(elem));
                c->element_type = val->element_type;
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMap>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundMap>();
                for (const auto& [k, v] : val->entries)
                    c->entries.emplace_back(k, cloneBoundExpression(v));
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCase>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundCase>();
                c->subject = cloneOptExpr(val->subject);
                for (const auto& [w, t] : val->when_thens)
                    c->when_thens.emplace_back(cloneBoundExpression(w), cloneBoundExpression(t));
                c->else_expr = cloneOptExpr(val->else_expr);
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSubscript>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundSubscript>();
                c->list = cloneBoundExpression(val->list);
                c->index = cloneBoundExpression(val->index);
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSlice>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundSlice>();
                c->list = cloneBoundExpression(val->list);
                c->from = cloneOptExpr(val->from);
                c->to = cloneOptExpr(val->to);
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundDynamicPropertyRef>();
                c->object = cloneBoundExpression(val->object);
                c->property = val->property;
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundPropertyRef>();
                c->property_name = val->property_name;
                c->object = cloneBoundExpression(val->object);
                c->candidates = val->candidates;
                c->result_type = val->result_type;
                c->strong_mode = val->strong_mode;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLabelCast>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundLabelCast>();
                c->object = cloneBoundExpression(val->object);
                c->label_id = val->label_id;
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAllExpr>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundAllExpr>();
                c->variable = val->variable;
                c->loop_column_index = val->loop_column_index;
                c->list_expr = cloneBoundExpression(val->list_expr);
                c->where_pred = cloneOptExpr(val->where_pred);
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAnyExpr>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundAnyExpr>();
                c->variable = val->variable;
                c->loop_column_index = val->loop_column_index;
                c->list_expr = cloneBoundExpression(val->list_expr);
                c->where_pred = cloneOptExpr(val->where_pred);
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundNoneExpr>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundNoneExpr>();
                c->variable = val->variable;
                c->loop_column_index = val->loop_column_index;
                c->list_expr = cloneBoundExpression(val->list_expr);
                c->where_pred = cloneOptExpr(val->where_pred);
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSingleExpr>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundSingleExpr>();
                c->variable = val->variable;
                c->loop_column_index = val->loop_column_index;
                c->list_expr = cloneBoundExpression(val->list_expr);
                c->where_pred = cloneOptExpr(val->where_pred);
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundReduceExpr>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundReduceExpr>();
                c->accumulator = val->accumulator;
                c->accumulator_column_index = val->accumulator_column_index;
                c->accumulator_slot = val->accumulator_slot;
                c->variable = val->variable;
                c->loop_column_index = val->loop_column_index;
                c->loop_slot = val->loop_slot;
                c->index_slot = val->index_slot;
                c->init = cloneBoundExpression(val->init);
                c->list_expr = cloneBoundExpression(val->list_expr);
                c->expr = cloneBoundExpression(val->expr);
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundListComprehension>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundListComprehension>();
                c->variable = val->variable;
                c->loop_column_index = val->loop_column_index;
                c->loop_type = val->loop_type;
                c->list_expr = cloneBoundExpression(val->list_expr);
                c->where_pred = cloneOptExpr(val->where_pred);
                c->projection = cloneBoundExpression(val->projection);
                c->result_type = val->result_type;
                return c;
            } else {
                static_assert(kAlwaysFalse<T>, "Unhandled BoundExpression variant in cloneBoundExpression");
            }
        },
        expr);
}

} // namespace optimizer
} // namespace eugraph
