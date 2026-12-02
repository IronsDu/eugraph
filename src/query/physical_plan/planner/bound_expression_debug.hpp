#pragma once

#include "query/planner/bound_expression/bound_expression_fwd.hpp"

#include <string>

namespace eugraph {
namespace compute {

/// Diagnostic helper: render a bound expression (nested column refs, operator
/// kinds) as a short string. Used by the EUGRAPH_PRED_DEBUG predicate dump in
/// PhysicalPlanner::planBound.
std::string describeBoundExpression(const binder::BoundExpression& expr);

} // namespace compute
} // namespace eugraph
