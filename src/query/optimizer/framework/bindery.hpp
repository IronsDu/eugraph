#pragma once

#include "query/optimizer/framework/memo.hpp"
#include "query/optimizer/framework/opt_rule.hpp"

#include <memory>
#include <vector>

namespace eugraph {
namespace optimizer {

// ============================================================
// BoundMatch — concrete binding tree produced by Bindery
//
// Each node aligns 1:1 with the corresponding PatternNode:
//   - For a wildcard PatternNode: `expr_id == INVALID_EXPR_ID`, `children` is
//     empty, and `group_id` is the canonical child group.
//   - For a concrete PatternNode: `expr_id` is the bound logical GroupExpr in
//     `group_id`, and `children` holds the bound matches for `pattern.children`.
// ============================================================
struct BoundMatch {
    GroupId group_id = INVALID_GROUP_ID;
    ExprId expr_id = INVALID_EXPR_ID;
    std::vector<BoundMatch> children;

    bool isWildcard() const noexcept {
        return expr_id == INVALID_EXPR_ID;
    }
};

// ============================================================
// Bindery — multi-level pattern binding enumerator (Columbia: BINDERY)
//
// Enumerates all concrete combinations of GroupExprs across the Memo that match
// a multi-level PatternNode rooted at a specific GroupExpr (or across every
// logical expression in a child Group). Child candidate lists are snapshotted
// when a Bindery is constructed so rule substitutions inserting new expressions
// into the Memo never invalidate iteration or trigger self-matching loops.
// ============================================================
class Bindery {
public:
    /// Root mode: enumerate all bindings rooted at the single GroupExpr `root`.
    Bindery(const GroupExpr& root, const PatternNode& pattern, Memo& memo);

    /// Group mode: enumerate all bindings matching `pattern` across every
    /// logical GroupExpr currently in `group_id`.
    Bindery(GroupId group_id, const PatternNode& pattern, Memo& memo);

    /// Advance to the next valid binding. Returns false when exhausted.
    bool advance();

    /// The current binding (valid after `advance()` returns true).
    const BoundMatch& current() const {
        return current_;
    }

private:
    enum class State {
        Start,
        Active,
        Done
    };

    const GroupExpr* lookupCandidate(size_t idx) const;
    bool tryBindCandidate(size_t idx);
    bool advanceChildren();
    void rebuildCurrent(const GroupExpr& expr);

    Memo& memo_;
    PatternNode pattern_;
    GroupId group_id_ = INVALID_GROUP_ID;
    bool single_expr_mode_ = false;
    /// Used only when root GroupExpr is a standalone (uninserted) test object
    /// with `id == INVALID_EXPR_ID`.
    const GroupExpr* standalone_root_ = nullptr;
    /// Snapshot of candidate ExprIds to try at this node.
    std::vector<ExprId> candidates_;
    size_t candidate_idx_ = 0;

    std::vector<std::unique_ptr<Bindery>> child_binderies_;
    BoundMatch current_;
    State state_ = State::Start;
};

} // namespace optimizer
} // namespace eugraph
