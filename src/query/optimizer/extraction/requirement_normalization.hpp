#pragma once

#include "query/optimizer/extraction/plan_data.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

namespace eugraph {
namespace optimizer {

/// Internal MATCH relationship-uniqueness predicate (`__edge_unique`) only
/// consumes edge ids. At bind time its arguments carry the EDGE object type,
/// which makes ProjectionExtract construct whole EdgeValues for every expanded
/// row before the predicate can run. Rebind those arguments to the variable's
/// source EDGE_KEY slot: `edgeUniqueScalar` accepts EdgeKey as well as Edge, so
/// the predicate keeps its semantics and the topology column is enough.
///
/// This is requirement shaping, not slot lowering: it runs before
/// collectPlanRequirements and only avoids raising whole-object demand.
void normalizeEdgeUniquenessRefs(binder::BoundLogicalOperator& op, const NameSlotMap& var_slots);

/// Membership (`x IN list`) compares values, never properties. When `x` is a
/// graph entity the comparison is identity-only, so it can read the source
/// VertexRef / EdgeKey column instead of forcing a materialized object. Lower
/// those operands before requirements collection; `valueEquals` folds the two
/// representations by id, so the result is unchanged.
///
/// This is requirement shaping, not slot lowering (see above).
void normalizePredicateRefs(binder::BoundLogicalOperator& op, const NameSlotMap& var_slots);

} // namespace optimizer
} // namespace eugraph
