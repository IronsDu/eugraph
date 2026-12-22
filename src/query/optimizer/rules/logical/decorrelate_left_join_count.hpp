#pragma once

#include "query/optimizer/framework/opt_rule.hpp"

namespace eugraph {
namespace optimizer {

/// Decorrelates the OPTIONAL-MATCH count shape
///   Aggregate(forum, count(post))
///     LeftJoin(L = Aggregate(forum, collect(friend) AS friends),
///              R = Filter(friend IN friends) o Expand(post->friend) o Expand(forum->post) o CorrelatedSource)
/// into a global hash join over the friend memberships and the friends' posts:
///   Aggregate(forum, count(post))
///     UnionAll(
///       Project(forum,post) HashJoin(DistinctMembership(friend,forum), FriendPosts(friend,post,forum)),
///       Project(forum,NULL) DistinctForum(Membership))
///
/// The membership feed and the original DISTINCT friend set are taken from the
/// left pipeline instead of re-deriving them from the collected per-forum
/// friend lists. FriendPosts reverses the two relationship steps; the second
/// reversed traversal drops non-forum messages, preserving the original path
/// semantics. The membership hash join is allowed to spill because its build
/// side can exceed the default fail-fast row budget. It is a logical
/// equivalence rule: the original LeftJoin expression remains in the memo and
/// CBO prices the Union plan against it.
class DecorrelateLeftJoinCountRule : public OptRule {
public:
    std::string name() const override {
        return "DecorrelateLeftJoinCount";
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

} // namespace optimizer
} // namespace eugraph
