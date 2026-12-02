#pragma once

#include "query/optimizer/extraction/plan_data.hpp"
#include "query/optimizer/extraction/slot_resolution.hpp"
#include "query/planner/bound_expression/bound_expression_fwd.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

#include <string>

namespace eugraph {
namespace optimizer {

/// Propagate derived PE columns through variable-alias chains. For each
/// Project item of the form `BoundVariableRef(X) AS Y`:
///   - Look up PEPlan[X_slot] and enumerate its derived slots (object / props
///     / labels / type).
///   - Append one internal passthrough item per derived column
///     `BoundColumnRef(derived_slot) AS __fwd_<Y>_<kind>` to the Project and
///     register the internal name in name_to_slot so downstream refs can read
///     the slot the Project now emits.
///   - Record the per-item output carrier slot in `carriers` (Q2): the slot
///     the rewritten expression will produce, consumed by physical lowering.
///
/// No user slot is allocated or rewritten here: `ProjectItem::slot` stays
/// binder-owned and appended items carry INVALID_SLOT_ID.
///
/// Must run AFTER buildExtractionInfo and BEFORE lowerColumnIndices so the
/// Lower stage sees the propagated slots in name_to_slot / alias_map.
/// This pass mutates name_to_slot, so it takes it by reference directly rather
/// than through a (read-only) SlotResolver.
void lowerAliasPassthrough(binder::BoundLogicalOperator& root, const PEPlans& plans, NameSlotMap& name_to_slot,
                           AliasSlotMap& alias_map, ProjectionCarriers& carriers);

/// Diagnostic helper: render a bound expression (nested column refs, operator
/// kinds) as a short string. Used by the EUGRAPH_PRED_DEBUG predicate dump in
/// PhysicalPlanner::planBound.
std::string describeBoundExpression(const binder::BoundExpression& expr);

/// Internal MATCH relationship-uniqueness predicate (`__edge_unique`) only
/// consumes edge ids. At bind time its arguments carry the EDGE object type,
/// which makes ProjectionExtract construct whole EdgeValues for every expanded
/// row before the predicate can run. Rebind those arguments to the variable's
/// source EDGE_KEY slot: `edgeUniqueScalar` accepts EdgeKey as well as Edge, so
/// the predicate keeps its semantics and the topology column is enough.
void lowerEdgeUniquenessRefs(binder::BoundLogicalOperator& op, const NameSlotMap& var_slots);

/// Membership (`x IN list`) compares values, never properties. When `x` is a
/// graph entity the comparison is identity-only, so it can read the source
/// VertexRef / EdgeKey column instead of forcing a materialized object. Lower
/// those operands before requirements collection; `valueEquals` folds the two
/// representations by id, so the result is unchanged.
void lowerPredicateRefs(binder::BoundLogicalOperator& op, const NameSlotMap& var_slots);

/// Walk a BoundLogicalOperator tree and lower all BoundExpressions to
/// slot-based references. Unlike the legacy column-index rewriter, this
/// pass requires no base_col / ProjectResetMap / LeftJoinColMap machinery
/// because slot_ids are stable across schema-changing operators.
void lowerColumnIndices(binder::BoundLogicalOperator& op, const PEPlans& plans, const SlotResolver& resolver);

} // namespace optimizer
} // namespace eugraph
