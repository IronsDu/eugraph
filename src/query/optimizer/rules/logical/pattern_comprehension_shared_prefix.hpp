#pragma once

#include "query/optimizer/framework/opt_rule.hpp"

namespace eugraph {

namespace function {
class FunctionRegistry;
}

namespace optimizer {

/// Turns two stacked pattern comprehensions whose correlated sub-plans differ
/// only in one destination label set and one constant weight into a
/// `BoundPatternComprehensionForkOp` candidate: the shared prefix (probe,
/// expands, endpoint filter, edge uniqueness) is executed once and each branch
/// replays it with its own label filter / weight / per-row collect.
///
/// This is a logical equivalence rule. CBO prices the candidate against the
/// two-apply alternative; the physical planner only instantiates the chosen
/// fork. The rule never allocates slots and never touches the binder.
class PatternComprehensionSharedPrefixRule : public OptRule {
public:
    /// `registry` resolves the `labels(vertex)` overload used to express the
    /// per-branch destination-label filter. May be null, in which case the
    /// rule produces no candidate (it never fabricates a function call).
    explicit PatternComprehensionSharedPrefixRule(const function::FunctionRegistry* registry) : registry_(registry) {}

    std::string name() const override {
        return "PatternComprehensionSharedPrefix";
    }
    PatternNode pattern() const override;
    bool condition(GroupExpr& expr, Memo& memo) const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;

private:
    const function::FunctionRegistry* registry_ = nullptr;
};

} // namespace optimizer
} // namespace eugraph
