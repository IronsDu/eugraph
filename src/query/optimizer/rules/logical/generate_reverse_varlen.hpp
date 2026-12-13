#pragma once

#include "query/optimizer/framework/opt_rule.hpp"

namespace eugraph {
namespace optimizer {

/// Direction candidate: `VarLenExpand(src -> dst)` also has an equivalent
/// destination-first implementation. This rule only rewrites the shape — it
/// starts the traversal at the destination label scan and records
/// `anchor_at_destination` on the descriptor. It does not choose an index, does
/// not cost, and does not touch predicates above the VLE.
///
///   VarLenExpand(src, dst)                      [group G]
///     child: LabelScan(src)          ==>          VarLenExpand(anchor=dst) [G]
///                                                   child: LabelScan(dst)
///
/// Eligibility (analysis): the child group must be the sole plain single-label
/// LabelScan, and the pattern must have no path/edge/shortest/allow-set
/// descriptors. CBO compares this candidate against the binder orientation.
/// Design: docs/query/engine/operators/varlen-direction-cbo-design.md.
class GenerateVarLenDestinationAnchorRule : public OptRule {
public:
    std::string name() const override {
        return "GenerateVarLenDestinationAnchor";
    }
    PatternNode pattern() const override;
    bool condition(GroupExpr& expr, Memo& memo) const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

/// Destination-index candidate: when a Filter above a VarLenExpand constrains
/// the destination endpoint, the traversal can start from the anchor group
/// `Filter(dst predicates) -> LabelScan(dst label)` instead of the full source
/// label. The anchor child group is optimized independently (the existing
/// access-path rules may turn it into an index scan); this rule never picks an
/// index. The original Filter is kept above the VLE (I5), so no predicate is
/// dropped.
class GenerateVarLenDestinationProbeRule : public OptRule {
public:
    std::string name() const override {
        return "GenerateVarLenDestinationProbe";
    }
    PatternNode pattern() const override;
    bool condition(GroupExpr& expr, Memo& memo) const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

} // namespace optimizer
} // namespace eugraph
