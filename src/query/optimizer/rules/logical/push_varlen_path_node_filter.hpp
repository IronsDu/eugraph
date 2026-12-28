#pragma once

#include "query/optimizer/framework/opt_rule.hpp"

namespace eugraph {
namespace optimizer {

/// Logical equivalent for a top-level path-node predicate directly above a
/// VarLenExpand: `Filter(ALL(v IN nodes(path)[1..-1] WHERE ...)) -> VLE`.
/// The rule consumes the Filter and lets the VLE evaluate the per-node
/// predicate during traversal (the path itself must already be topology-safe,
/// so the generic Filter would otherwise force every path-node property load).
class PushVarlenPathNodeFilterRule : public OptRule {
public:
    std::string name() const override {
        return "PushVarlenPathNodeFilter";
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

} // namespace optimizer
} // namespace eugraph
