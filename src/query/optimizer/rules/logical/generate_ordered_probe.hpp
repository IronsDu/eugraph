#pragma once

#include "query/optimizer/framework/opt_rule.hpp"

namespace eugraph {
namespace optimizer {

/// Order-driven probe-join candidate for `limit + order by` shapes.
///
/// Logical shape (all elements required):
///   Sort(top_n) <- Filter(range/equality on expand.dst.prop) <- Expand(src,dst)
///
/// The rule produces a ProbeJoin candidate whose:
///   * anchor is the Expand's complete child group (the small side, e.g. the
///     friend set built by `collect(DISTINCT friend)`);
///   * probe scans the target label through an index whose provided order
///     covers the Sort keys (direction-aware, including mixed composite
///     indexes), then walks one edge step back to the anchor variable.
///
/// Because the probe stream is index-ordered, the Sort becomes a streaming
/// window and the fused LIMIT can stop the scan early. This is the c9/a4
/// plan shape; it is selected only when the index order actually covers the
/// required keys, otherwise the rule produces nothing and the generic plan
/// stays available.
class GenerateOrderedProbeJoinRule : public OptRule {
public:
    std::string name() const override {
        return "GenerateOrderedProbeJoin";
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

} // namespace optimizer
} // namespace eugraph
