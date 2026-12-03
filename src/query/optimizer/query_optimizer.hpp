#pragma once

#include "query/catalog/catalog.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/optimizer/framework/opt_rule.hpp"
#include "query/optimizer/framework/task.hpp"

#include "query/planner/bound_logical_plan_fwd.hpp"

namespace eugraph {

namespace function {
class FunctionRegistry;
}

namespace optimizer {

class QueryOptimizer {
public:
    /// Register an extension rule. Built-in rules are registered first; custom
    /// rules are appended when this optimizer instance runs. One optimizer is
    /// created per query, so custom rules are consumed once.
    void addRule(std::unique_ptr<OptRule> rule) {
        custom_rules_.push_back(std::move(rule));
    }

    /// Optimize the logical plan. The catalog provides cardinality statistics
    /// for LogProp derivation; nullptr uses default estimates.
    ///
    /// Returns the CBO-chosen physical plan, or nullptr when no candidate won
    /// (the caller falls back to `plan.root`, which is always refreshed as the
    /// RBO tree). Ownership lives here instead of in the binder output type so
    /// the binder does not depend on optimizer framework types.
    /// `func_registry` resolves function definitions a rule needs to build a
    /// predicate from scratch (the shared-prefix fork's branch label filter
    /// uses labels(vertex)). Null disables such rules; no rule fabricates a
    /// FunctionDef.
    std::unique_ptr<ChosenPlan> optimize(binder::BoundLogicalPlan& plan, const catalog::Catalog* catalog = nullptr,
                                         const binder::SlotSemanticMap* slot_semantics = nullptr,
                                         const function::FunctionRegistry* func_registry = nullptr);

private:
    Memo memo_;
    RuleSet rules_;
    std::vector<std::unique_ptr<OptRule>> custom_rules_;
    const function::FunctionRegistry* func_registry_ = nullptr;
    void initRules();
};

} // namespace optimizer
} // namespace eugraph
