#pragma once

#include "query/planner/bound_logical_plan.hpp"

#include <type_traits>
#include <utility>

namespace eugraph {
namespace optimizer {

/// Iterate over every direct logical child of `op`, invoking `visit(child)`
/// once per child. Unifies child traversal across the extraction passes
/// (collectOpReqs / collectSourceTypesOp / lowerAliasPassthroughOp / rewriteOp)
/// so the set of "which operators have children, and how many" lives in one
/// place.
///
/// Categories:
///   - Leaves (no children): BoundScanOp, BoundLabelScanOp, BoundSingletonOp,
///     BoundCorrelatedSourceOp, BoundIndexJoinOp.
///   - One child via `op->child`: Filter, Project, Sort, Aggregate, Expand,
///     VarLenExpand, Unwind, PathBuild, PathCount, Skip, Limit, Distinct, Set,
///     Remove, Delete, Merge, CreateEdge, IndexProbeJoin (`anchor`).
///   - Optional child via `op->child` (std::optional): CreateNode.
///   - Two children via `op->left` / `op->right`: BinaryJoin, LeftJoin,
///     SemiJoin, PatternComprehensionApply, Union.
///   - Foreach has two inputs: `child` (row source) and `body` (sub-plan).
///
/// Deliberately different from analysis::forEachLogicalChild: extraction treats
/// BoundIndexJoinOp as a leaf. The dynamic index join owns its build-side
/// subtree (PhysicalPlanner::planIndexJoin plans it) and no extraction pass has
/// ever entered it; keeping that boundary preserves the established lowering.
/// Do not substitute one walker for the other without a plan-shape/EXPLAIN
/// comparison and a decision on R8/R12-3.
template <typename OpRef, typename Visit> void forEachExtractionChild(OpRef&& op, Visit&& visit) {
    std::visit(
        [&](auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundPathBuildOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundPathCountOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundSkipOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundLimitOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundDistinctOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundRemoveOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>>) {
                if (v)
                    visit(v->child);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                if (v && v->child)
                    visit(*v->child);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>>) {
                // Two inputs: the row source and the body sub-plan. The body is
                // walked like any other subtree so slot allocation / rewriting see
                // the operators inside it.
                if (v) {
                    visit(v->child);
                    visit(v->body);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSemiJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundUnionOp>>) {
                if (v) {
                    visit(v->left);
                    visit(v->right);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeJoinOp>>) {
                // Slot allocation / predicate lowering / requirement collection
                // must see the anchor subtree. The probe is a descriptor leaf
                // consumed by physical lowering, not a logical sub-plan.
                if (v)
                    visit(v->anchor);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionForkOp>>) {
                // Shared-prefix fork: the left pipeline plus the correlated
                // anchor and branch sub-plans. The branch label filter is a
                // real materialization consumer, so every pass must see it.
                if (v) {
                    visit(v->left);
                    visit(v->anchor);
                    for (auto& branch : v->branches)
                        visit(branch);
                }
            }
            // Leaves: BoundScanOp / BoundLabelScanOp / BoundSingletonOp /
            // BoundCorrelatedSourceOp / BoundCallOp / BoundIndexJoinOp — no children.
        },
        std::forward<OpRef>(op));
}

} // namespace optimizer
} // namespace eugraph
