#pragma once

#include "query/optimizer/framework/opt_rule.hpp"

namespace eugraph {
namespace optimizer {

/// Rewrite a mandatory fixed-length path ending in a non-DISTINCT count into a
/// logical BoundPathCountOp. The original shape is an OUT final hop; a
/// destination-anchored reversed 2-hop chain may expose an IN final hop. The
/// physical implementation counts the final edge choices from each N-1-hop
/// prefix row. A final hop with a destination-label filter is also eligible
/// when the final edge-label set is explicit and disjoint from every previous
/// hop's edge-label set; the analysis fact carries that reuse proof.
class PathCountFusionRule : public OptRule {
public:
    std::string name() const override {
        return "PathCountFusion";
    }

    PatternNode pattern() const override {
        return PatternNode{OptNodeType::Aggregate, {{}}};
    }

    bool condition(GroupExpr& expr, Memo& memo) const override;

    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;

    int promise() const override {
        return 4;
    }
};

} // namespace optimizer
} // namespace eugraph
