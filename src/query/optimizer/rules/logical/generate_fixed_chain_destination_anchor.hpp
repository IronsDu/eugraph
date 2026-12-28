#pragma once

#include "query/optimizer/framework/opt_rule.hpp"

namespace eugraph {
namespace optimizer {

/// Direction candidate for a linear fixed-length Expand chain:
///
///   Expand(city -> country) -> Expand(person -> city) -> LabelScan(person)
///     ==>
///   Project(original schema) -> Expand(city <- country) -> Expand(person <- city)
///       -> LabelScan(country)
///
/// The candidate is anchored at the destination label's LabelScan and
/// traverses the chain in reverse. A root Project restores the original output
/// column order/slots so every parent group keeps binder positions. The rule
/// only emits an equivalent CBO candidate; CostModel decides whether it wins.
/// At least two Expands are required; single-hop chains keep the binder
/// direction. Existing catalog label counts guard the reversal; no new
/// statistics are collected.
class GenerateFixedChainDestinationAnchorRule : public OptRule {
public:
    std::string name() const override {
        return "GenerateFixedChainDestinationAnchor";
    }
    PatternNode pattern() const override;
    bool condition(GroupExpr& expr, Memo& memo) const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

} // namespace optimizer
} // namespace eugraph
