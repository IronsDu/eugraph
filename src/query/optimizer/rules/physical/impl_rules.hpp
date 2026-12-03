#pragma once

#include "query/optimizer/framework/opt_rule.hpp"

namespace eugraph {
namespace optimizer {

// ============================================================
// Implementation rules (Phase 4) — convert logical operators
// to physical expressions.
//
// Each rule matches a logical operator type and produces a
// physical GroupExpr carrying a PhysicalExpr with the matching
// PhysicalOpTag. All rules override isImplementation() → true
// so O_EXPR fires them only during optimization (not exploration).
//
// substitute() clones the source logical operator into the
// PhysicalExpr's `source` field and creates a physical GroupExpr
// with the same child_groups as the source.
// ============================================================

// ---- Leaf sources ----
class ImplIndexScanRule : public OptRule {
public:
    std::string name() const override {
        return "ImplIndexScan";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    bool condition(GroupExpr& expr, Memo& memo) const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplSingletonRule : public OptRule {
public:
    std::string name() const override {
        return "ImplSingleton";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplCorrelatedSourceRule : public OptRule {
public:
    std::string name() const override {
        return "ImplCorrelatedSource";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplScanRule : public OptRule {
public:
    std::string name() const override {
        return "ImplScan";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplLabelScanRule : public OptRule {
public:
    std::string name() const override {
        return "ImplLabelScan";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

// ---- Unary operators ----
class ImplPatternComprehensionApplyRule : public OptRule {
public:
    std::string name() const override {
        return "ImplPatternComprehensionApply";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

/// Tags an optimizer-produced shared-prefix fork as the executable candidate.
/// The logical rule already decided the shared prefix and branch split; this
/// rule only attaches the physical descriptor (the cost model then compares it
/// with the two-Apply alternative).
class ImplPatternComprehensionForkRule : public OptRule {
public:
    std::string name() const override {
        return "ImplPatternComprehensionFork";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

/// Correlated vertex probe: `CrossProduct(CorrelatedSource(edge), LabelScan(v))`
/// where the right side is correlation-invariant and the filters above restrict
/// `v` to the edge's endpoints. The optimizer chooses it (shape + cost); lowering
/// only instantiates the probe for the chosen tag.
class ImplCorrelatedVertexProbeRule : public OptRule {
public:
    std::string name() const override {
        return "ImplCorrelatedVertexProbe";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    bool condition(GroupExpr& expr, Memo& memo) const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

/// Tags an unresolved/resolved IndexProbe leaf as a physical candidate. The
/// probe descriptor itself is the executable contract (index range + edge step);
/// lowering instantiates it inside the owning ProbeJoin.
class ImplIndexProbeRule : public OptRule {
public:
    std::string name() const override {
        return "ImplIndexProbe";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    bool condition(GroupExpr& expr, Memo& memo) const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplIndexJoinRule : public OptRule {
public:
    std::string name() const override {
        return "ImplIndexJoin";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    bool condition(GroupExpr& expr, Memo& memo) const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

/// Physical candidate for a ProbeJoin: anchor child group + probe child group.
/// Emits only the tag; the cascade framework costs and selects it.
class ImplIndexProbeJoinRule : public OptRule {
public:
    std::string name() const override {
        return "ImplIndexProbeJoin";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplFilterRule : public OptRule {
public:
    std::string name() const override {
        return "ImplFilter";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplProjectRule : public OptRule {
public:
    std::string name() const override {
        return "ImplProject";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplExpandRule : public OptRule {
public:
    std::string name() const override {
        return "ImplExpand";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplVarLenExpandRule : public OptRule {
public:
    std::string name() const override {
        return "ImplVarLenExpand";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplSortRule : public OptRule {
public:
    std::string name() const override {
        return "ImplSort";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplLimitRule : public OptRule {
public:
    std::string name() const override {
        return "ImplLimit";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplSkipRule : public OptRule {
public:
    std::string name() const override {
        return "ImplSkip";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplDistinctRule : public OptRule {
public:
    std::string name() const override {
        return "ImplDistinct";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplAggregateRule : public OptRule {
public:
    std::string name() const override {
        return "ImplAggregate";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplPathCountRule : public OptRule {
public:
    std::string name() const override {
        return "ImplPathCount";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplPathBuildRule : public OptRule {
public:
    std::string name() const override {
        return "ImplPathBuild";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplUnwindRule : public OptRule {
public:
    std::string name() const override {
        return "ImplUnwind";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

// ---- Binary operators ----
class ImplBinaryJoinRule : public OptRule {
public:
    std::string name() const override {
        return "ImplBinaryJoin";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplHashJoinRule : public OptRule {
public:
    std::string name() const override {
        return "ImplHashJoin";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    bool condition(GroupExpr& expr, Memo& memo) const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplLeftJoinRule : public OptRule {
public:
    std::string name() const override {
        return "ImplLeftJoin";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplSemiJoinRule : public OptRule {
public:
    std::string name() const override {
        return "ImplSemiJoin";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    bool condition(GroupExpr& expr, Memo& memo) const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

/// Correlated EXISTS candidate: one adjacency probe per left row, stopping at
/// the first matching destination. Condition delegates the shape facts to
/// optimizer/analysis; lowering only reads the descriptor.
class ImplExistsProbeRule : public OptRule {
public:
    std::string name() const override {
        return "ImplExistsProbe";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    bool condition(GroupExpr& expr, Memo& memo) const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

class ImplUnionRule : public OptRule {
public:
    std::string name() const override {
        return "ImplUnion";
    }
    bool isImplementation() const override {
        return true;
    }
    PatternNode pattern() const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
};

} // namespace optimizer
} // namespace eugraph
