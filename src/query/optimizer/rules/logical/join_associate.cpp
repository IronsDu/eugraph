#include "query/optimizer/rules/logical/join_associate.hpp"
#include "query/optimizer/framework/bindery.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/optimizer/logical_model/operator_clone.hpp"
#include "query/planner/bound_logical_plan.hpp"
#include "query/planner/logical_plan/operator/bound_binary_join_op.hpp"

namespace eugraph {
namespace optimizer {
namespace {

bool commutableType(binder::JoinType type) {
    return type == binder::JoinType::Cross || type == binder::JoinType::Inner;
}

bool matchSatisfiesCondition(const BoundMatch& match, Memo& memo) {
    if (!memo.commuteSafe())
        return false;
    if (match.expr_id == INVALID_EXPR_ID || match.children.size() != 2)
        return false;
    if (match.children[0].expr_id == INVALID_EXPR_ID)
        return false;

    const GroupExpr& outer_expr = memo.getExpr(match.expr_id);
    const GroupExpr& inner_expr = memo.getExpr(match.children[0].expr_id);
    if (outer_expr.child_groups.size() != 2 || inner_expr.child_groups.size() != 2)
        return false;

    const auto* outer = std::get_if<std::unique_ptr<binder::BoundBinaryJoinOp>>(&outer_expr.op);
    const auto* inner = std::get_if<std::unique_ptr<binder::BoundBinaryJoinOp>>(&inner_expr.op);
    if (!outer || !*outer || !inner || !*inner)
        return false;
    return commutableType((*outer)->join_type) && commutableType((*inner)->join_type);
}

std::unique_ptr<GroupExpr> buildRotatedJoin(const BoundMatch& match, Memo& memo) {
    if (!matchSatisfiesCondition(match, memo))
        return nullptr;

    const GroupExpr& outer_expr = memo.getExpr(match.expr_id);
    const GroupExpr& inner_expr = memo.getExpr(match.children[0].expr_id);
    const auto* outer_op = std::get_if<std::unique_ptr<binder::BoundBinaryJoinOp>>(&outer_expr.op);
    const auto* inner_op = std::get_if<std::unique_ptr<binder::BoundBinaryJoinOp>>(&inner_expr.op);
    if (!outer_op || !*outer_op || !inner_op || !*inner_op)
        return nullptr;

    const GroupId a_group = memo.resolveGroup(inner_expr.child_groups[0]);
    const GroupId b_group = memo.resolveGroup(inner_expr.child_groups[1]);
    const GroupId c_group = memo.resolveGroup(outer_expr.child_groups[1]);
    const GroupId root_group = memo.resolveGroup(outer_expr.group_id);

    // Clone join conditions before createGroupWithExpr (which may grow memo.exprs_).
    std::vector<binder::BoundExpression> combined_conditions;
    combined_conditions.reserve((*inner_op)->join_conditions.size() + (*outer_op)->join_conditions.size());
    for (const auto& cond : (*inner_op)->join_conditions)
        combined_conditions.push_back(cloneBoundExpression(cond));
    for (const auto& cond : (*outer_op)->join_conditions)
        combined_conditions.push_back(cloneBoundExpression(cond));
    const binder::JoinType join_type = (*outer_op)->join_type;

    auto new_inner = std::make_unique<binder::BoundBinaryJoinOp>();
    new_inner->join_type = join_type;
    GroupExpr* new_inner_expr =
        memo.createGroupWithExpr(binder::BoundLogicalOperator(std::move(new_inner)), {b_group, c_group});
    if (new_inner_expr == nullptr)
        return nullptr;

    auto new_outer = std::make_unique<binder::BoundBinaryJoinOp>();
    new_outer->join_type = join_type;
    // join_conditions 是逻辑 hint；Filter 仍保留原谓词。重排后统一挂到最外层，
    // 保持“这是 equi-join”的信息，不把条件下放到错误子树。
    new_outer->join_conditions = std::move(combined_conditions);

    return std::make_unique<GroupExpr>(INVALID_EXPR_ID, root_group, binder::BoundLogicalOperator(std::move(new_outer)),
                                       std::vector<GroupId>{a_group, new_inner_expr->group_id});
}

} // namespace

PatternNode JoinAssociateRule::pattern() const {
    return PatternNode{OptNodeType::BinaryJoin,
                       {PatternNode{OptNodeType::BinaryJoin, {PatternNode::wildcard(), PatternNode::wildcard()}},
                        PatternNode::wildcard()}};
}

bool JoinAssociateRule::condition(const BoundMatch& match, Memo& memo) const {
    return matchSatisfiesCondition(match, memo);
}

bool JoinAssociateRule::condition(GroupExpr& expr, Memo& memo) const {
    Bindery bindery(expr, pattern(), memo);
    while (bindery.advance()) {
        if (matchSatisfiesCondition(bindery.current(), memo))
            return true;
    }
    return false;
}

std::vector<std::unique_ptr<GroupExpr>> JoinAssociateRule::substitute(const BoundMatch& match, Memo& memo) const {
    std::vector<std::unique_ptr<GroupExpr>> out;
    if (auto ge = buildRotatedJoin(match, memo))
        out.push_back(std::move(ge));
    return out;
}

std::vector<std::unique_ptr<GroupExpr>> JoinAssociateRule::substitute(GroupExpr& expr, Memo& memo) const {
    std::vector<std::unique_ptr<GroupExpr>> out;
    Bindery bindery(expr, pattern(), memo);
    while (bindery.advance()) {
        if (auto ge = buildRotatedJoin(bindery.current(), memo))
            out.push_back(std::move(ge));
    }
    return out;
}

} // namespace optimizer
} // namespace eugraph
