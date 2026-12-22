#pragma once

#include "query/optimizer/framework/opt_rule.hpp"

namespace eugraph {
namespace optimizer {

/// Logical alternative for a shared-anchor Expand chain:
///
///   Expand1(s -> v) -> Expand2(s -> w) -> Expand3(w -> v, v already bound)
///
/// where `s` is already available below Expand1 and Expand2 only needs `s`.
/// Running Expand2 above Expand1 repeats it once per Expand1 row; the
/// candidate rebinds the shared endpoint through Expand2/Expand3 and turns
/// Expand1 into the bound-destination constraint:
///
///   Project(original output schema)
///     Expand1(s -> v, v now bound)
///       Expand3(w -> v, v now new)
///         Expand2(s -> w)
///           original child
///
/// The rule only rewrites the operator chain; it allocates no user slots,
/// keeps every edge variable/slot and is selected by the normal CBO. The
/// original chain stays available as an alternative.
class GenerateSharedAnchorExpandRule : public OptRule {
public:
    std::string name() const override {
        return "GenerateSharedAnchorExpand";
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

} // namespace optimizer
} // namespace eugraph
