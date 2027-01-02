#pragma once

#include "query/optimizer/framework/memo.hpp"
#include "query/optimizer/framework/opt_node_type.hpp"

#include <bitset>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_map>
#include <vector>

namespace eugraph {
namespace optimizer {

struct BoundMatch;

using RuleMask = std::bitset<GroupExpr::kMaxRules>;

// Convert BoundLogicalOperator variant index to OptNodeType via the
// LogicalOpDescriptor registry (auto-generated from LogicalOpTraits<T>).
OptNodeType nodeTypeFromVariantIndex(size_t index);

// Pattern node for rule matching — describes the tree structure to match.
//
// Default-constructed PatternNode (including `{{}}` inside child lists) is an
// explicit subtree wildcard (`is_wildcard == true`), distinct from
// `PatternNode{OptNodeType::Singleton, {}}` which matches only Singleton ops.
struct PatternNode {
    OptNodeType type = OptNodeType::Unknown;
    std::vector<PatternNode> children;
    bool is_wildcard = false;

    /// Default constructor creates a subtree wildcard (matches any group).
    PatternNode() : type(OptNodeType::Unknown), is_wildcard(true) {}

    /// Concrete operator pattern node.
    PatternNode(OptNodeType t, std::vector<PatternNode> c = {}) : type(t), children(std::move(c)), is_wildcard(false) {}

    static PatternNode wildcard() {
        return PatternNode();
    }

    bool isWildcard() const noexcept {
        return is_wildcard;
    }
};

class RuleSet;

class OptRule {
public:
    virtual ~OptRule() = default;
    virtual std::string name() const = 0;
    virtual PatternNode pattern() const = 0;

    // Fast top-operator match check (O(1)).
    // Checks that the root operator of the GroupExpr matches the pattern's root.
    bool topMatch(const GroupExpr& expr) const;

    // Multi-level pattern match check via Bindery (Columbia: BINDERY).
    // Returns true if at least one concrete binding exists for `expr`.
    bool fullMatch(const GroupExpr& expr, Memo& memo) const;

    // Detailed condition check after binding (Columbia: RULE::condition).
    virtual bool condition(GroupExpr& /*expr*/, Memo& /*memo*/) const {
        return true;
    }

    // Binding-aware condition check invoked by ApplyRuleTask for each Bindery
    // match. Defaults to forwarding to `condition(GroupExpr&, Memo&)`.
    virtual bool condition(const BoundMatch& match, Memo& memo) const;

    // Generate replacement expressions for a single root GroupExpr.
    virtual std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const = 0;

    // Binding-aware substitute invoked by ApplyRuleTask for each Bindery match.
    // Defaults to forwarding to `substitute(GroupExpr&, Memo&)`.
    virtual std::vector<std::unique_ptr<GroupExpr>> substitute(const BoundMatch& match, Memo& memo) const;

    // Priority: 0 = skip, higher = fire first.
    virtual int promise() const {
        return 1;
    }

    // Whether this is an implementation rule (logical→physical).
    // Used by OExprTask to skip implementation rules during exploration.
    virtual bool isImplementation() const {
        return false;
    }

    // Whether input `input_index` must be explored (E_GROUP) before this rule
    // is applied. Non-wildcard pattern children require exploring that group.
    virtual bool requiresChildExploration(size_t input_index) const {
        const PatternNode& p = pattern();
        if (input_index >= p.children.size())
            return false;
        return !p.children[input_index].isWildcard();
    }

    // Declarative rule subsumption (Columbia: RULE::mask). Names of rules that
    // should be suppressed on expressions newly produced by this rule (e.g.
    // JoinCommute suppresses immediate reverse JoinCommute).
    virtual std::vector<std::string> subsumedRuleNames() const {
        return {};
    }

    const RuleMask& subsumedMask() const noexcept {
        return subsumed_mask_;
    }
    void addSubsumedRule(int rule_idx) {
        if (rule_idx >= 0 && static_cast<size_t>(rule_idx) < GroupExpr::kMaxRules)
            subsumed_mask_.set(static_cast<size_t>(rule_idx));
    }

    int index() const {
        return index_;
    }
    void setIndex(int idx) {
        index_ = idx;
    }

private:
    int index_ = -1;
    RuleMask subsumed_mask_;
};

class RuleSet {
public:
    void addRule(std::unique_ptr<OptRule> rule);

    const std::vector<std::unique_ptr<OptRule>>& rules() const {
        return rules_;
    }

private:
    std::vector<std::unique_ptr<OptRule>> rules_;
    std::unordered_map<std::string, int> name_to_index_;
};

} // namespace optimizer
} // namespace eugraph
