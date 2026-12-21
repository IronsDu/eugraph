#pragma once

#include "query/optimizer/framework/opt_rule.hpp"

namespace eugraph {
namespace optimizer {

/// Plan-level alternative for a destination-bound Expand:
///
///   Expand(src, dst=bound, edge, labels)  ->
///     Project(original child columns + edge)
///       HashJoin(child, independent edge scan) on (src, dst)
///
/// The independent edge scan starts from one endpoint label and traverses the
/// same edge labels/direction. Both join keys are explicit, so the candidate is
/// priced by the normal CBO and the original exact-seek Expand remains a
/// fallback. Shape-only candidate generator; cost/winner belong to the CBO.
class GenerateBoundDstJoinRule : public OptRule {
public:
    std::string name() const override {
        return "GenerateBoundDstJoinRule";
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

} // namespace optimizer
} // namespace eugraph
