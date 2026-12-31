#pragma once

#include "query/optimizer/framework/cbo.hpp"
#include "query/optimizer/framework/chosen_plan.hpp"
#include "query/optimizer/framework/log_prop.hpp"
#include "query/optimizer/framework/logical_op_descriptor.hpp"
#include "query/optimizer/framework/physical_expr.hpp"
#include "query/planner/bound_expression/bound_expression_fwd.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"
#include "query/planner/slot_semantics.hpp"

#include <algorithm>
#include <bitset>
#include <cassert>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

namespace eugraph {
namespace catalog {
class Catalog;
}

namespace optimizer {

using GroupId = uint32_t;
using ExprId = uint32_t;

inline constexpr GroupId INVALID_GROUP_ID = UINT32_MAX;
inline constexpr ExprId INVALID_EXPR_ID = UINT32_MAX;

class Memo; // forward declaration (Group methods reference Memo)

// ============================================================
// Winner — best plan for a given physical property (Columbia: WINNER)
//
// Stores the cheapest M_EXPR (by ExprId) that satisfies a given
// PhysProp, along with its Cost and a Done flag.
//
// Semantics (Columbia 4-case winner's circle):
//   - Done=false: search for this PhysProp is currently in progress.
//   - Done=true, plan!=INVALID_EXPR_ID: optimal plan found with cost().
//   - Done=true, plan==INVALID_EXPR_ID: search failed under upper bound
//     cost(); any future request with UB <= cost() is impossible (Case 1),
//     while UB > cost() may retry (Case 4).
// ============================================================
class Winner {
public:
    Winner(ExprId plan, PhysProp prop, Cost cost, bool done = false, double output_cardinality = -1.0)
        : plan_(plan), prop_(std::move(prop)), cost_(std::move(cost)), done_(done),
          output_cardinality_(output_cardinality) {}

    ExprId plan() const {
        return plan_;
    }
    const PhysProp& physProp() const {
        return prop_;
    }
    const Cost& cost() const {
        return cost_;
    }
    bool done() const {
        return done_;
    }

    void setPlan(ExprId p) {
        plan_ = p;
    }
    void setCost(Cost c) {
        cost_ = std::move(c);
    }
    void setDone(bool d) {
        done_ = d;
    }

    /// Estimated output rows of this winning candidate (plan-dependent). -1 =
    /// unknown; parents then fall back to the group's plan-independent LogProp.
    double outputCardinality() const {
        return output_cardinality_;
    }
    void setOutputCardinality(double rows) {
        output_cardinality_ = rows;
    }

private:
    ExprId plan_ = INVALID_EXPR_ID;
    PhysProp prop_;
    Cost cost_;
    bool done_ = false;
    double output_cardinality_ = -1.0;
};

// ============================================================
// Group — a set of logically equivalent GroupExprs
//
// Unified two-phase Cascades state machine:
//   Exploration (E_GROUP):
//     exploring / explored — logical transformation exploration status.
//   Phase 1 — Enumeration (O_GROUP / BuildDone):
//     building            — currently enumerating logical & impl rules.
//     built_logical_count — number of logical_exprs already enumerated;
//                           whenever new logical exprs arrive (via rules or
//                           mergeGroups), `needsBuild()` becomes true and
//                           incremental enumeration covers the delta.
//     pending_contexts    — context IDs waiting for the active build pass.
//   Phase 2 — Costing (CostContext / O_INPUTS):
//     winners             — winner's circle keyed by PhysProp (queried via
//                           searchCircle for 4-case memoization & pruning).
//     costing_props       — active PhysProps currently being costed (cycle guard).
// ============================================================
class Group {
public:
    explicit Group(GroupId id) : id(id) {}

    GroupId id;

    std::vector<ExprId> logical_exprs;
    std::vector<ExprId> physical_exprs;

    // Exploration state (E_GROUP)
    bool exploring = false;
    bool explored = false;

    // Phase 1: enumeration state
    bool building = false;
    size_t built_logical_count = 0;
    std::vector<int> pending_contexts;

    bool needsBuild() const noexcept {
        return built_logical_count < logical_exprs.size();
    }

    // Phase 2: per-PhysProp active costing guard
    std::vector<PhysProp> costing_props;

    bool isCosting(const PhysProp& prop) const {
        return std::find(costing_props.begin(), costing_props.end(), prop) != costing_props.end();
    }
    void markCosting(const PhysProp& prop) {
        if (!isCosting(prop))
            costing_props.push_back(prop);
    }
    void clearCosting(const PhysProp& prop) {
        costing_props.erase(std::remove(costing_props.begin(), costing_props.end(), prop), costing_props.end());
    }

    // ----- Winner's circle (CBO) -----

    // Find a winner for the exact physical property. Returns nullptr if none.
    Winner* getWinner(const PhysProp& prop);

    // Create or update a winner for the given physical property.
    void newWinner(PhysProp prop, ExprId plan, Cost cost, bool done, double output_cardinality = -1.0);

    // Columbia: search_circle — 4-case check of winner status for a context.
    //   Case (1): impossible under ctx UB          -> return false, moreSearch = false
    //   Case (2): done winner satisfies ctx UB     -> return true,  moreSearch = false
    //   Case (3): no done winner yet               -> return false, moreSearch = true
    //   Case (4): failed winner, looser ctx UB     -> return true,  moreSearch = true
    bool searchCircle(const Context& ctx, bool& moreSearch) const;

    // Check if any winner is done (Columbia: CheckWinnerDone).
    bool hasDoneWinner() const;

    std::vector<Winner> winners;

    // ----- LogProp -----

    // Lazily derive and cache the group's LogProp. Uses the first logical
    // expression and recursively derives child group LogProps.
    const LogProp& getLogProp(Memo& memo, const catalog::Catalog* catalog);

    // Invalidate cached LogProp and propagate to parent groups.
    void invalidateLogProp(Memo& memo);

    bool logPropValid() const {
        return log_prop_valid_;
    }

private:
    LogProp log_prop_;
    bool log_prop_valid_ = false;
    // Groups that derived their LogProp from this group (for invalidation propagation)
    std::set<GroupId> parents_;
};

// ============================================================
// GroupExpr — operator data + child group references
// (corresponds to Columbia M_EXPR)
//
// Holds either a logical operator (is_physical_ == false) or a
// physical expression (is_physical_ == true). Implementation rules
// produce physical GroupExprs; the task pipeline routes them through
// OInputsTask for costing.
// ============================================================
class GroupExpr {
public:
    // Logical expression constructor (implemented out-of-line in logical_model/
    // so framework/ never needs complete concrete Bound*Op definitions).
    GroupExpr(ExprId id, GroupId group_id, binder::BoundLogicalOperator op, std::vector<GroupId> child_groups);

    // Physical expression constructor
    GroupExpr(ExprId id, GroupId group_id, std::unique_ptr<PhysicalExpr> phys, std::vector<GroupId> child_groups);

    ~GroupExpr();
    GroupExpr(const GroupExpr&) = delete;
    GroupExpr& operator=(const GroupExpr&) = delete;

    ExprId id;
    GroupId group_id;

    // The operator data. For logical expressions, this holds the actual op.
    // For physical expressions, this is default-constructed (use phys_op_ instead).
    binder::BoundLogicalOperator op;
    std::vector<GroupId> child_groups;

    // Set to true when a cascading mergeGroups deduplicates this expression
    // into an existing identical GroupExpr; dead expressions are removed from
    // their group and hash table and ignored by subsequent scans.
    bool dead = false;

    // Bit mask tracking which rules have been applied or subsumed.
    static constexpr size_t kMaxRules = 128;
    std::bitset<kMaxRules> rule_mask;

    void markRuleFired(int rule_idx) {
        assert(rule_idx >= 0 && static_cast<size_t>(rule_idx) < kMaxRules);
        if (rule_idx >= 0 && static_cast<size_t>(rule_idx) < kMaxRules)
            rule_mask.set(static_cast<size_t>(rule_idx));
    }
    bool canFire(int rule_idx) const {
        assert(rule_idx >= 0 && static_cast<size_t>(rule_idx) < kMaxRules);
        if (rule_idx < 0 || static_cast<size_t>(rule_idx) >= kMaxRules)
            return false;
        return !rule_mask.test(static_cast<size_t>(rule_idx));
    }

    // CBO: is this expression a physical operator?
    bool isPhysical() const {
        return is_physical_;
    }

    const PhysicalExpr& physOp() const {
        return *phys_op_;
    }

private:
    bool is_physical_ = false;
    std::unique_ptr<PhysicalExpr> phys_op_;
};

// ============================================================
// Memo — the search space (corresponds to Columbia SSP)
// ============================================================
class Memo {
public:
    // Insert a BoundLogicalOperator tree into the Memo.
    // Returns the GroupId of the root group.
    GroupId copyIn(binder::BoundLogicalOperator& op);

    // Extract the best plan from the Memo as a BoundLogicalOperator tree.
    // RBO fallback: takes the last RBO-eligible logical expression in each group.
    binder::BoundLogicalOperator copyOut(GroupId root_gid);
    LogicalOpPtr copyOutBoxed(GroupId root_gid);

    // CBO: extract the best plan for a given physical property.
    // Looks up the winner's circle in the root group; falls back to RBO
    // if no winner exists (e.g. no physical operators registered yet).
    binder::BoundLogicalOperator copyOut(GroupId root_gid, const PhysProp& prop);
    LogicalOpPtr copyOutBoxed(GroupId root_gid, const PhysProp& prop);

    // CBO: extract the chosen physical plan tree.
    // Returns null if any group in the winner chain lacks a physical winner.
    std::unique_ptr<ChosenPlan> extractChosen(GroupId root_gid, const PhysProp& prop,
                                              ExprId preferred_winner = INVALID_EXPR_ID);

    // Resolve a possibly-merged GroupId to its canonical survivor via union-find.
    GroupId resolveGroup(GroupId id) const;

    // Check if an equivalent expression already exists in the Memo.
    // Matches operator content via equalBoundLogicalOperator and child_groups
    // by value (Columbia: SSP::FindDup + OP::operator==).
    GroupExpr* findDuplicate(const binder::BoundLogicalOperator& op, const std::vector<GroupId>& child_groups,
                             ExprId exclude_eid = INVALID_EXPR_ID);

    // CBO: find duplicate physical expression.
    GroupExpr* findPhysDuplicate(const PhysicalExpr& phys, const std::vector<GroupId>& child_groups,
                                 ExprId exclude_eid = INVALID_EXPR_ID);

    // Merge two equivalent groups (larger ID into smaller ID) using union-find,
    // merging unified two-phase state, and iteratively resolving cascading
    // parent duplicates/merges.
    GroupId mergeGroups(GroupId g1, GroupId g2);

    // Insert a new GroupExpr into an existing group (or a new group).
    GroupExpr* insertExpr(std::unique_ptr<GroupExpr> expr, GroupId target_group);

    // Insert a physical expression into a group.
    GroupExpr* insertPhysExpr(std::unique_ptr<GroupExpr> expr, GroupId target_group);

    // Create a new group with a single GroupExpr. Returns the GroupExpr pointer.
    GroupExpr* createGroupWithExpr(binder::BoundLogicalOperator op, std::vector<GroupId> child_groups);
    GroupExpr* createGroupWithExprBoxed(LogicalOpPtr op, std::vector<GroupId> child_groups);

    // Accessors (automatically resolve merged group IDs via union-find)
    Group& getGroup(GroupId id) {
        return *groups_[resolveGroup(id)];
    }
    const Group& getGroup(GroupId id) const {
        return *groups_[resolveGroup(id)];
    }
    /// Direct raw-slot lookup for tests inspecting a merged-away group slot.
    const Group& getRawGroup(GroupId id) const {
        return *groups_[id];
    }
    GroupExpr& getExpr(ExprId id) {
        return *exprs_[id];
    }
    const GroupExpr& getExpr(ExprId id) const {
        return *exprs_[id];
    }
    size_t groupCount() const {
        return groups_.size();
    }

    GroupId newGroupId();
    ExprId newExprId();

    // Global hash: (op_type, op_content, child_groups) → ExprId
    uint64_t computeHash(const binder::BoundLogicalOperator& op, const std::vector<GroupId>& child_groups) const;

    // CBO: hash for physical expressions
    uint64_t computePhysHash(const PhysicalExpr& phys, const std::vector<GroupId>& child_groups) const;
    void registerInHash(ExprId eid);
    void unregisterInHash(const GroupExpr& expr);

    // CBO: context vector (Columbia: CONT::vc)
    std::vector<Context>& contexts() {
        return contexts_;
    }
    const std::vector<Context>& contexts() const {
        return contexts_;
    }
    int addContext(Context ctx) {
        contexts_.push_back(std::move(ctx));
        return static_cast<int>(contexts_.size()) - 1;
    }

    // Catalog for LogProp derivation.
    const catalog::Catalog* getCatalog() const {
        return catalog_;
    }
    void setCatalog(const catalog::Catalog* catalog) {
        catalog_ = catalog;
    }
    void setSlotSemantics(const binder::SlotSemanticMap* semantics) {
        slot_semantics_ = semantics;
    }
    const binder::SlotSemanticMap* getSlotSemantics() const {
        return slot_semantics_;
    }

    /// 逻辑规则的安全边界：写计划/pattern-comprehension 的列顺序假设尚未审计，
    /// 不允许一般 join 交换规则进入这些计划。
    void setCommuteSafe(bool safe) noexcept {
        commute_safe_ = safe;
    }
    bool commuteSafe() const noexcept {
        return commute_safe_;
    }

private:
    std::vector<GroupId> canonicalizeChildren(const std::vector<GroupId>& child_groups) const;

    std::vector<std::unique_ptr<Group>> groups_;
    mutable std::vector<GroupId> group_parent_;
    std::vector<std::unique_ptr<GroupExpr>> exprs_;
    GroupId next_group_id_ = 0;
    ExprId next_expr_id_ = 0;

    // Global hash table for duplicate detection (Columbia: SSP::HashTbl)
    std::unordered_map<uint64_t, std::vector<ExprId>> hash_table_;

    // CBO: shared context vector (Columbia: CONT::vc)
    std::vector<Context> contexts_;

    // CBO: shared catalog pointer for LogProp derivation
    const catalog::Catalog* catalog_ = nullptr;
    const binder::SlotSemanticMap* slot_semantics_ = nullptr;
    bool commute_safe_ = false;
};

} // namespace optimizer
} // namespace eugraph
