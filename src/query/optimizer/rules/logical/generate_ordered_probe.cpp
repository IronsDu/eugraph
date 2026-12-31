#include "query/optimizer/rules/logical/generate_ordered_probe.hpp"
#include "query/catalog/catalog.hpp"
#include "query/optimizer/logical_model/operator_clone.hpp"

#include "common/config/env_vars.hpp"
#include "query/optimizer/analysis/index_condition.hpp"
#include "query/optimizer/analysis/order_analysis.hpp"
#include "query/optimizer/analysis/slot_refs.hpp"
#include "query/optimizer/framework/log_prop.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/optimizer/framework/order_key.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_logical_plan.hpp"
#include "query/planner/logical_plan/operator/bound_aggregate_op.hpp"
#include "query/planner/logical_plan/operator/bound_expand_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_index_probe_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_index_probe_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_sort_op.hpp"
#include "query/planner/logical_plan/operator/bound_unwind_op.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <optional>
#include <spdlog/spdlog.h>
#include <string>
#include <unordered_set>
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

/// Drop the Aggregate -> Unwind list column from the join's build side when no
/// ancestor or Sort expression observes it. The anchor's list is a pass-through
/// value shared by every unwound row; a hash join build retains every build
/// column for every row, so carrying the list would copy the shared handle and
/// (in memory accounting) its payload for each friend row. The Unwind variable
/// is the join key and is always retained. We only prune when the Sort has
/// Project parents we can read and the anchor is exactly one Aggregate column
/// unfolded by one Unwind, so the remaining columns are known.
std::optional<GroupId> prunedAnchorInput(Memo& memo, GroupId anchor_gid, GroupId sort_gid,
                                         const binder::BoundSortOp& sort_op, const binder::BoundExpandOp& expand_op) {
    Group& anchor_group = memo.getGroup(anchor_gid);
    if (anchor_group.logical_exprs.size() != 1)
        return std::nullopt;
    GroupExpr& anchor_expr = memo.getExpr(anchor_group.logical_exprs[0]);
    const auto* unwind_ptr = std::get_if<std::unique_ptr<binder::BoundUnwindOp>>(&anchor_expr.op);
    if (!unwind_ptr || !*unwind_ptr || anchor_expr.child_groups.size() != 1)
        return std::nullopt;
    const binder::BoundUnwindOp& unwind = **unwind_ptr;
    if (unwind.variable_column_index != 1 || unwind.variable != expand_op.src_variable ||
        unwind.variable_slot_id == binder::INVALID_SLOT_ID || unwind.variable_slot_id != expand_op.src_slot_id)
        return std::nullopt;
    const auto* list_ref = std::get_if<binder::BoundColumnRef>(&unwind.list_expr);
    if (!list_ref || list_ref->column_index != 0 || list_ref->slot_id == binder::INVALID_SLOT_ID ||
        list_ref->type.kind != binder::BoundTypeKind::LIST || !list_ref->type.element_type)
        return std::nullopt;

    Group& aggregate_group = memo.getGroup(anchor_expr.child_groups[0]);
    if (aggregate_group.logical_exprs.size() != 1)
        return std::nullopt;
    GroupExpr& aggregate_expr = memo.getExpr(aggregate_group.logical_exprs[0]);
    const auto* aggregate_ptr = std::get_if<std::unique_ptr<binder::BoundAggregateOp>>(&aggregate_expr.op);
    if (!aggregate_ptr || !*aggregate_ptr || !(*aggregate_ptr)->group_keys.empty() ||
        (*aggregate_ptr)->aggregates.size() != 1)
        return std::nullopt;

    std::unordered_set<binder::SlotId> used;
    bool has_parent = false;
    for (size_t gid = 0; gid < memo.groupCount(); ++gid) {
        if (gid == static_cast<size_t>(sort_gid))
            continue;
        Group& group = memo.getGroup(static_cast<GroupId>(gid));
        for (ExprId eid : group.logical_exprs) {
            GroupExpr& candidate = memo.getExpr(eid);
            if (std::find(candidate.child_groups.begin(), candidate.child_groups.end(), sort_gid) ==
                candidate.child_groups.end())
                continue;
            has_parent = true;
            const auto* project_ptr = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&candidate.op);
            if (!project_ptr || !*project_ptr)
                return std::nullopt;
            for (const auto& item : (*project_ptr)->items)
                collectExprSlots(item.expr, used);
        }
    }
    if (!has_parent)
        return std::nullopt;
    for (const auto& item : sort_op.items)
        collectExprSlots(item.expr, used);
    if (used.count(list_ref->slot_id) != 0)
        return std::nullopt;

    binder::BoundProjectOp project;
    binder::BoundProjectOp::ProjectItem friend_item;
    friend_item.expr = binder::BoundExpression(binder::BoundColumnRef(
        unwind.variable_column_index, *list_ref->type.element_type, unwind.variable, unwind.variable_slot_id));
    friend_item.alias = unwind.variable;
    friend_item.result_type = *list_ref->type.element_type;
    friend_item.slot = unwind.variable_slot_id;
    project.items.push_back(std::move(friend_item));
    GroupExpr* project_expr = memo.createGroupWithExpr(
        binder::BoundLogicalOperator(std::make_unique<binder::BoundProjectOp>(std::move(project))), {anchor_gid});
    return project_expr ? std::optional<GroupId>(project_expr->group_id) : std::nullopt;
}

} // namespace

PatternNode GenerateOrderedProbeJoinRule::pattern() const {
    return {OptNodeType::Sort, {{}}};
}

std::vector<std::unique_ptr<GroupExpr>> GenerateOrderedProbeJoinRule::substitute(GroupExpr& expr, Memo& memo) const {
    static const bool debug = std::getenv(config::kEnvPlanDebug) != nullptr;
    if (std::getenv(config::kEnvOrderedProbeOff) != nullptr || !memo.commuteSafe() || memo.getCatalog() == nullptr)
        return {};
    if (expr.child_groups.size() != 1)
        return {};

    const auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&expr.op);
    if (sort == nullptr || !*sort)
        return {};
    // The index-ordered access path pays a fixed hash/index setup and can only
    // stop at operator output-chunk boundaries. Below one default output chunk
    // the dynamic-boundary TopN plan is cheaper; keep the ordered-probe candidate
    // for larger inputs where the early stop can amortize.
    const LogProp& sort_input_lp = memo.getGroup(expr.child_groups[0]).getLogProp(memo, memo.getCatalog());
    if (sort_input_lp.cardinality < kMinLargeInputRows)
        return {};
    // This candidate exists to turn the fused LIMIT into an early stop.
    if (!(*sort)->top_n.has_value()) {
        if (debug)
            spdlog::info("[ORDERED] no top_n");
        return {};
    }
    const std::vector<OrderKey> required = sortKeysOf(**sort, nullptr, memo.getSlotSemantics());
    if (required.empty()) {
        if (debug)
            spdlog::info("[ORDERED] no required order keys");
        return {};
    }

    // Shape: Sort <- Filter <- Expand. The Filter group may already carry the
    // R1 IndexProbeJoin alternative, so find the Filter expression rather than
    // demanding it be the group's only logical alternative.
    const GroupId filter_gid = expr.child_groups[0];
    const binder::BoundFilterOp* filter = nullptr;
    GroupId expand_gid = INVALID_GROUP_ID;
    for (ExprId eid : memo.getGroup(filter_gid).logical_exprs) {
        GroupExpr& candidate = memo.getExpr(eid);
        if (candidate.child_groups.size() != 1)
            continue;
        if (const auto* fp = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&candidate.op); fp != nullptr && *fp) {
            filter = fp->get();
            expand_gid = candidate.child_groups[0];
            break;
        }
    }
    if (filter == nullptr) {
        if (debug)
            spdlog::info("[ORDERED] no Filter alternative in sort child group");
        return {};
    }
    const binder::BoundExpandOp* expand = nullptr;
    GroupId anchor_gid = INVALID_GROUP_ID;
    for (ExprId eid : memo.getGroup(expand_gid).logical_exprs) {
        GroupExpr& candidate = memo.getExpr(eid);
        if (candidate.child_groups.size() != 1)
            continue;
        if (const auto* ep = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(&candidate.op); ep != nullptr && *ep) {
            expand = ep->get();
            anchor_gid = candidate.child_groups[0];
            break;
        }
    }
    if (expand == nullptr || anchor_gid == INVALID_GROUP_ID) {
        if (debug)
            spdlog::info("[ORDERED] no Expand under Filter");
        return {};
    }
    const auto& ex = *expand;
    if (ex.dst_slot_id == binder::INVALID_SLOT_ID || ex.dst_label_ids.size() != 1 || ex.edge_label_ids.size() != 1)
        return {};

    // Predicate: every conjunct is a weak comparison on the same property of
    // the Expand destination; equality and ranges cannot be mixed in one probe.
    std::vector<const binder::BoundExpression*> conjuncts;
    splitConjuncts(filter->predicate, conjuncts);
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
    // covers at least the leading required Sort key. A full coverage lets the
    // Sort stream; a leading prefix is handed to the prefix-streaming TopN
    // candidate, which stops the ordered child at the heap boundary. Reverse
    // traversal is offered only for an ASC leading accessor and an upper range
    // bound (the cursor starts at the last key below that bound).
    const LabelDef::IndexDef* chosen = nullptr;
    bool chosen_reverse = false;
    size_t best_prefix = 0;
    auto covered_prefix = [&](const std::vector<OrderKey>& provided) -> size_t {
        const size_t n = std::min(provided.size(), required.size());
        for (size_t k = n; k > 0; --k) {
            std::vector<OrderKey> prefix(required.begin(), required.begin() + static_cast<std::ptrdiff_t>(k));
            if (orderCoversResolved(provided, prefix, memo.getSlotSemantics()))
                return k;
        }
        return 0;
    };
    const size_t start = equality.has_value() ? 1 : 0;
    for (const auto& index : label.indexes) {
        if (index.index_id == 0 || index.state != IndexState::PUBLIC || !indexEncodingSupported(index) ||
            index.accessors.empty())
            continue;
        const auto& first = index.accessors.front();
        if (first.is_strong || first.property_name != property_name)
            continue;
        auto provided = indexAccessorOrder(label, index, ex.dst_slot_id, start);
        if (provided.empty())
            continue;
        const size_t forward_prefix = covered_prefix(provided);
        if (forward_prefix > best_prefix || (forward_prefix == required.size() && chosen == nullptr)) {
            chosen = &index;
            chosen_reverse = false;
            best_prefix = forward_prefix;
        }
        // Reverse traversal of an ASC leading accessor turns its ASC order into
        // DESC. It needs a value upper bound to become the cursor's key-space
        // start, and an equality-pinned leading component is not supported.
        if (!equality.has_value() && range.upper.has_value() && first.ascending) {
            auto reversed = provided;
            for (auto& key : reversed)
                key.ascending = !key.ascending;
            const size_t reverse_prefix = covered_prefix(reversed);
            if (reverse_prefix > best_prefix) {
                chosen = &index;
                chosen_reverse = true;
                best_prefix = reverse_prefix;
            }
        }
    }
    if (chosen == nullptr || best_prefix == 0) {
        if (debug)
            spdlog::info("[ORDERED] no index covers a required prefix (required={})", required.size());
        return {};
    }
    if (debug)
        spdlog::info("[ORDERED] index={} reverse={} prefix={}/{}", chosen->index_id, chosen_reverse, best_prefix,
                     required.size());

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
    probe.reverse_scan = chosen_reverse;
    probe.require_probe_stream = true;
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
    GroupId anchor_input = anchor_gid;
    if (auto pruned = prunedAnchorInput(memo, anchor_gid, expr.group_id, **sort, ex); pruned.has_value()) {
        anchor_input = *pruned;
        if (debug)
            spdlog::info("[ORDERED] pruned unused anchor columns: anchor_group={} -> {}", anchor_gid, anchor_input);
    }
    probe_join.anchor = memo.copyOut(anchor_input);
    probe_join.probe = probe;
    binder::BoundLogicalOperator probe_join_tree =
        std::make_unique<binder::BoundIndexProbeJoinOp>(std::move(probe_join));
    GroupId join_group = memo.copyIn(probe_join_tree);

    binder::BoundLogicalOperator sort_candidate = cloneBoundLogicalOperator(expr.op);
    if (auto* sort_op = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&sort_candidate); sort_op && *sort_op)
        (*sort_op)->ordered_probe_verified = true;
    std::vector<std::unique_ptr<GroupExpr>> result;
    result.push_back(std::make_unique<GroupExpr>(INVALID_EXPR_ID, expr.group_id, std::move(sort_candidate),
                                                 std::vector<GroupId>{join_group}));
    return result;
}

} // namespace optimizer
} // namespace eugraph
