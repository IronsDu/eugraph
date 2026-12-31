#include "query/optimizer/rules/logical/split_varlen_or_by_index.hpp"
#include "query/optimizer/logical_model/operator_clone.hpp"
#include "query/planner/bound_logical_plan.hpp"

#include "common/config/env_vars.hpp"
#include "query/catalog/catalog.hpp"
#include "query/optimizer/analysis/varlen_direction.hpp"
#include "query/optimizer/analysis/varlen_or_conditions.hpp"
#include "query/optimizer/framework/log_prop.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/optimizer/logical_model/log_prop_deriver.hpp"
#include "query/planner/bound_expression/bound_binary_op.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_unary_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_union_op.hpp"
#include "query/planner/logical_plan/operator/bound_varlen_expand_op.hpp"

#include <cstdlib>
#include <utility>

namespace eugraph {
namespace optimizer {

namespace {

binder::BoundProjectOp::ProjectItem vertexItem(const std::string& variable, binder::SlotId slot, uint32_t column) {
    binder::BoundProjectOp::ProjectItem item;
    item.expr = binder::BoundExpression(binder::BoundColumnRef(column, binder::BoundType::VertexRef(), variable, slot));
    item.alias = variable;
    item.result_type = binder::BoundType::VertexRef();
    item.slot = slot;
    return item;
}

/// dst.prop IS NULL OR dst.prop <> value: the residual that removes the
/// both-endpoints-match rows from branch A. Plain NOT(=) would drop rows where
/// the destination property is NULL, which the original OR keeps via the
/// source branch (three-valued logic).
binder::BoundExpression makeResidual(const binder::BoundExpression& property, const binder::BoundExpression& value) {
    auto is_null = std::make_unique<binder::BoundUnaryOp>();
    is_null->op = cypher::UnaryOperator::IS_NULL;
    is_null->operand = cloneBoundExpression(property);
    is_null->result_type = binder::BoundType::Bool();

    auto not_equal = std::make_unique<binder::BoundBinaryOp>();
    not_equal->op = cypher::BinaryOperator::NEQ;
    not_equal->left = cloneBoundExpression(property);
    not_equal->right = cloneBoundExpression(value);
    not_equal->result_type = binder::BoundType::Bool();

    auto residual = std::make_unique<binder::BoundBinaryOp>();
    residual->op = cypher::BinaryOperator::OR;
    residual->left = binder::BoundExpression(std::move(is_null));
    residual->right = binder::BoundExpression(std::move(not_equal));
    residual->result_type = binder::BoundType::Bool();
    return binder::BoundExpression(std::move(residual));
}

binder::BoundLogicalOperator makeIndexScan(const binder::BoundLabelScanOp& scan, uint32_t index_id, uint16_t prop_id,
                                           const PropertyValue& value, double expected_rows,
                                           binder::SlotId endpoint_slot) {
    binder::BoundLabelScanOp anchored = scan;
    if (anchored.slot_id == binder::INVALID_SLOT_ID)
        anchored.slot_id = endpoint_slot;
    anchored.index_scan = true;
    anchored.index_prefix = false;
    anchored.index_id = index_id;
    anchored.index_prop_ids = {prop_id};
    anchored.index_eq_values = {value};
    anchored.index_lower.reset();
    anchored.index_upper.reset();
    // Rule-owned cost descriptor: this branch is anchored on an equality
    // index, so its source cardinality is label_count * indexed_selectivity,
    // not the full label scan. Consumed by LogProp only for this candidate.
    anchored.cost_cardinality_hint = expected_rows;
    return binder::BoundLogicalOperator(std::move(anchored));
}

/// Expected rows of an equality index probe on `label` (rule-side estimate;
/// the same convention as LogPropDeriver::kIndexedSelectivity).
double indexProbeRows(const catalog::Catalog& catalog, LabelId label) {
    uint64_t cnt = catalog.getVertexCount(label);
    return static_cast<double>(cnt > 0 ? cnt : static_cast<uint64_t>(LogPropDeriver::kDefaultVertexCount)) *
           LogPropDeriver::kIndexedSelectivity;
}

} // namespace

PatternNode SplitVarlenOrByIndexRule::pattern() const {
    return {OptNodeType::Filter, {{}}};
}

bool SplitVarlenOrByIndexRule::condition(GroupExpr& expr, Memo& memo) const {
    (void)expr;
    (void)memo;
    // Same-binary interleaved A/B switch (diagnostics only; unset = the
    // candidate is offered and CBO prices it against the fallback plan).
    static const bool disabled = std::getenv(config::kEnvVleOrSplitOff) != nullptr;
    return !disabled;
}

std::vector<std::unique_ptr<GroupExpr>> SplitVarlenOrByIndexRule::substitute(GroupExpr& expr, Memo& memo) const {
    const auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&expr.op);
    if (filter == nullptr || !*filter || expr.child_groups.size() != 1)
        return {};
    const catalog::Catalog* catalog = memo.getCatalog();
    if (catalog == nullptr)
        return {};

    // Direction candidates add a second VarLenExpand expression to the same
    // group; find the binder-oriented one instead of assuming a single expr.
    const GroupExpr* vle_expr = findForwardVarLenExpr(memo, expr.child_groups[0]);
    if (vle_expr == nullptr || vle_expr->child_groups.size() != 1)
        return {};
    const auto* vle = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&vle_expr->op);
    if (vle == nullptr || !*vle)
        return {};
    Group& scan_group = memo.getGroup(vle_expr->child_groups[0]);
    if (scan_group.logical_exprs.size() != 1)
        return {};
    const GroupExpr& scan_expr = memo.getExpr(scan_group.logical_exprs[0]);
    const auto* scan = std::get_if<binder::BoundLabelScanOp>(&scan_expr.op);
    if (scan == nullptr)
        return {};

    auto fact = analyzeVarlenOrConditions(**filter, vle_expr->op, scan_expr.op, *catalog, memo.getSlotSemantics());
    if (!fact)
        return {};

    const auto& src = fact->src;
    const auto& dst = fact->dst;

    // Rule-owned cost descriptor: each branch is anchored on one index probe,
    // so the traversal can only reach vertices of the opposite label. Publish
    // that upper bound instead of the unbounded-degree estimate, which assumes
    // every hop fans out by the label's average out-degree and explodes when
    // the reversed hierarchy has a large in-degree.
    auto labelBound = [&](LabelId label) {
        uint64_t cnt = catalog->getVertexCount(label);
        return static_cast<double>(cnt > 0 ? cnt : 1);
    };
    // The reverse branch is anchored on one destination-label probe and walks
    // the hierarchy back to the source label. Its expected fan-out is the
    // average number of source-label vertices per destination-label vertex
    // (one hierarchy edge per source vertex in the common case), applied to
    // the probe's expected rows.
    const double reverse_rows =
        std::max(1.0, indexProbeRows(*catalog, dst.label) * (labelBound(src.label) / labelBound(dst.label)));

    // Branch A: source index -> forward VLE -> residual (dst does not match).
    binder::BoundLogicalOperator scan_a =
        makeIndexScan(*scan, src.index_id, src.prop_id, src.value, indexProbeRows(*catalog, src.label), src.slot);
    binder::BoundLogicalOperator forward_op = cloneBoundLogicalOperator(vle_expr->op);
    auto* forward = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&forward_op);
    const uint32_t forward_src_column = (*forward)->src_column_index;
    const uint32_t forward_dst_column = (*forward)->dst_column_index;
    (*forward)->child = std::move(scan_a);
    // Set the hint before `forward_op` is moved; the pointer above points into
    // the moved-from variant slot after the move.
    (*forward)->cost_cardinality_hint = labelBound(dst.label);

    auto residual = std::make_unique<binder::BoundFilterOp>();
    residual->predicate = makeResidual(*dst.property_ref, *dst.value_expr);
    residual->child = std::move(forward_op);

    auto project_a = std::make_unique<binder::BoundProjectOp>();
    project_a->items.push_back(vertexItem(src.variable, src.slot, forward_src_column));
    project_a->items.push_back(vertexItem(dst.variable, dst.slot, forward_dst_column));
    project_a->child = binder::BoundLogicalOperator(std::move(residual));

    // Branch B: destination index -> reverse VLE. The endpoint rows are the
    // same as the forward traversal's, so no path/edge output is allowed
    // (checked by the analysis).
    binder::BoundLabelScanOp scan_b;
    scan_b.variable = dst.variable;
    scan_b.column_index = 0;
    scan_b.slot_id = dst.slot;
    scan_b.label_ids = {dst.label};
    auto label_it = catalog->allLabels().find(dst.label);
    if (label_it != catalog->allLabels().end())
        scan_b.label_names = {label_it->second.name};
    scan_b.index_scan = true;
    scan_b.index_id = dst.index_id;
    scan_b.index_prop_ids = {dst.prop_id};
    scan_b.index_eq_values = {dst.value};
    scan_b.cost_cardinality_hint = indexProbeRows(*catalog, dst.label);
    binder::BoundLogicalOperator scan_b_op(std::move(scan_b));

    binder::BoundLogicalOperator reverse_op = cloneBoundLogicalOperator(vle_expr->op);
    auto* reverse = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&reverse_op);
    (*reverse)->src_variable = dst.variable;
    (*reverse)->src_column_index = 0;
    (*reverse)->src_slot_id = dst.slot;
    (*reverse)->dst_variable = src.variable;
    (*reverse)->dst_column_index = 1;
    (*reverse)->dst_slot_id = src.slot;
    (*reverse)->dst_label_ids = {src.label};
    (*reverse)->dst_label_missing = false;
    (*reverse)->direction = reverseVarlenDirection((*vle)->direction);
    (*reverse)->child = std::move(scan_b_op);
    (*reverse)->cost_cardinality_hint = reverse_rows;

    auto project_b = std::make_unique<binder::BoundProjectOp>();
    project_b->items.push_back(vertexItem(src.variable, src.slot, 1)); // reverse VLE dst
    project_b->items.push_back(vertexItem(dst.variable, dst.slot, 0)); // reverse VLE src
    project_b->child = std::move(reverse_op);

    auto branch_a = binder::BoundLogicalOperator(std::move(project_a));
    auto branch_b = binder::BoundLogicalOperator(std::move(project_b));
    GroupId group_a = memo.copyIn(branch_a);
    GroupId group_b = memo.copyIn(branch_b);

    auto union_op = std::make_unique<binder::BoundUnionOp>();
    union_op->all = true;
    std::vector<std::unique_ptr<GroupExpr>> result;
    result.push_back(std::make_unique<GroupExpr>(INVALID_EXPR_ID, expr.group_id,
                                                 binder::BoundLogicalOperator(std::move(union_op)),
                                                 std::vector<GroupId>{group_a, group_b}));
    return result;
}

} // namespace optimizer
} // namespace eugraph
