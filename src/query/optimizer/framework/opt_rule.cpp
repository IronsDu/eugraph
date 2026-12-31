#include "query/optimizer/framework/opt_rule.hpp"

#include "query/optimizer/framework/logical_op_descriptor.hpp"

namespace eugraph {
namespace optimizer {

OptNodeType nodeTypeFromVariantIndex(size_t index) {
    return logicalOpDescriptorForIndex(index).node_type;
}

bool OptRule::topMatch(const GroupExpr& expr) const {
    const PatternNode& p = pattern();
    // Always compare root type. The "empty children = wildcard" semantics
    // applies only when a pattern node is used as a CHILD of another pattern
    // (handled in matchNode); a top-level pattern must match its declared
    // operator type.
    OptNodeType actual = nodeTypeFromVariantIndex(expr.op.index());
    return actual == p.type;
}

bool OptRule::fullMatch(const GroupExpr& expr, Memo& memo) const {
    return matchNode(pattern(), expr, memo);
}

bool OptRule::matchNode(const PatternNode& pattern, const GroupExpr& expr, Memo& memo) const {
    // A default-constructed PatternNode (Singleton, no children) is the
    // subtree wildcard used by `PatternNode{T, {{}}}`. It must match any child
    // operator, not only a literal Singleton child.
    if (pattern.children.empty() && pattern.type == OptNodeType::Singleton)
        return true;

    // Root operator must match
    OptNodeType actual = nodeTypeFromVariantIndex(expr.op.index());
    if (actual != pattern.type)
        return false;

    // If pattern is a leaf (no children), match any subtree (wildcard)
    if (pattern.children.empty())
        return true;

    // Pattern has children — must match child groups
    if (expr.child_groups.size() < pattern.children.size())
        return false;

    // For each pattern child, check if the corresponding child group
    // contains at least one expression matching the pattern child.
    // (Columbia: BINDERY creates group binderys for each input)
    for (size_t i = 0; i < pattern.children.size(); ++i) {
        const auto& child_pattern = pattern.children[i];
        GroupId child_gid = expr.child_groups[i];
        Group& child_group = memo.getGroup(child_gid);

        bool found_match = false;
        for (ExprId child_eid : child_group.logical_exprs) {
            GroupExpr& child_expr = memo.getExpr(child_eid);
            if (matchNode(child_pattern, child_expr, memo)) {
                found_match = true;
                break;
            }
        }
        if (!found_match)
            return false;
    }

    return true;
}

} // namespace optimizer
} // namespace eugraph
