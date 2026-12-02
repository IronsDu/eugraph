#pragma once

#include "query/optimizer/extraction/plan_data.hpp"
#include "query/optimizer/extraction/slot_resolution.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

namespace eugraph {
namespace optimizer {

struct PropertyDemand;

/// Split PE plans into the columns needed before LIMIT and the columns that may
/// be materialised after it. `demand` is the output-only/required split from
/// analysis; `alias_map` resolves PE slots that were reached through an alias.
SplitPEPlans splitPEPlans(const PEPlans& plans, const PropertyDemand& demand, const AliasSlotMap& alias_map);

/// Compute the exact late-materialisation boundaries on the *lowered* tree (the
/// demand walk needs the alias-resolved refs) and store them in
/// `split.limit_deferrals` / `split.filter_deferrals`, keyed by the boundary
/// node. Lowering must look the boundary up and never re-derive demand. Call
/// after alias/column-index lowering and before instantiating the plan.
///
/// The walk mirrors lowering's nesting so inherited deferral sets behave the
/// same: a LIMIT boundary replaces the inherited set for its child (surviving
/// rows materialise above the LIMIT); a FILTER boundary adds to it; a Filter
/// directly under a Project/Aggregate that forwards a whole entity never defers
/// (the alias would read NULL); statements containing a
/// PatternComprehensionApply disable filter-boundary deferral entirely (its
/// right sub-plan carries representation demands not visible as slot refs).
void computeMaterializationBoundaries(const binder::BoundLogicalOperator& root, const PEPlans& plans,
                                      const SlotResolver& resolver, SplitPEPlans& split);

} // namespace optimizer
} // namespace eugraph
