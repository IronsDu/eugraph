#pragma once

#include "query/optimizer/extraction/plan_data.hpp"
#include "query/optimizer/extraction/slot_resolution.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

namespace eugraph {
namespace catalog {
class Catalog;
}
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
///
/// The tree is mutated in place only for internal flat vertex-property
/// forwarding items (`__fwd_*`): they are temporarily lifted so they do not
/// look like consumers below a boundary, then restored unless the property is
/// deferred above their Project. Representation and edge-property forwarding
/// stays intact. This is an optimizer/extraction decision; the physical
/// planner only consumes the resulting maps.
///
/// `catalog` supplies label cardinalities for the CVP anchor cost guard: anchor
/// property loads are deferred only for a plain single-label scan whose label
/// exceeds the CVP cache budget. Small cache-fit anchors keep their property
/// loads on the right side, avoiding per-match multiplication on high-fanout
/// probes. With `catalog == nullptr`, the guard stays off (no endpoint deferral).
void computeMaterializationBoundaries(binder::BoundLogicalOperator& root, const PEPlans& plans,
                                      const SlotResolver& resolver, SplitPEPlans& split,
                                      const catalog::Catalog* catalog = nullptr);

} // namespace optimizer
} // namespace eugraph
