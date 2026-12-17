#include "query/optimizer/rules/logical/generate_ordered_probe.hpp"

#include "common/config/env_vars.hpp"
#include "query/optimizer/analysis/index_condition.hpp"
#include "query/optimizer/analysis/order_analysis.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/optimizer/framework/order_key.hpp"
#include "query/planner/bound_logical_plan.hpp"
#include "query/planner/logical_plan/operator/bound_expand_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_index_probe_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_index_probe_op.hpp"
#include "query/planner/logical_plan/operator/bound_sort_op.hpp"

#include <cstdlib>
#include <optional>
#include <string>
#include <vector>

namespace eugraph {
namespace optimizer {

namespace {

void splitConjuncts(const binder::BoundExpression& predicate, std::vector<const binder::BoundExpression*>& out) {
    const auto* binop = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&predicate);
    if (binop && *binop && (*binop)->op == cypher::BinaryOperator::AND) {
        splitConjuncts((*binop)->left, out);
        splitConjuncts((*binop)->right, out);
        return;
    }
    out.push_back(&predicate);
}

/// Single-expression group lookup: shape rules must not pick one alternative
/// out of several silently.
const binder::BoundLogicalOperator* singleLogicalOp(Memo& memo, GroupId gid) {
    const Group& group = memo.getGroup(gid);
    if (group.logical_exprs.size() != 1)
        return nullptr;
    return &memo.getExpr(group.logical_exprs[0]).op;
}

const std::vector<GroupId>* singleChildGroups(Memo& memo, GroupId gid) {
    const Group& group = memo.getGroup(gid);
    if (group.logical_exprs.size() != 1)
        return nullptr;
    return &memo.getExpr(group.logical_exprs[0]).child_groups;
}

} // namespace

PatternNode GenerateOrderedProbeJoinRule::pattern() const {
    return {OptNodeType::Sort, {{}}};
}

std::vector<std::unique_ptr<GroupExpr>> GenerateOrderedProbeJoinRule::substitute(GroupExpr& expr, Memo& memo) const {
    if (std::getenv(config::kEnvOrderedProbeOff) != nullptr || !memo.commuteSafe() || memo.getCatalog() == nullptr)
        return {};
    if (expr.child_groups.size() != 1)
        return {};

    const auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&expr.op);
    if (sort == nullptr || !*sort)
        return {};
    // This candidate exists to turn the fused LIMIT into an early stop.
    if (!(*sort)->top_n.has_value())
        return {};
    const std::vector<OrderKey> required = sortKeysOf(**sort, nullptr, memo.getSlotSemantics());
    if (required.empty())
        return {};

    // Shape: Sort <- Filter <- Expand. Anything else (projections, several
    // alternatives, write plans) is left to the generic plan.
    const GroupId filter_gid = expr.child_groups[0];
    const auto* filter_op = singleLogicalOp(memo, filter_gid);
    if (filter_op == nullptr)
        return {};
    const auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(filter_op);
    if (filter == nullptr || !*filter)
        return {};
    const auto* filter_children = singleChildGroups(memo, filter_gid);
    if (filter_children == nullptr || filter_children->size() != 1)
        return {};
    const GroupId expand_gid = (*filter_children)[0];
    const auto* expand_op = singleLogicalOp(memo, expand_gid);
    if (expand_op == nullptr)
        return {};
    const auto* expand = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(expand_op);
    if (expand == nullptr || !*expand)
        return {};
    const auto* expand_children = singleChildGroups(memo, expand_gid);
    if (expand_children == nullptr || expand_children->size() != 1)
        return {};
    const GroupId anchor_gid = (*expand_children)[0];
    const auto& ex = **expand;
    if (ex.dst_slot_id == binder::INVALID_SLOT_ID || ex.dst_label_ids.size() != 1 || ex.edge_label_ids.size() != 1)
        return {};

    // Predicate: every conjunct is a weak comparison on the same property of
    // the Expand destination; equality and ranges cannot be mixed in one probe.
    std::vector<const binder::BoundExpression*> conjuncts;
    splitConjuncts((*filter)->predicate, conjuncts);
    if (conjuncts.empty())
        return {};
    auto resolver = slotSemanticColumnResolver(memo.getSlotSemantics());
    std::string property_name;
    std::optional<PropertyValue> equality;
    IndexRange range;
    for (const auto* conjunct : conjuncts) {
        const auto* binop = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(conjunct);
        if (binop == nullptr || !*binop)
            return {};
        auto cond = extractNormalizedIndexableCondition(**binop, INVALID_LABEL_ID, resolver);
        if (!cond || cond->variable != ex.dst_variable || cond->property_name.empty())
            return {};
        // A strong predicate is scoped to a declaring label. It may be dropped
        // only when the probe scans exactly that label; otherwise the scan would
        // include rows the predicate excluded.
        if (cond->is_strong && cond->label_id != ex.dst_label_ids.front())
            return {};
        if (property_name.empty())
            property_name = cond->property_name;
        else if (property_name != cond->property_name)
            return {};
        switch (cond->op) {
        case cypher::BinaryOperator::EQ:
            if (equality.has_value())
                return {};
            equality = cond->value;
            break;
        case cypher::BinaryOperator::GT:
            mergeIndexLower(range, cond->value, false);
            break;
        case cypher::BinaryOperator::GTE:
            mergeIndexLower(range, cond->value, true);
            break;
        case cypher::BinaryOperator::LT:
            mergeIndexUpper(range, cond->value, false);
            break;
        case cypher::BinaryOperator::LTE:
            mergeIndexUpper(range, cond->value, true);
            break;
        default:
            return {};
        }
    }
    if (property_name.empty())
        return {};
    if (equality.has_value() && (range.lower || range.upper))
        return {};
    if (!equality.has_value() && !range.lower && !range.upper)
        return {};

    const auto label_it = memo.getCatalog()->allLabels().find(ex.dst_label_ids.front());
    if (label_it == memo.getCatalog()->allLabels().end())
        return {};
    const LabelDef& label = label_it->second;

    // Pick an index whose provided order (after the pinned leading component)
    // covers the required Sort keys. This is the direction-aware decision: it
    // accepts mixed composite indexes like (creationDate DESC, id ASC).
    const LabelDef::IndexDef* chosen = nullptr;
    const size_t start = equality.has_value() ? 1 : 0;
    for (const auto& index : label.indexes) {
        if (index.index_id == 0 || index.state != IndexState::PUBLIC || !indexEncodingSupported(index) ||
            index.accessors.empty())
            continue;
        const auto& first = index.accessors.front();
        if (first.is_strong || first.property_name != property_name)
            continue;
        auto provided = indexAccessorOrder(label, index, ex.dst_slot_id, start);
        if (provided.empty() || !orderCovers(provided, required))
            continue;
        chosen = &index;
        break;
    }
    if (chosen == nullptr)
        return {};

    binder::BoundIndexProbeOp probe;
    probe.source_variable = ex.src_variable;
    probe.target_variable = ex.dst_variable;
    probe.target_slot_id = ex.dst_slot_id;
    probe.edge_variable = ex.edge_variable;
    probe.edge_label_ids = ex.edge_label_ids;
    probe.direction = ex.direction;
    probe.target_label_ids = ex.dst_label_ids;
    probe.index_id = chosen->index_id;
    probe.index_property_name = property_name;
    for (const auto& property : label.properties) {
        if (property.name == property_name) {
            probe.index_prop = property.id;
            break;
        }
    }
    probe.equality = equality;
    if (range.lower) {
        probe.lower = range.lower->value;
        probe.lower_inclusive = range.lower->inclusive;
    }
    if (range.upper) {
        probe.upper = range.upper->value;
        probe.upper_inclusive = range.upper->inclusive;
    }

    // The probe join carries the anchor subtree as transport and the probe
    // descriptor as an inline mirror; copyIn puts each into its own group.
    binder::BoundIndexProbeJoinOp probe_join;
    probe_join.anchor = memo.copyOut(anchor_gid);
    probe_join.probe = probe;
    binder::BoundLogicalOperator probe_join_tree =
        std::make_unique<binder::BoundIndexProbeJoinOp>(std::move(probe_join));
    GroupId join_group = memo.copyIn(probe_join_tree);

    std::vector<std::unique_ptr<GroupExpr>> result;
    result.push_back(std::make_unique<GroupExpr>(INVALID_EXPR_ID, expr.group_id, cloneBoundLogicalOperator(expr.op),
                                                 std::vector<GroupId>{join_group}));
    return result;
}

} // namespace optimizer
} // namespace eugraph
