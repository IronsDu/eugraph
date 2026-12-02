#pragma once

#include "query/optimizer/extraction/plan_data.hpp"
#include "query/optimizer/extraction/slot_resolution.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

namespace eugraph {
namespace lowering {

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
void lowerAliasPassthrough(binder::BoundLogicalOperator& root, const optimizer::PEPlans& plans,
                           optimizer::NameSlotMap& name_to_slot, optimizer::AliasSlotMap& alias_map,
                           optimizer::ProjectionCarriers& carriers);

/// Walk a BoundLogicalOperator tree and lower all BoundExpressions to
/// slot-based references. Unlike the legacy column-index rewriter, this
/// pass requires no base_col / ProjectResetMap / LeftJoinColMap machinery
/// because slot_ids are stable across schema-changing operators.
void lowerColumnIndices(binder::BoundLogicalOperator& op, const optimizer::PEPlans& plans,
                        const optimizer::SlotResolver& resolver);

} // namespace lowering
} // namespace eugraph
