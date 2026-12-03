#pragma once

#include "query/planner/bound_logical_plan_fwd.hpp"
#include "query/planner/bound_type.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_apply_op.hpp"
#include "query/planner/slot_id.hpp"

#include <string>
#include <utility>
#include <vector>

namespace eugraph {
namespace binder {

/// PatternComprehensionFork: one shared correlated anchor feeding several
/// pattern-comprehension branches.
///
/// Produced by `optimizer/rules/logical/PatternComprehensionSharedPrefixRule`
/// (logical alternative, selected by CBO); the binder never creates it.
///
/// The two sibling comprehensions of LDBC complex-14
/// (`a <-[:HAS_CREATOR]- comment -[:REPLY_OF]-> Post/Comment -[:HAS_CREATOR]-> b`)
/// differ only in the label of the `REPLY_OF` target and in the constant
/// weight, so the whole correlated prefix (probe, three Expands, endpoint
/// filter, edge uniqueness) is written down once instead of once per
/// comprehension.  The rule clears the (AND-semantics) destination-label
/// restriction on the shared Expand and pushes the exact label check into each
/// branch as `IN(label, labels(target))`.
///
/// Execution model (see `PatternComprehensionForkPhysicalOp`):
///   * `left` produces the outer rows (in complex-14: the UNWIND of the path
///     relationships, so one row per `r`);
///   * `anchor` is executed once per outer row / batch and its output is
///     materialised into a spool;
///   * every `branches[i]` starts from its own `BoundCorrelatedSourceOp` leaf
///     that is replayed from the spool, applies the branch label filter, weight
///     projection and per-row collect, and emits one list column;
///   * the fork appends one list column per branch to the `left` row.
///
/// Column model:
///   child_groups[0] = left, child_groups[1] = anchor,
///   child_groups[2 + i] = branches[i].
///
/// `correlation`/`batch_*` describe how `left` feeds the anchor's correlated
/// source (mirrors the inner PatternComprehensionApply); `outputs` reuse the
/// original inner Apply output slots — the fork allocates no slots.
struct BoundPatternComprehensionForkOp {
    BoundLogicalOperator left;
    BoundLogicalOperator anchor;
    std::vector<BoundLogicalOperator> branches;

    /// Columns of `left` fed into the anchor's `BoundCorrelatedSourceOp`.
    std::vector<BoundPatternComprehensionApplyOp::Correlation> correlation;

    /// One entry per branch, in branch order. The list column is appended to
    /// the output after the left columns.
    std::vector<BoundPatternComprehensionApplyOp::Output> outputs;

    /// Batch key injected into the anchor (mirrors the inner Apply op).
    bool batch_enabled = false;
    SlotId batch_slot_id = INVALID_SLOT_ID;
    std::string batch_var;

    size_t branchCount() const {
        return branches.size();
    }
    /// left + anchor + one entry per branch.
    static size_t childCountFor(size_t branch_count) {
        return 2 + branch_count;
    }
};

} // namespace binder
} // namespace eugraph
