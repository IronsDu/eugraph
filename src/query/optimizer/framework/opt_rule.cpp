#include "query/optimizer/framework/opt_rule.hpp"

#include "query/optimizer/framework/bindery.hpp"
#include "query/optimizer/framework/logical_op_descriptor.hpp"

namespace eugraph {
namespace optimizer {

OptNodeType nodeTypeFromVariantIndex(size_t index) {
    return logicalOpDescriptorForIndex(index).node_type;
}

bool OptRule::topMatch(const GroupExpr& expr) const {
    const PatternNode& p = pattern();
    if (p.isWildcard())
        return true;
    OptNodeType actual = nodeTypeFromVariantIndex(expr.op.index());
    return actual == p.type;
}

bool OptRule::fullMatch(const GroupExpr& expr, Memo& memo) const {
    Bindery bindery(expr, pattern(), memo);
    return bindery.advance();
}

bool OptRule::condition(const BoundMatch& match, Memo& memo) const {
    if (match.expr_id == INVALID_EXPR_ID)
        return false;
    return condition(memo.getExpr(match.expr_id), memo);
}

std::vector<std::unique_ptr<GroupExpr>> OptRule::substitute(const BoundMatch& match, Memo& memo) const {
    if (match.expr_id == INVALID_EXPR_ID)
        return {};
    return substitute(memo.getExpr(match.expr_id), memo);
}

void RuleSet::addRule(std::unique_ptr<OptRule> rule) {
    if (rules_.size() >= GroupExpr::kMaxRules)
        throw std::logic_error("RuleSet exceeds GroupExpr::kMaxRules");
    const int idx = static_cast<int>(rules_.size());
    const std::string added_name = rule->name();
    rule->setIndex(idx);
    name_to_index_[added_name] = idx;

    // Resolve the newly added rule's subsumption mask against already-registered
    // rules (including itself for self-symmetric rules like JoinCommute).
    for (const auto& target : rule->subsumedRuleNames()) {
        auto it = name_to_index_.find(target);
        if (it != name_to_index_.end())
            rule->addSubsumedRule(it->second);
    }

    // Back-fill any earlier rule whose subsumedRuleNames() referenced this rule.
    for (auto& existing : rules_) {
        for (const auto& target : existing->subsumedRuleNames()) {
            if (target == added_name)
                existing->addSubsumedRule(idx);
        }
    }

    rules_.push_back(std::move(rule));
}

} // namespace optimizer
} // namespace eugraph
