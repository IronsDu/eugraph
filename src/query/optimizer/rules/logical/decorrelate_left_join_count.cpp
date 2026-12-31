#include "query/optimizer/rules/logical/decorrelate_left_join_count.hpp"
#include "query/optimizer/logical_model/operator_clone.hpp"
#include "query/planner/bound_logical_plan.hpp"

#include "common/config/env_vars.hpp"
#include "query/optimizer/framework/log_prop.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/planner/bound_expression/bound_binary_op.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_function_call.hpp"
#include "query/planner/bound_expression/bound_literal.hpp"
#include "query/planner/bound_expression/bound_variable_ref.hpp"
#include "query/planner/logical_plan/operator/bound_aggregate_op.hpp"
#include "query/planner/logical_plan/operator/bound_binary_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_correlated_source_op.hpp"
#include "query/planner/logical_plan/operator/bound_distinct_op.hpp"
#include "query/planner/logical_plan/operator/bound_expand_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_left_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_union_op.hpp"
#include "query/planner/logical_plan/operator/bound_unwind_op.hpp"
#include "query/planner/logical_plan/operator/join_type.hpp"

#include <algorithm>
#include <cstdlib>
#include <optional>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace eugraph {
namespace optimizer {

namespace {

struct Var {
    std::string name;
    binder::SlotId slot = binder::INVALID_SLOT_ID;
    binder::BoundType type;
    uint32_t column_index = 0;
};

std::optional<Var> columnVar(const binder::BoundExpression& expr) {
    const auto* ref = std::get_if<binder::BoundColumnRef>(&expr);
    if (ref == nullptr || ref->name.empty() || ref->slot_id == binder::INVALID_SLOT_ID)
        return std::nullopt;
    return Var{ref->name, ref->slot_id, ref->type, ref->column_index};
}

std::string expressionName(const binder::BoundExpression& expr) {
    if (const auto* ref = std::get_if<binder::BoundColumnRef>(&expr))
        return ref->name;
    if (const auto* ref = std::get_if<binder::BoundVariableRef>(&expr))
        return ref->name;
    return {};
}

struct RightChain {
    std::vector<const binder::BoundFilterOp*> filters;
    std::vector<const binder::BoundExpandOp*> expands;
    const binder::BoundCorrelatedSourceOp* source = nullptr;
};

bool predicateIsMembership(const binder::BoundExpression& predicate) {
    const auto* bin = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&predicate);
    return bin != nullptr && *bin && (*bin)->op == cypher::BinaryOperator::IN;
}

/// Walk the correlated right side from the LeftJoin's right child down to its
/// CorrelatedSource. A group may carry alternative expressions; only a unique
/// Filter / Expand / CorrelatedSource choice is accepted.
bool parseRightChain(Memo& memo, GroupId start, RightChain& chain) {
    GroupId current = start;
    for (int depth = 0; depth < 64; ++depth) {
        Group& group = memo.getGroup(current);
        const binder::BoundFilterOp* filter = nullptr;
        GroupId filter_child = INVALID_GROUP_ID;
        bool filter_is_membership = false;
        const binder::BoundExpandOp* expand = nullptr;
        GroupId expand_child = INVALID_GROUP_ID;
        const binder::BoundCorrelatedSourceOp* source = nullptr;
        for (ExprId eid : group.logical_exprs) {
            GroupExpr& expr = memo.getExpr(eid);
            if (const auto* op = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&expr.op); op && *op) {
                if (expr.child_groups.size() != 1)
                    return false;
                const bool membership = predicateIsMembership(op->get()->predicate);
                if (filter == nullptr || (membership && !filter_is_membership)) {
                    filter = op->get();
                    filter_child = expr.child_groups[0];
                    filter_is_membership = membership;
                }
            } else if (const auto* op = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(&expr.op); op && *op) {
                if (expr.child_groups.size() != 1)
                    return false;
                if (expand == nullptr) {
                    expand = op->get();
                    expand_child = expr.child_groups[0];
                }
            } else if (const auto* op = std::get_if<binder::BoundCorrelatedSourceOp>(&expr.op); op != nullptr) {
                if (source == nullptr)
                    source = op;
            }
        }
        const int choices = (filter != nullptr ? 1 : 0) + (expand != nullptr ? 1 : 0) + (source != nullptr ? 1 : 0);
        if (choices != 1)
            return false;
        if (filter != nullptr) {
            chain.filters.push_back(filter);
            current = filter_child;
            continue;
        }
        if (expand != nullptr) {
            chain.expands.push_back(expand);
            current = expand_child;
            continue;
        }
        chain.source = source;
        return true;
    }
    return false;
}

std::optional<cypher::RelationshipDirection> reversedDirection(cypher::RelationshipDirection direction) {
    switch (direction) {
    case cypher::RelationshipDirection::LEFT_TO_RIGHT:
        return cypher::RelationshipDirection::RIGHT_TO_LEFT;
    case cypher::RelationshipDirection::RIGHT_TO_LEFT:
        return cypher::RelationshipDirection::LEFT_TO_RIGHT;
    case cypher::RelationshipDirection::UNDIRECTED:
        return cypher::RelationshipDirection::UNDIRECTED;
    }
    return std::nullopt;
}

std::optional<const binder::BoundAggregateOp*> uniqueAggregate(Memo& memo, GroupId gid) {
    Group& group = memo.getGroup(gid);
    const binder::BoundAggregateOp* found = nullptr;
    for (ExprId eid : group.logical_exprs) {
        GroupExpr& expr = memo.getExpr(eid);
        if (const auto* op = std::get_if<std::unique_ptr<binder::BoundAggregateOp>>(&expr.op); op && *op) {
            if (found != nullptr)
                return std::nullopt;
            found = op->get();
        } else {
            return std::nullopt;
        }
    }
    if (found == nullptr)
        return std::nullopt;
    return found;
}

/// The left membership pipeline is L-Aggregate -> Filter* -> Expand(friend ->
/// forum). The Expand's child is the original DISTINCT friend set. Reusing it
/// for the post-by-friend scan avoids re-deriving the global friend set from
/// the per-forum collected lists (which would repeat the whole membership scan
/// for every union/friend branch).
struct MembershipFriendBase {
    const binder::BoundExpandOp* expand = nullptr;
    GroupId friend_group = INVALID_GROUP_ID;
    GroupId membership_group = INVALID_GROUP_ID;
};

std::optional<MembershipFriendBase>
membershipExpandFor(Memo& memo, GroupId left_gid, const binder::BoundAggregateOp& aggregate, const Var& friend_var) {
    Group& left_group = memo.getGroup(left_gid);
    const binder::BoundAggregateOp* found_aggregate = nullptr;
    GroupExpr* aggregate_expr = nullptr;
    for (ExprId eid : left_group.logical_exprs) {
        GroupExpr& expr = memo.getExpr(eid);
        if (const auto* op = std::get_if<std::unique_ptr<binder::BoundAggregateOp>>(&expr.op); op && *op) {
            if (found_aggregate != nullptr)
                return std::nullopt;
            found_aggregate = op->get();
            aggregate_expr = &expr;
        }
    }
    if (found_aggregate == nullptr || found_aggregate != &aggregate || aggregate_expr->child_groups.size() != 1)
        return std::nullopt;
    const GroupId membership_group = aggregate_expr->child_groups[0];
    GroupId current = membership_group;
    for (int depth = 0; depth < 64; ++depth) {
        Group& group = memo.getGroup(current);
        const binder::BoundExpandOp* expand = nullptr;
        GroupId expand_child = INVALID_GROUP_ID;
        GroupId chain_child = INVALID_GROUP_ID;
        int chain_count = 0;
        for (ExprId eid : group.logical_exprs) {
            GroupExpr& expr = memo.getExpr(eid);
            if (const auto* op = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(&expr.op); op && *op) {
                if (expand != nullptr || expr.child_groups.size() != 1)
                    return std::nullopt;
                expand = op->get();
                expand_child = expr.child_groups[0];
            } else if (std::holds_alternative<std::unique_ptr<binder::BoundFilterOp>>(expr.op) ||
                       std::holds_alternative<std::unique_ptr<binder::BoundProjectOp>>(expr.op) ||
                       std::holds_alternative<std::unique_ptr<binder::BoundDistinctOp>>(expr.op)) {
                if (expr.child_groups.size() == 1) {
                    if (chain_count > 0 && chain_child != expr.child_groups[0])
                        return std::nullopt;
                    chain_child = expr.child_groups[0];
                    ++chain_count;
                }
            }
        }
        if (expand != nullptr) {
            if (expand->src_variable != friend_var.name)
                return std::nullopt;
            return MembershipFriendBase{expand, expand_child, membership_group};
        }
        if (chain_count != 1)
            return std::nullopt;
        current = chain_child;
    }
    return std::nullopt;
}

binder::BoundProjectOp::ProjectItem projectItem(binder::BoundExpression expr, std::string alias, binder::BoundType type,
                                                binder::SlotId slot) {
    binder::BoundProjectOp::ProjectItem item;
    item.expr = std::move(expr);
    item.alias = std::move(alias);
    item.result_type = std::move(type);
    item.slot = slot;
    return item;
}

binder::BoundColumnRef columnRef(uint32_t index, const binder::BoundType& type, const std::string& name,
                                 binder::SlotId slot) {
    return binder::BoundColumnRef(index, type, name, slot);
}

binder::BoundExpression equality(binder::BoundColumnRef left, binder::BoundColumnRef right) {
    binder::BoundBinaryOp op;
    op.op = cypher::BinaryOperator::EQ;
    op.left = binder::BoundExpression(std::move(left));
    op.right = binder::BoundExpression(std::move(right));
    op.result_type = binder::BoundType::Bool();
    return binder::BoundExpression(std::make_unique<binder::BoundBinaryOp>(std::move(op)));
}

GroupId makeGroup(Memo& memo, binder::BoundLogicalOperator op, std::vector<GroupId> children) {
    GroupExpr* expr = memo.createGroupWithExpr(std::move(op), std::move(children));
    return expr != nullptr ? expr->group_id : INVALID_GROUP_ID;
}

} // namespace

PatternNode DecorrelateLeftJoinCountRule::pattern() const {
    return {OptNodeType::Aggregate, {{}}};
}

std::vector<std::unique_ptr<GroupExpr>> DecorrelateLeftJoinCountRule::substitute(GroupExpr& expr, Memo& memo) const {
    if (std::getenv(config::kEnvDecorrelateCountLeftJoinOff) != nullptr || !memo.commuteSafe() ||
        memo.getCatalog() == nullptr)
        return {};
    if (expr.child_groups.size() != 1)
        return {};

    const auto* aggregate_ptr = std::get_if<std::unique_ptr<binder::BoundAggregateOp>>(&expr.op);
    if (aggregate_ptr == nullptr || !*aggregate_ptr)
        return {};
    const binder::BoundAggregateOp& final_aggregate = **aggregate_ptr;
    if (final_aggregate.group_keys.size() != 1 || final_aggregate.aggregates.size() != 1)
        return {};
    const binder::BoundAggregateOp::AggregateItem& final_item = final_aggregate.aggregates[0];
    if (final_item.function_name != "count" || final_item.distinct || final_item.arguments.size() != 1)
        return {};
    const std::optional<Var> final_forum = columnVar(final_aggregate.group_keys[0]);
    const std::optional<Var> final_post = columnVar(final_item.arguments[0]);
    if (!final_forum || !final_post)
        return {};

    // The final Aggregate must consume a LeftJoin whose left input is the
    // per-forum friend list. Groups may contain other alternatives; a unique
    // LeftJoin candidate is required.
    const GroupId left_join_gid = expr.child_groups[0];
    const binder::BoundLeftJoinOp* left_join = nullptr;
    GroupExpr* left_join_expr = nullptr;
    for (ExprId eid : memo.getGroup(left_join_gid).logical_exprs) {
        GroupExpr& candidate = memo.getExpr(eid);
        if (const auto* op = std::get_if<std::unique_ptr<binder::BoundLeftJoinOp>>(&candidate.op); op && *op) {
            if (left_join != nullptr)
                return {};
            left_join = op->get();
            left_join_expr = &candidate;
        }
    }
    if (left_join == nullptr || left_join_expr->child_groups.size() != 2)
        return {};
    const GroupId left_gid = left_join_expr->child_groups[0];
    const GroupId right_gid = left_join_expr->child_groups[1];

    const auto left_aggregate = uniqueAggregate(memo, left_gid);
    if (!left_aggregate)
        return {};
    // The decorrelation trade (global friend-message scan and hash join) only
    // pays off when the per-left-row correlated plan would be re-executed for a
    // large left side. Stay with the original LeftJoin below one output chunk;
    // this keeps small inputs on the original plan without special-casing data.
    const double left_rows = memo.getGroup(left_gid).getLogProp(memo, memo.getCatalog()).cardinality;
    if (left_rows < kMinLargeInputRows)
        return {};
    const binder::BoundAggregateOp& l_agg = **left_aggregate;
    if (l_agg.group_keys.size() != 1 || l_agg.aggregates.size() != 1)
        return {};
    const binder::BoundAggregateOp::AggregateItem& l_item = l_agg.aggregates[0];
    if (l_item.function_name != "collect" || l_item.arguments.size() != 1 || l_item.alias.empty())
        return {};
    const std::optional<Var> l_forum = columnVar(l_agg.group_keys[0]);
    const std::optional<Var> l_friend = columnVar(l_item.arguments[0]);
    if (!l_forum || !l_friend)
        return {};
    if (l_forum->name != final_forum->name)
        return {};

    const auto friend_base = membershipExpandFor(memo, left_gid, l_agg, *l_friend);
    if (!friend_base)
        return {};

    RightChain chain;
    if (!parseRightChain(memo, right_gid, chain) || chain.source == nullptr || chain.expands.size() != 2)
        return {};
    const binder::BoundExpandOp& top_expand = *chain.expands[0];
    const binder::BoundExpandOp& second_expand = *chain.expands[1];

    if (top_expand.src_variable != final_post->name || second_expand.dst_variable != final_post->name ||
        second_expand.src_variable != final_forum->name)
        return {};
    if (top_expand.edge_variable.empty() || second_expand.edge_variable.empty() ||
        top_expand.edge_variable == second_expand.edge_variable)
        return {};
    if (top_expand.edge_label_ids.size() != 1 || second_expand.edge_label_ids.size() != 1 ||
        top_expand.edge_label_ids == second_expand.edge_label_ids)
        return {};
    if (top_expand.all_edge_labels || second_expand.all_edge_labels || !top_expand.dst_label_ids.empty() ||
        !second_expand.dst_label_ids.empty())
        return {};
    if (top_expand.dst_slot_id == binder::INVALID_SLOT_ID || top_expand.edge_slot_id == binder::INVALID_SLOT_ID ||
        second_expand.edge_slot_id == binder::INVALID_SLOT_ID)
        return {};
    const auto top_direction = reversedDirection(top_expand.direction);
    const auto second_direction = reversedDirection(second_expand.direction);
    if (!top_direction || !second_direction)
        return {};

    // CorrelatedSource must expose exactly the outer forum and friend list the
    // rewritten global plan needs; extra outer variables would mean the right
    // side depends on more left columns and the decorrelation is not this shape.
    if (chain.source->variables.size() != 2)
        return {};
    bool source_has_forum = false;
    bool source_has_friends = false;
    for (const std::string& variable : chain.source->variables) {
        if (variable == final_forum->name)
            source_has_forum = true;
        else if (variable == l_item.alias)
            source_has_friends = true;
    }
    if (!source_has_forum || !source_has_friends)
        return {};

    const binder::BoundFilterOp* member_filter = nullptr;
    std::vector<const binder::BoundFunctionCall*> uniqueness_filters;
    for (const binder::BoundFilterOp* filter : chain.filters) {
        if (const auto* pred = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&filter->predicate); pred && *pred) {
            if ((*pred)->op != cypher::BinaryOperator::IN || member_filter != nullptr)
                return {};
            member_filter = filter;
        } else if (const auto* call = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&filter->predicate);
                   call && *call) {
            if ((*call)->func_def == nullptr || (*call)->func_def->name != "__edge_unique")
                return {};
            uniqueness_filters.push_back(call->get());
        } else {
            return {};
        }
    }
    if (member_filter == nullptr)
        return {};
    const auto* member_in = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&member_filter->predicate);
    const std::optional<Var> member_friend = columnVar((*member_in)->left);
    const std::optional<Var> member_friends = columnVar((*member_in)->right);
    if (!member_friend || !member_friends)
        return {};
    if (member_friend->name != top_expand.dst_variable || member_friend->slot != top_expand.dst_slot_id ||
        member_friends->name != l_item.alias || member_friends->type.kind != binder::BoundTypeKind::LIST ||
        !member_friends->type.element_type)
        return {};
    for (const binder::BoundFunctionCall* call : uniqueness_filters) {
        if (call->args.size() != 2)
            return {};
        std::unordered_set<std::string> names;
        for (const auto& arg : call->args) {
            const std::string name = expressionName(arg);
            if (name.empty())
                return {};
            names.insert(name);
        }
        if (names.size() != 2 || names.count(top_expand.edge_variable) == 0 ||
            names.count(second_expand.edge_variable) == 0)
            return {};
    }

    // The join inputs carry copied keys with private slots. The membership and
    // friend-base streams are read from the original left pipeline, never from
    // the collected per-forum friend lists.
    static constexpr binder::SlotId kTempFriendSlot = 0xFFFF0000U;
    static constexpr binder::SlotId kTempForumSlot = 0xFFFF0001U;
    static constexpr binder::SlotId kTempLeftFriendSlot = 0xFFFF0002U;
    // The two join keys must not share names across the two join inputs: the
    // lowering resolves a key by slot first and then by name, so a duplicate
    // name is ambiguous. These names exist only inside the rewritten branch.
    const std::string friend_key_name = "__decorr_friend_key";
    const std::string left_friend_key_name = "__decorr_left_friend_key";
    const std::string forum_key_name = "__decorr_forum_key";
    // The right join key is a copied identity, not a graph property carrier.
    // Declaring the copy's expression as ANY keeps the representation-lowering
    // pass from coalescing it onto the source friend's object slot (which is
    // also the left join key's slot, making the join sides indistinguishable).
    const binder::BoundType key_copy_type = binder::BoundType::Any();
    if (final_forum->slot == kTempFriendSlot || final_forum->slot == kTempForumSlot ||
        final_post->slot == kTempFriendSlot || final_post->slot == kTempForumSlot || l_forum->slot == kTempFriendSlot ||
        l_friend->slot == kTempFriendSlot || top_expand.edge_slot_id == kTempFriendSlot ||
        second_expand.edge_slot_id == kTempFriendSlot)
        return {};

    // M = distinct (forum, friend) memberships, read directly from the
    // membership feed instead of re-deriving it from the collected per-forum
    // friend lists.
    binder::BoundProjectOp membership_project;
    membership_project.items.push_back(projectItem(
        binder::BoundExpression(columnRef(l_forum->column_index, final_forum->type, l_forum->name, l_forum->slot)),
        final_forum->name, final_forum->type, final_forum->slot));
    membership_project.items.push_back(projectItem(
        binder::BoundExpression(columnRef(l_friend->column_index, l_friend->type, l_friend->name, l_friend->slot)),
        l_friend->name, l_friend->type, l_friend->slot));
    GroupId membership_make_gid = makeGroup(
        memo, binder::BoundLogicalOperator(std::make_unique<binder::BoundProjectOp>(std::move(membership_project))),
        {friend_base->membership_group});
    if (membership_make_gid == INVALID_GROUP_ID)
        return {};
    binder::BoundDistinctOp membership_distinct;
    GroupId membership_gid = makeGroup(
        memo, binder::BoundLogicalOperator(std::make_unique<binder::BoundDistinctOp>(std::move(membership_distinct))),
        {membership_make_gid});
    if (membership_gid == INVALID_GROUP_ID)
        return {};

    // The join's left input gets its own copy of the friend key. Sharing the
    // original friend column would let a graph-representation PE for the same
    // variable appear on both sides of the join, making the key ambiguous.
    binder::BoundProjectOp left_key_project;
    left_key_project.items.push_back(
        projectItem(binder::BoundExpression(columnRef(0, final_forum->type, final_forum->name, final_forum->slot)),
                    final_forum->name, final_forum->type, final_forum->slot));
    left_key_project.items.push_back(
        projectItem(binder::BoundExpression(columnRef(1, key_copy_type, l_friend->name, l_friend->slot)),
                    left_friend_key_name, l_friend->type, kTempLeftFriendSlot));
    GroupId left_key_gid = makeGroup(
        memo, binder::BoundLogicalOperator(std::make_unique<binder::BoundProjectOp>(std::move(left_key_project))),
        {membership_gid});
    if (left_key_gid == INVALID_GROUP_ID)
        return {};

    // Friend set for the post-by-friend scan.
    binder::BoundProjectOp friend_set_project;
    friend_set_project.items.push_back(
        projectItem(binder::BoundExpression(columnRef(friend_base->expand->src_column_index, key_copy_type,
                                                      l_friend->name, l_friend->slot)),
                    friend_key_name, binder::BoundType::VertexRef(), kTempFriendSlot));
    GroupId friend_make_gid = makeGroup(
        memo, binder::BoundLogicalOperator(std::make_unique<binder::BoundProjectOp>(std::move(friend_set_project))),
        {friend_base->friend_group});
    if (friend_make_gid == INVALID_GROUP_ID)
        return {};
    binder::BoundDistinctOp friend_distinct;
    GroupId friend_set_gid = makeGroup(
        memo, binder::BoundLogicalOperator(std::make_unique<binder::BoundDistinctOp>(std::move(friend_distinct))),
        {friend_make_gid});
    if (friend_set_gid == INVALID_GROUP_ID)
        return {};

    // P = Expand(friend -> post -> forum) using reversed edge directions.
    binder::BoundExpandOp post_expand;
    post_expand.src_variable = friend_key_name;
    post_expand.src_column_index = 0;
    post_expand.src_slot_id = kTempFriendSlot;
    post_expand.edge_variable = top_expand.edge_variable;
    post_expand.edge_column_index = 1;
    post_expand.edge_slot_id = top_expand.edge_slot_id;
    post_expand.dst_variable = final_post->name;
    post_expand.dst_column_index = 2;
    post_expand.dst_slot_id = final_post->slot;
    post_expand.edge_label_ids = top_expand.edge_label_ids;
    post_expand.direction = *top_direction;
    GroupId post_gid =
        makeGroup(memo, binder::BoundLogicalOperator(std::make_unique<binder::BoundExpandOp>(std::move(post_expand))),
                  {friend_set_gid});
    if (post_gid == INVALID_GROUP_ID)
        return {};

    binder::BoundExpandOp forum_expand;
    forum_expand.src_variable = final_post->name;
    forum_expand.src_column_index = 2;
    forum_expand.src_slot_id = final_post->slot;
    forum_expand.edge_variable = second_expand.edge_variable;
    forum_expand.edge_column_index = 3;
    forum_expand.edge_slot_id = second_expand.edge_slot_id;
    forum_expand.dst_column_index = 4;
    forum_expand.dst_slot_id = kTempForumSlot;
    forum_expand.dst_variable = forum_key_name;
    forum_expand.edge_label_ids = second_expand.edge_label_ids;
    forum_expand.direction = *second_direction;
    GroupId forum_gid =
        makeGroup(memo, binder::BoundLogicalOperator(std::make_unique<binder::BoundExpandOp>(std::move(forum_expand))),
                  {post_gid});
    if (forum_gid == INVALID_GROUP_ID)
        return {};

    // Hash join on (friend, forum). Both sides' keys use distinct slots.
    binder::BoundBinaryJoinOp join;
    join.join_type = binder::JoinType::Inner;
    join.allow_build_spill = true;
    join.join_conditions.push_back(equality(columnRef(1, key_copy_type, left_friend_key_name, kTempLeftFriendSlot),
                                            columnRef(0, key_copy_type, friend_key_name, kTempFriendSlot)));
    join.join_conditions.push_back(equality(columnRef(0, final_forum->type, final_forum->name, final_forum->slot),
                                            columnRef(4, final_forum->type, forum_key_name, kTempForumSlot)));
    GroupId join_gid =
        makeGroup(memo, binder::BoundLogicalOperator(std::make_unique<binder::BoundBinaryJoinOp>(std::move(join))),
                  {left_key_gid, forum_gid});
    if (join_gid == INVALID_GROUP_ID)
        return {};

    // Matched branch: keep (forum, post) only. The left forum carries the
    // materialized forum value used by the final query.
    binder::BoundProjectOp matched;
    matched.items.push_back(
        projectItem(binder::BoundExpression(columnRef(0, final_forum->type, final_forum->name, final_forum->slot)),
                    final_forum->name, final_forum->type, final_forum->slot));
    matched.items.push_back(
        projectItem(binder::BoundExpression(columnRef(4, final_post->type, final_post->name, final_post->slot)),
                    final_post->name, final_post->type, final_post->slot));
    GroupId matched_gid = makeGroup(
        memo, binder::BoundLogicalOperator(std::make_unique<binder::BoundProjectOp>(std::move(matched))), {join_gid});
    if (matched_gid == INVALID_GROUP_ID)
        return {};

    // Zero-match branch: one NULL-post row per forum present in the membership
    // feed. Reuse the feed directly (rather than the collected friend-list
    // aggregate) so the zero branch does not carry the friends list.
    binder::BoundProjectOp zero_forums_project;
    zero_forums_project.items.push_back(projectItem(
        binder::BoundExpression(columnRef(l_forum->column_index, final_forum->type, l_forum->name, l_forum->slot)),
        final_forum->name, final_forum->type, final_forum->slot));
    GroupId zero_forums_make_gid = makeGroup(
        memo, binder::BoundLogicalOperator(std::make_unique<binder::BoundProjectOp>(std::move(zero_forums_project))),
        {friend_base->membership_group});
    if (zero_forums_make_gid == INVALID_GROUP_ID)
        return {};
    binder::BoundDistinctOp zero_forums_distinct;
    GroupId zero_forums_gid = makeGroup(
        memo, binder::BoundLogicalOperator(std::make_unique<binder::BoundDistinctOp>(std::move(zero_forums_distinct))),
        {zero_forums_make_gid});
    if (zero_forums_gid == INVALID_GROUP_ID)
        return {};

    binder::BoundProjectOp zero;
    zero.items.push_back(
        projectItem(binder::BoundExpression(columnRef(0, final_forum->type, final_forum->name, final_forum->slot)),
                    final_forum->name, final_forum->type, final_forum->slot));
    binder::BoundLiteral null_post;
    null_post.type = final_post->type;
    zero.items.push_back(projectItem(binder::BoundExpression(std::move(null_post)), final_post->name, final_post->type,
                                     final_post->slot));
    GroupId zero_gid =
        makeGroup(memo, binder::BoundLogicalOperator(std::make_unique<binder::BoundProjectOp>(std::move(zero))),
                  {zero_forums_gid});
    if (zero_gid == INVALID_GROUP_ID)
        return {};

    binder::BoundUnionOp union_op;
    union_op.all = true;
    GroupId union_gid =
        makeGroup(memo, binder::BoundLogicalOperator(std::make_unique<binder::BoundUnionOp>(std::move(union_op))),
                  {matched_gid, zero_gid});
    if (union_gid == INVALID_GROUP_ID)
        return {};

    binder::BoundLogicalOperator candidate = cloneBoundLogicalOperator(expr.op);
    std::vector<std::unique_ptr<GroupExpr>> result;
    result.push_back(std::make_unique<GroupExpr>(INVALID_EXPR_ID, expr.group_id, std::move(candidate),
                                                 std::vector<GroupId>{union_gid}));
    return result;
}

} // namespace optimizer
} // namespace eugraph
