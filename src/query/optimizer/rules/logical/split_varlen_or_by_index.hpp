#pragma once

#include "query/optimizer/framework/opt_rule.hpp"

namespace eugraph {
namespace optimizer {

/// Index-anchored alternative for `Filter(src.p = a OR dst.q = b)` above a
/// VarLenExpand. Produces a UNION ALL of
///   A: IndexScan(src.p = a) -> forward VLE -> residual(!dst.q = b) -> [src,dst]
///   B: IndexScan(dst.q = b) -> reverse VLE                     -> [src,dst]
/// which enumerates exactly the filtered VLE rows without traversing from the
/// whole source label. Both endpoint indexes are required; the existing
/// `PruneVarlenOrFiltersRule` stays as the fallback candidate. CBO chooses.
class SplitVarlenOrByIndexRule : public OptRule {
public:
    std::string name() const override {
        return "SplitVarlenOrByIndex";
    }
    PatternNode pattern() const override;
    bool condition(GroupExpr& expr, Memo& memo) const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

} // namespace optimizer
} // namespace eugraph
