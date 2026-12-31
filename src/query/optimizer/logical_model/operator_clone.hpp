#pragma once

#include "query/planner/bound_expression/bound_expression_fwd.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

namespace eugraph {
namespace optimizer {

/// Set the single child field of a unary BoundLogicalOperator.
/// Leaf and multi-input operators are left unchanged.
void setChild(binder::BoundLogicalOperator& op, binder::BoundLogicalOperator child);

/// Return the number of Memo child inputs for a BoundLogicalOperator.
int getChildCount(const binder::BoundLogicalOperator& op);

/// Deep clone a BoundLogicalOperator payload (child/left/right fields are
/// intentionally skipped and attached separately via Memo / attach_children).
binder::BoundLogicalOperator cloneBoundLogicalOperator(const binder::BoundLogicalOperator& op);

/// Deep clone a BoundExpression tree.
binder::BoundExpression cloneBoundExpression(const binder::BoundExpression& expr);

} // namespace optimizer
} // namespace eugraph
