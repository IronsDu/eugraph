#pragma once

#include "query/optimizer/framework/memo.hpp"

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace eugraph {
namespace optimizer {

// Maps BoundLogicalOperator variant indices to operator type enum.
enum class OptNodeType {
    Singleton,                 // 0
    CorrelatedSource,          // 1
    Scan,                      // 2
    LabelScan,                 // 3
    Expand,                    // 4
    Filter,                    // 5
    Project,                   // 6
    Aggregate,                 // 7
    Sort,                      // 8
    Skip,                      // 9
    Limit,                     // 10
    Distinct,                  // 11
    CreateNode,                // 12
    CreateEdge,                // 13
    Set,                       // 14
    Remove,                    // 15
    Delete,                    // 16
    PathBuild,                 // 17
    VarLenExpand,              // 18
    BinaryJoin,                // 19
    LeftJoin,                  // 20
    SemiJoin,                  // 21
    Unwind,                    // 22
    Union,                     // 23
    Merge,                     // 24
    PatternComprehensionApply, // 25
    Call,                      // 26
    Foreach,                   // 27
    PathCount,                 // 28
    IndexJoin,                 // 29
    IndexProbe,                // 30
    IndexProbeJoin,            // 31
    PatternComprehensionFork,  // 32 (optimizer-produced shared-prefix fork)
    Unknown                    // out-of-range / future operator
};

// Convert BoundLogicalOperator variant index to OptNodeType.
//
// The mapping is positional, so BoundLogicalOperator's alternative order and the
// table in opt_rule.cpp must stay in lockstep: new operators are appended at the
// END of the variant (and of the table). A static_assert there enforces the size.
OptNodeType nodeTypeFromVariantIndex(size_t index);

// Pattern node for rule matching — describes the tree structure to match.
// A leaf (subtree wildcard) has empty children.
struct PatternNode {
    OptNodeType type;
    std::vector<PatternNode> children; // empty = leaf (match any subtree)
};

class RuleSet;

class OptRule {
public:
    virtual ~OptRule() = default;
    virtual std::string name() const = 0;
    virtual PatternNode pattern() const = 0;

    // Fast top-operator match check (O(1)).
    // Checks that the root operator of the GroupExpr matches the pattern's root.
    // Does NOT do full BINDERY-style multi-level binding.
    bool topMatch(const GroupExpr& expr) const;

    // BINDERY-style multi-level pattern match (Columbia: BINDERY::advance + extract_expr).
    // Checks that the full expression tree matches the pattern, including child levels.
    // Returns true if the expression binds to the pattern.
    bool fullMatch(const GroupExpr& expr, Memo& memo) const;

    // Detailed condition check after binding (Columbia: RULE::condition).
    virtual bool condition(GroupExpr& /*expr*/, Memo& /*memo*/) const {
        return true;
    }

    // Generate replacement expressions.
    virtual std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const = 0;

    // Priority: 0 = skip, higher = fire first.
    virtual int promise() const {
        return 1;
    }

    // Whether this is an implementation rule (logical→physical).
    // Used by OExprTask to skip implementation rules during exploration.
    // (Columbia: substitute->GetOp()->is_physical())
    virtual bool isImplementation() const {
        return false;
    }

    // Whether input `input_index` must be explored (E_GROUP) before this rule
    // is applied. Columbia derives this from the original pattern: only
    // non-leaf pattern children require exploring the corresponding group.
    virtual bool requiresChildExploration(size_t input_index) const {
        const PatternNode& p = pattern();
        if (input_index >= p.children.size())
            return false;
        return !p.children[input_index].children.empty();
    }

    int index() const {
        return index_;
    }
    void setIndex(int idx) {
        index_ = idx;
    }

private:
    int index_ = -1;

    // Recursive helper for fullMatch
    bool matchNode(const PatternNode& pattern, const GroupExpr& expr, Memo& memo) const;
};

class RuleSet {
public:
    void addRule(std::unique_ptr<OptRule> rule) {
        if (rules_.size() >= GroupExpr::kMaxRules)
            throw std::logic_error("RuleSet exceeds GroupExpr::kMaxRules");
        rule->setIndex(static_cast<int>(rules_.size()));
        rules_.push_back(std::move(rule));
    }

    const std::vector<std::unique_ptr<OptRule>>& rules() const {
        return rules_;
    }

private:
    std::vector<std::unique_ptr<OptRule>> rules_;
};

} // namespace optimizer
} // namespace eugraph
