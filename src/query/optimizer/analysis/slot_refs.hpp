#pragma once

#include "query/planner/bound_logical_plan.hpp"
#include "query/planner/slot_id.hpp"

#include <unordered_set>

namespace eugraph {
namespace optimizer {

/// Collect every slot referenced by an expression (bare refs and property
/// objects). Read-only plan analysis shared by lowering and extraction.
void collectExprSlots(const binder::BoundExpression& expr, std::unordered_set<binder::SlotId>& out);

/// Collect every slot referenced by operator *fields* and expressions in the
/// subtree, and report whether the subtree contains a write operator. Used by
/// representation-demand decisions (PE boundary deferral, read-only checks).
void collectOpSlots(const binder::BoundLogicalOperator& op, std::unordered_set<binder::SlotId>& out, bool& has_write);

/// Whether the plan contains a PatternComprehensionApply (its right sub-plan
/// carries representation demands that are not visible as slot references, so
/// filter-boundary deferral is disabled for the whole statement).
bool planContainsPatternComprehension(const binder::BoundLogicalOperator& op);

} // namespace optimizer
} // namespace eugraph
