#include "query/optimizer/framework/task.hpp"

#include <cstdio>

#include "query/catalog/catalog.hpp"
#include "query/optimizer/analysis/order_analysis.hpp"
#include "query/optimizer/analysis/physical_properties.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/logical_plan/operator/bound_correlated_source_op.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_sort_op.hpp"

#include "common/config/env_vars.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <unordered_set>

namespace eugraph {
namespace optimizer {

namespace {

/// CBO cost trace (EUGRAPH_CBO_TRACE): one line per candidate registration /
/// rejection. The cascade's cost decisions were previously unobservable; this
/// is the diagnosis path for access-path / join-algorithm regressions.
bool cboTrace() {
    static const bool enabled = std::getenv(config::kEnvCboTrace) != nullptr;
    return enabled;
}

bool isEnricherPhysicalTag(PhysicalOpTag tag) {
    switch (tag) {
    case PhysicalOpTag::VertexEnrich:
    case PhysicalOpTag::EdgeEnrich:
    case PhysicalOpTag::PathEnrich:
    case PhysicalOpTag::VertexPropertyExtract:
    case PhysicalOpTag::EdgePropertyExtract:
    case PhysicalOpTag::PathPropertyExtract:
        return true;
    default:
        return false;
    }
}

/// A LeftJoin's right child is re-executed once per left row when the right
/// subtree consumes outer values through a CorrelatedSource. The child cost is
/// the per-execution cost; CBO must pay it once per left row, not once total.
bool groupSubtreeHasCorrelatedSource(Memo& memo, GroupId gid, std::unordered_set<GroupId>& seen) {
    if (!seen.insert(gid).second)
        return false;
    Group& group = memo.getGroup(gid);
    for (ExprId eid : group.logical_exprs) {
        GroupExpr& candidate = memo.getExpr(eid);
        if (std::holds_alternative<binder::BoundCorrelatedSourceOp>(candidate.op))
            return true;
        for (GroupId child : candidate.child_groups) {
            if (groupSubtreeHasCorrelatedSource(memo, child, seen))
                return true;
        }
    }
    return false;
}

bool isOrderPreservingTag(PhysicalOpTag tag) {
    switch (tag) {
    case PhysicalOpTag::Filter:
    case PhysicalOpTag::Project:
    case PhysicalOpTag::Limit:
    case PhysicalOpTag::Skip:
    case PhysicalOpTag::VertexEnrich:
    case PhysicalOpTag::EdgeEnrich:
    case PhysicalOpTag::PathEnrich:
    case PhysicalOpTag::VertexPropertyExtract:
    case PhysicalOpTag::EdgePropertyExtract:
    case PhysicalOpTag::PathPropertyExtract:
        return true;
    default:
        return false;
    }
}

std::vector<OrderKey> sortKeysUnambiguous(const binder::BoundLogicalOperator& source) {
    const auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&source);
    if (sort == nullptr || !*sort)
        return {};
    std::vector<OrderKey> keys;
    for (const auto& item : (*sort)->items) {
        const auto* prop = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&item.expr);
        if (prop == nullptr || !*prop || (*prop)->candidates.size() != 1)
            return {};
        const auto* object = std::get_if<binder::BoundColumnRef>(&(*prop)->object);
        if (object == nullptr || object->slot_id == binder::INVALID_SLOT_ID)
            return {};
        const auto& candidate = (*prop)->candidates[0];
        keys.push_back(OrderKey{object->slot_id, candidate.label_id, candidate.prop_id,
                                item.direction == cypher::OrderBy::Direction::ASC});
    }
    return keys;
}

void mergeOnlyVariablesProducedBy(VarRequirements& dst, const VarRequirements& src, const LogProp& input_lp) {
    std::unordered_set<std::string> produced;
    for (const auto& col : input_lp.columns)
        produced.insert(col.variable);
    for (const auto& [var, req] : src) {
        if (produced.count(var))
            dst[var].merge(req);
    }
}

} // namespace

// ============================================================
// OGroupTask — matches Columbia O_GROUP::perform
//
// CBO logic (Columbia lines 195-275):
//   1. If group is const → register winner with cost 0, terminate
//   2. search_circle → if satisfying winner exists, terminate
//   3. If not yet optimized:
//      a. Create winner with null plan (case 3)
//      b. Push O_EXPR on every logical expression (see below)
//   4. RBO path: push O_EXPR on every logical expression
// ============================================================
void OGroupTask::perform(Memo& memo, RuleSet& /*rules*/, TaskQueue& queue) {
    Group& group = memo.getGroup(group_id_);

    if (group.logical_exprs.empty())
        return;

    if (context_id_ < 0 || context_id_ >= static_cast<int>(memo.contexts().size())) {
        for (size_t i = group.logical_exprs.size(); i > 0; --i) {
            ExprId eid = group.logical_exprs[i - 1];
            bool is_last = (i == group.logical_exprs.size()) && last_;
            queue.push(std::make_unique<OExprTask>(eid, /*explore=*/false, memo, context_id_, is_last));
        }
        return;
    }

    const Context& ctx = memo.contexts()[context_id_];
    auto& state = group.contextState(context_id_);
    if (state.optimized)
        return;
    if (group.getWinner(ctx.getPhysProp()) == nullptr)
        group.newWinner(ctx.getPhysProp(), INVALID_EXPR_ID, Cost(ctx.getUpperBound()), /*done=*/false);

    if (!group.physical_built) {
        if (group.building) {
            if (std::find(group.pending_contexts.begin(), group.pending_contexts.end(), context_id_) ==
                group.pending_contexts.end())
                group.pending_contexts.push_back(context_id_);
            return;
        }

        group.building = true;
        group.changed = false;
        int build_ctx_id = context_id_;
        if (ctx.getPhysProp().hasOrder()) {
            Context any_ctx(PhysProp{}, Cost::infinity());
            build_ctx_id = memo.addContext(std::move(any_ctx));
            if (std::find(group.pending_contexts.begin(), group.pending_contexts.end(), context_id_) ==
                group.pending_contexts.end())
                group.pending_contexts.push_back(context_id_);
        }

        queue.push(std::make_unique<BuildDoneTask>(group_id_, build_ctx_id, group.logical_exprs.size(),
                                                   /*last=*/true));
        for (size_t i = group.logical_exprs.size(); i > 0; --i) {
            ExprId eid = group.logical_exprs[i - 1];
            queue.push(std::make_unique<OExprTask>(eid, /*explore=*/false, memo, build_ctx_id, /*last=*/false));
        }
        return;
    }

    if (state.optimizing)
        return;
    queue.push(std::make_unique<CostContextTask>(group_id_, context_id_, /*next_expr=*/0, /*last=*/true));
}

void BuildDoneTask::perform(Memo& memo, RuleSet& /*rules*/, TaskQueue& queue) {
    Group& group = memo.getGroup(group_id_);
    group.building = false;

    if (group.logical_exprs.size() != logical_count_) {
        group.changed = false;
        group.physical_built = false;
        if (std::find(group.pending_contexts.begin(), group.pending_contexts.end(), context_id_) ==
            group.pending_contexts.end())
            group.pending_contexts.push_back(context_id_);
        for (int ctx : group.pending_contexts)
            queue.push(std::make_unique<OGroupTask>(group_id_, ctx, /*last=*/true));
        group.pending_contexts.clear();
        return;
    }

    group.changed = false;
    group.physical_built = true;

    std::vector<int> deferred = std::move(group.pending_contexts);
    group.pending_contexts.clear();
    // Push deferred contexts first, then the build/ANY context last: LIFO
    // runs ANY first, so materialisation/topology winners exist before sorted
    // contexts are costed.
    for (int ctx : deferred) {
        if (ctx != context_id_)
            queue.push(std::make_unique<CostContextTask>(group_id_, ctx, /*next_expr=*/0, /*last=*/true));
    }
    queue.push(std::make_unique<CostContextTask>(group_id_, context_id_, /*next_expr=*/0, /*last=*/true));
}

void CostContextTask::perform(Memo& memo, RuleSet& /*rules*/, TaskQueue& queue) {
    Group& group = memo.getGroup(group_id_);
    auto& state = group.contextState(context_id_);
    if (state.optimized)
        return;

    if (next_expr_ >= group.physical_exprs.size()) {
        if (context_id_ >= 0 && context_id_ < static_cast<int>(memo.contexts().size())) {
            const Context& ctx = memo.contexts()[context_id_];
            Winner* w = group.getWinner(ctx.getPhysProp());
            if (w)
                w->setDone(true);
        }
        for (Winner& w : group.winners) {
            if (!w.done() && w.plan() != INVALID_EXPR_ID)
                w.setDone(true);
        }
        state.optimizing = false;
        state.optimized = true;
        return;
    }

    state.optimizing = true;
    queue.push(std::make_unique<OInputsTask>(group.physical_exprs[next_expr_], context_id_, /*last=*/false,
                                             /*pushed_input=*/-1, /*next_physical=*/static_cast<int>(next_expr_ + 1)));
}

// ============================================================
// EGroupTask — matches Columbia E_GROUP::perform
// ============================================================
void EGroupTask::perform(Memo& memo, RuleSet& /*rules*/, TaskQueue& queue) {
    Group& group = memo.getGroup(group_id_);

    if (group.optimized)
        return;
    if (group.explored)
        return;
    if (group.exploring)
        return;

    group.exploring = true;
    group.explored = false;

    // Explore every logical expression. Columbia only explores the first and
    // relies on transformation-rule confluence; eugraph's FilterPushdown is
    // not confluent, so each expression must receive its own explore pass.
    // The last O_EXPR of the cascade must always close E_GROUP, regardless of
    // whether the E_GROUP task itself was marked Last.
    for (size_t i = group.logical_exprs.size(); i > 0; --i) {
        ExprId eid = group.logical_exprs[i - 1];
        bool is_last = (i == group.logical_exprs.size());
        queue.push(std::make_unique<OExprTask>(eid, /*explore=*/true, memo, context_id_, is_last));
    }
}

// ============================================================
// OExprTask — matches Columbia O_EXPR::perform
// ============================================================
void OExprTask::perform(Memo& memo, RuleSet& rules, TaskQueue& queue) {
    GroupExpr& expr = memo.getExpr(expr_id_);

    // Collect applicable rules sorted by promise (descending).
    // Columbia's O_EXPR (tasks.cpp 553-583) iterates the rule set, calls
    // top_match + promise, and collects into a MOVE[] array.
    struct RulePromise {
        int promise;
        int index;
    };
    std::vector<RulePromise> applicable;
    for (const auto& rule : rules.rules()) {
        if (!expr.canFire(rule->index()))
            continue;
        if (!rule->topMatch(expr) || !rule->fullMatch(expr, memo)) {
            continue;
        }

        if (explore_ && rule->isImplementation()) {
            continue;
        }

        int p = rule->promise();
        if (p <= 0)
            continue;
        applicable.push_back({p, rule->index()});
    }
    std::sort(applicable.begin(), applicable.end(), [](const auto& a, const auto& b) { return a.promise > b.promise; });

    // Push in reverse so highest-promise rule ends up on top (popped first,
    // fires first — matches Columbia's O_EXPR::perform ordering, helps the
    // upper-bound prune kick in early). last_ goes on the lowest-promise
    // rule: it's pushed first (deepest), fires last, and its cascade's
    // ~OExprTask does the group cleanup.
    bool has_last = last_;
    last_ = false;
    for (size_t i = applicable.size(); i > 0; --i) {
        size_t idx = i - 1;
        bool is_last_rule = (i == applicable.size()) && has_last;
        queue.push(
            std::make_unique<ApplyRuleTask>(applicable[idx].index, expr_id_, explore_, context_id_, is_last_rule));
    }
    // If no rules were applicable at all, re-arm last_ so the destructor
    // still marks the group explored/optimized. Without this, groups with
    // operators that have no matching impl rules (e.g. BoundCreateNodeOp)
    // stay optimizing=true forever, and parent O_INPUTS loops.
    if (applicable.empty()) {
        last_ = has_last;
    }

    // Push E_GROUP for child inputs that have not been explored yet. Columbia
    // only explores non-leaf pattern inputs, but eugraph's current rule set
    // and search-space construction rely on child exploration to complete
    // before transformation rules fire (see WithWhere2 TCK regression).
    for (GroupId child_gid : expr.child_groups) {
        Group& child_group = memo.getGroup(child_gid);
        if (child_group.explored || child_group.exploring || child_group.optimized)
            continue;
        queue.push(std::make_unique<EGroupTask>(child_gid, context_id_));
    }
}

OExprTask::~OExprTask() {
    if (!last_ || !memo_)
        return;
    Group& group = memo_->getGroup(memo_->getExpr(expr_id_).group_id);
    if (explore_) {
        group.explored = true;
        group.exploring = false;
        return;
    }
    // BuildDone closes the enumeration; CostContext closes each context.
}

// ============================================================
// ApplyRuleTask — matches Columbia APPLY_RULE::perform
// ============================================================
void ApplyRuleTask::perform(Memo& memo, RuleSet& rules, TaskQueue& queue) {
    memo_ = &memo; // re-arm for destructor — perform always runs before destruction
    GroupExpr& expr = memo.getExpr(expr_id_);
    const auto& rule = rules.rules()[rule_idx_];

    if (!expr.canFire(rule->index())) {
        return;
    }

    expr.markRuleFired(rule->index());

    if (!rule->condition(expr, memo)) {
        return;
    }

    auto new_exprs = rule->substitute(expr, memo);
    for (size_t i = 0; i < new_exprs.size(); ++i) {
        auto& new_expr = new_exprs[i];
        GroupId target_group = expr.group_id;

        // Phase 4: dispatch dedup on is_physical
        GroupExpr* dup = new_expr->isPhysical() ? memo.findPhysDuplicate(new_expr->physOp(), new_expr->child_groups)
                                                : memo.findDuplicate(new_expr->op, new_expr->child_groups);
        if (dup) {
            if (dup->group_id != target_group) {
                memo.mergeGroups(target_group, dup->group_id);
            }
            continue;
        }

        // Columbia sets the new expr's RuleMask from Rule->get_mask()
        // (a per-rule subsumption bitmap). We don't expose subsumption
        // masks yet, so the new expr keeps the default empty mask.
        // Previously this copied `expr.rule_mask` from the source, which
        // incorrectly suppressed rules fired on the source (e.g.
        // ImplFilter on a Filter would block ImplExpand on the resulting
        // Expand — different operator, different applicable rules).

        bool is_physical = new_expr->isPhysical();

        GroupExpr* inserted;
        if (is_physical) {
            inserted = memo.insertPhysExpr(std::move(new_expr), target_group);
        } else {
            inserted = memo.insertExpr(std::move(new_expr), target_group);
        }

        bool pass_last = false;
        if (last_) {
            last_ = false;
            pass_last = true;
        }

        // Columbia APPLY_RULE lines 1656-1722:
        //   explore → O_EXPR(explore=true) for logical
        //   optimize → logical: O_EXPR(explore=false); physical: O_INPUTS
        if (explore_) {
            queue.push(std::make_unique<OExprTask>(inserted->id, true, memo, context_id_, pass_last));
        } else {
            if (is_physical) {
                if (!memo.getGroup(inserted->group_id).building)
                    queue.push(std::make_unique<OInputsTask>(inserted->id, context_id_, pass_last));
            } else {
                queue.push(std::make_unique<OExprTask>(inserted->id, false, memo, context_id_, pass_last));
            }
        }
    }
}

ApplyRuleTask::~ApplyRuleTask() {
    // Columbia APPLY_RULE::~APPLY_RULE closes the group when the last
    // scheduled rule produced no follow-up task (condition()==false, all
    // substitutes duplicate, or an empty substitute list). Without this, the
    // Last flag is lost and the group remains exploring/optimizing forever.
    if (!last_ || !memo_)
        return;

    Group& group = memo_->getGroup(memo_->getExpr(expr_id_).group_id);
    if (explore_) {
        group.explored = true;
        group.exploring = false;
        return;
    }

    if (group.changed) {
        // New logical expressions appeared during this round; keep the group
        // open so a later O_GROUP round optimizes them too.
        group.optimized = false;
        group.optimizing = false;
        group.changed = false;
    } else {
        if (context_id_ >= 0 && context_id_ < static_cast<int>(memo_->contexts().size())) {
            const Context& ctx = memo_->contexts()[context_id_];
            Winner* w = group.getWinner(ctx.getPhysProp());
            if (w)
                w->setDone(true);
        }
        // Leaf/fallback winners may be registered under a different PhysProp
        // (e.g. topology-form "any") than the local context. The final
        // O_INPUTS of the round makes every completed winner visible.
        for (Winner& w : group.winners) {
            // A placeholder winner has INVALID_EXPR_ID and must never look
            // complete; extractChosen would otherwise see a done-but-invalid
            // winner and hide the real missing implementation/rule.
            if (!w.done() && w.plan() != INVALID_EXPR_ID)
                w.setDone(true);
        }
        group.optimized = true;
        group.optimizing = false;
    }
}

// ============================================================
// OInputsTask — costs a physical expression by optimizing inputs
//
// Materialization-aware (Phase B):
//   - Each input is looked up under the materialization property
//     required by THIS operator for that input (expr.required_input_mat[i])
//     unioned with what the parent context demands of this group's
//     output (localReqdProp.materializations).
//   - If the input group has been optimized but no winner satisfies
//     the required input property, attempt Enricher enforcer insertion
//     (Memo::insertEnricherEnforcer) to wrap the input's "any"-winner.
//   - Before registering a winner, the operator's own output_mat must
//     satisfy localReqdProp — operators that don't provide the required
//     materialization are skipped (an Enricher enforcer in the current
//     group will handle it instead).
// ============================================================
void OInputsTask::perform(Memo& memo, RuleSet& /*rules*/, TaskQueue& queue) {
    memo_ = &memo; // re-arm for destructor — perform always runs before destruction
    GroupExpr& expr = memo.getExpr(expr_id_);
    Group& group = memo.getGroup(expr.group_id);

    if (context_id_ < 0 || context_id_ >= static_cast<int>(memo.contexts().size())) {
        return;
    }
    const Context& ctx = memo.contexts()[context_id_];
    // Copy required properties upfront — the loop below calls memo.addContext()
    // which may reallocate the contexts vector and invalidate this reference.
    PhysProp localReqdProp = ctx.getPhysProp();
    Cost localUpperBound = ctx.getUpperBound();
    const VarRequirements& localReqdMat = localReqdProp.materializations();
    int arity = static_cast<int>(expr.child_groups.size());

    auto finishChain = [&]() {
        if (next_physical_ >= 0)
            queue.push(
                std::make_unique<CostContextTask>(expr.group_id, context_id_, static_cast<size_t>(next_physical_)));
    };

    // Zero-arity: leaf operator. Cost is its own local cost (e.g. LabelScan
    // cost = cardinality), not 0. Using 0 here made every leaf free, which
    // distorted downstream comparisons.
    if (arity == 0) {
        LogProp group_lp = group.getLogProp(memo, memo.getCatalog());
        Cost localCost = findLocalCost(expr.physOp().tag, group_lp, {}, &expr.physOp());
        PhysProp provided = PhysicalProperties::findPhysProp(expr.physOp(), {}, memo);
        LogPropDeriver deriver(memo.getCatalog());
        const double out_card = deriver.deriveCandidateCardinality(expr.physOp().source, group_lp, {});
        const bool satisfies = provided.satisfies(localReqdProp);
        if (satisfies) {
            // Register under the exact required property; the candidate's
            // stronger provided order is validated above, not stored.
            group.newWinner(localReqdProp, expr_id_, localCost, /*done=*/last_, out_card);
        } else {
            // Enricher fallback: materialisation-only property (no order) so a
            // parent can still find the topology winner and wrap it.
            PhysProp fallback;
            fallback.setMaterializations(expr.physOp().output_mat);
            group.newWinner(fallback, expr_id_, localCost, /*done=*/last_, out_card);
        }
        finishChain();
        if (cboTrace())
            spdlog::info("[CBO] g={} e={} tag={} leaf out_card={:.0f} local={:.1f} order={}", group.id, expr_id_,
                         static_cast<int>(expr.physOp().tag), out_card, localCost.value(), provided.order().size());
        if (satisfies)
            memo.contexts()[context_id_].setUpperBound(localCost);
        return;
    }

    // Local cost is needed before pushing child O_GROUP tasks so we can
    // compute each child's remaining upper bound (Columbia InputBd).
    LogProp group_lp = group.getLogProp(memo, memo.getCatalog());
    std::vector<LogProp> input_lps;
    input_lps.reserve(arity);
    for (int i = 0; i < arity; i++)
        input_lps.push_back(memo.getGroup(expr.child_groups[i]).getLogProp(memo, memo.getCatalog()));
    Cost localCost = findLocalCost(expr.physOp().tag, group_lp, input_lps, &expr.physOp());
    bool correlated_left_join = false;
    if (expr.physOp().tag == PhysicalOpTag::LeftJoin && arity == 2) {
        std::unordered_set<GroupId> seen;
        correlated_left_join = groupSubtreeHasCorrelatedSource(memo, expr.child_groups[1], seen);
    }

    // Build per-input required properties: the materialisation subset this
    // operator declares plus the parent demand, and the order requirement
    // derived by the operator's InputReqdProp contract.
    auto inputRequiredProp = [&](int i, bool& possible) -> PhysProp {
        possible = true;
        PhysicalOpTag tag = expr.physOp().tag;
        if (tag == PhysicalOpTag::VertexEnrich || tag == PhysicalOpTag::EdgeEnrich ||
            tag == PhysicalOpTag::PathEnrich || tag == PhysicalOpTag::VertexPropertyExtract ||
            tag == PhysicalOpTag::EdgePropertyExtract || tag == PhysicalOpTag::PathPropertyExtract) {
            return PhysProp{}; // any — enricher/extract provides its own materializations
        }
        const LogProp& input_lp = memo.getGroup(expr.child_groups[i]).getLogProp(memo, memo.getCatalog());
        auto order = PhysicalProperties::inputReqdProp(expr.physOp(), localReqdProp, i, input_lp, memo);
        if (!order.possible) {
            possible = false;
            return PhysProp{};
        }
        // Order contexts are searched independently of materialisation.
        // Materialisation on an ordered chain is handled by extraction /
        // the normal (unordered) candidate; forcing it through an Enricher
        // here would either lose the order or create a context that cannot be
        // satisfied by a topology-form provider.
        if (!order.order.empty()) {
            PhysProp p;
            p.setOrder(std::move(order.order));
            return p;
        }
        VarRequirements mat;
        if (i < static_cast<int>(expr.physOp().required_input_mat.size()))
            mergeOnlyVariablesProducedBy(mat, expr.physOp().required_input_mat[i], input_lp);
        mergeOnlyVariablesProducedBy(mat, localReqdMat, input_lp);
        PhysProp p;
        p.setMaterializations(std::move(mat));
        p.setOrder(std::move(order.order));
        return p;
    };

    Cost totalCost(0.0);
    bool impossible = false;
    std::vector<double> input_cards(static_cast<size_t>(arity), -1.0);
    std::vector<Winner*> input_winners(static_cast<size_t>(arity), nullptr);
    std::vector<PhysProp> input_props(static_cast<size_t>(arity));
    // Prefix-streaming TopN: the ordered child only has to produce enough rows
    // to fill the heap capacity; model that as a proportional cost reduction
    // instead of paying for the child's full estimated output. The Sort
    // descriptor is produced by the optimizer (ImplSortRule) and the ordering
    // contract is checked by inputReqdProp, so lowering still only forwards it.
    const bool prefix_topn = expr.physOp().tag == PhysicalOpTag::Sort && expr.physOp().sort_prefix_streaming;
    double prefix_capacity = 0.0;
    if (prefix_topn) {
        if (const auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&expr.physOp().source);
            sort != nullptr && *sort && (*sort)->top_n.has_value())
            prefix_capacity = static_cast<double>((*sort)->top_n->capacity);
    }
    auto multiplyCorrelatedChild = [&](Cost cost, int child_index) {
        if (correlated_left_join && child_index == 1 && !cost.isInfinity()) {
            double left_rows = (!input_cards.empty() && input_cards[0] > 0.0)
                                   ? input_cards[0]
                                   : (input_lps.empty() ? 0.0 : input_lps[0].cardinality);
            if (left_rows > 1.0) {
                if (cboTrace())
                    spdlog::info("[CBO] correlated LeftJoin re-executes right child: cost={:.1f} x left_rows={:.0f}",
                                 cost.value(), left_rows);
                cost = Cost(cost.value() * left_rows);
            }
        }
        return cost;
    };
    auto addChildCost = [&](Cost cost, double output_card, int child_index) {
        cost = multiplyCorrelatedChild(cost, child_index);
        if (prefix_topn && prefix_capacity > 0.0 && output_card > 0.0 && !cost.isInfinity()) {
            const double fraction = std::min(1.0, prefix_capacity / output_card);
            cost = Cost(cost.value() * fraction);
        }
        totalCost = totalCost + cost;
    };

    auto pushInputContext = [&](int i, const PhysProp& prop) {
        Cost inputBound = Cost::infinity();
        if (!prefix_topn && !localUpperBound.isInfinity()) {
            // totalCost sums completed children; effectiveLocal is always >= 0,
            // so totalCost >= localUpperBound is a 100% sound prune condition.
            if (totalCost >= localUpperBound) {
                finishChain();
                return;
            }
            Cost costSoFar = localCost + totalCost;
            if (costSoFar < localUpperBound) {
                inputBound = localUpperBound - costSoFar;
            } else {
                // Pre-child localCost uses group LogProp and may exceed the
                // post-child effectiveLocal (e.g. a selective IndexScan child).
                // Keep a sound finite upper bound instead of falling back to INF.
                inputBound = localUpperBound - totalCost;
            }
        }
        queue.push(std::make_unique<OInputsTask>(expr_id_, context_id_, last_, i, next_physical_));
        last_ = false;
        Context inputCtx(prop, inputBound);
        int inputCtxId = memo.addContext(std::move(inputCtx));
        queue.push(std::make_unique<OGroupTask>(expr.child_groups[i], inputCtxId, /*last=*/true));
    };

    for (int i = 0; i < arity; i++) {
        Group& ig = memo.getGroup(expr.child_groups[i]);
        bool possible = true;
        PhysProp inputProp = inputRequiredProp(i, possible);
        if (!possible) {
            impossible = true;
            break;
        }
        if (isEnricherPhysicalTag(expr.physOp().tag) && expr.child_groups[i] == group.id) {
            // Materialisation enforcer wraps this same group's topology
            // winner. It must never request a new context for its self edge.
            Winner* topo = group.getWinner(PhysProp{});
            if (topo && topo->plan() != INVALID_EXPR_ID) {
                addChildCost(topo->cost(), topo->outputCardinality(), i);
                input_cards[static_cast<size_t>(i)] = topo->outputCardinality();
                input_winners[static_cast<size_t>(i)] = topo;
                input_props[static_cast<size_t>(i)] = topo->physProp();
                continue;
            }
            // Topology winner is not costed yet: wait for its ANY/self
            // context to close, without creating a self context.
            queue.push(std::make_unique<OInputsTask>(expr_id_, context_id_, last_, pushed_input_, next_physical_));
            last_ = false;
            return;
        }

        Winner* w = ig.getWinner(inputProp);
        if (w && w->done() && w->plan() != INVALID_EXPR_ID) {
            addChildCost(w->cost(), w->outputCardinality(), i);
            if (!prefix_topn && !localUpperBound.isInfinity() && totalCost >= localUpperBound) {
                impossible = true;
                break;
            }
            input_cards[static_cast<size_t>(i)] = w->outputCardinality();
            input_winners[static_cast<size_t>(i)] = w;
            input_props[static_cast<size_t>(i)] = w->physProp();
            continue;
        }

        if (pushed_input_ != i) {
            pushInputContext(i, inputProp);
            return;
        }
        {
            if (!inputProp.hasOrder() && inputProp.hasMaterializations()) {
                ExprId enforcer_id = memo.insertEnricherEnforcer(expr.child_groups[i], inputProp.materializations());
                if (enforcer_id != INVALID_EXPR_ID) {
                    GroupExpr& enforcer_expr = memo.getExpr(enforcer_id);
                    Winner* any_w = ig.getWinner(PhysProp{});
                    std::vector<const PhysProp*> any_props = {any_w ? &any_w->physProp() : nullptr};
                    PhysProp provided = PhysicalProperties::findPhysProp(enforcer_expr.physOp(), any_props, memo);
                    provided.setMaterializations(enforcer_expr.physOp().output_mat);
                    if (provided.satisfies(inputProp)) {
                        LogProp child_lp = ig.getLogProp(memo, memo.getCatalog());
                        Cost enforcer_local = findLocalCost(enforcer_expr.physOp().tag, child_lp, {child_lp});
                        Cost wrapped =
                            (any_w && any_w->done() && any_w->plan() != INVALID_EXPR_ID) ? any_w->cost() : Cost(0.0);
                        Cost enforcer_total = enforcer_local + wrapped;
                        const double enforcer_card = (any_w && any_w->done() && any_w->plan() != INVALID_EXPR_ID)
                                                         ? any_w->outputCardinality()
                                                         : -1.0;
                        ig.newWinner(inputProp, enforcer_id, enforcer_total, /*done=*/true, enforcer_card);
                        totalCost = totalCost + multiplyCorrelatedChild(enforcer_total, i);
                        input_cards[static_cast<size_t>(i)] = enforcer_card;
                        input_props[static_cast<size_t>(i)] = inputProp;
                        continue;
                    }
                }
            }
            impossible = true;
            break;
        }
    }

    if (impossible) {
        finishChain();
        return;
    }

    // Plan-dependent cost/cardinality: replace each input's plan-independent
    // LogProp cardinality with the chosen child winner's estimate.
    std::vector<LogProp> effective_lps = input_lps;
    for (int i = 0; i < arity; ++i) {
        if (input_cards[static_cast<size_t>(i)] >= 0.0)
            effective_lps[static_cast<size_t>(i)].cardinality = input_cards[static_cast<size_t>(i)];
    }
    Cost effectiveLocal = findLocalCost(expr.physOp().tag, group_lp, effective_lps, &expr.physOp());
    double out_card = -1.0;
    {
        const PhysicalOpTag tag = expr.physOp().tag;
        if (tag == PhysicalOpTag::VertexEnrich || tag == PhysicalOpTag::EdgeEnrich ||
            tag == PhysicalOpTag::PathEnrich || tag == PhysicalOpTag::VertexPropertyExtract ||
            tag == PhysicalOpTag::EdgePropertyExtract || tag == PhysicalOpTag::PathPropertyExtract) {
            // Enrichers/extractors wrap the same group's topology winner.
            out_card = arity > 0 ? input_cards[0] : -1.0;
        } else {
            LogPropDeriver deriver(memo.getCatalog());
            out_card = deriver.deriveCandidateCardinality(expr.physOp().source, group_lp, input_cards);
        }
    }

    // Phase B: verify this operator's output satisfies what the parent
    // requires. If it cannot, register the plan under what it ACTUALLY
    // provides (usually "any") so the parent can wrap it with an Enricher.
    // Skipping registration entirely (the old behavior) left non-materialising
    // join groups without an any-winner, which made parent-side enforcer
    // insertion impossible.
    std::vector<const PhysProp*> input_prop_ptrs;
    input_prop_ptrs.reserve(input_props.size());
    for (const auto& p : input_props)
        input_prop_ptrs.push_back(&p);
    PhysProp provided = PhysicalProperties::findPhysProp(expr.physOp(), input_prop_ptrs, memo);
    if (!provided.satisfies(localReqdProp)) {
        // The candidate cannot satisfy the parent's required property (usually
        // materialisation). Register its materialisation-only form so a parent
        // Enricher can wrap it; order is not promised here.
        totalCost = totalCost + effectiveLocal;
        PhysProp fallback;
        fallback.setMaterializations(expr.physOp().output_mat);
        Winner* providedWinner = group.getWinner(fallback);
        if (cboTrace())
            spdlog::info("[CBO] g={} e={} tag={} provided out_card={:.0f} local={:.1f} total={:.1f} best={:.1f}",
                         group.id, expr_id_, static_cast<int>(expr.physOp().tag), out_card, effectiveLocal.value(),
                         totalCost.value(), providedWinner ? providedWinner->cost().value() : -1.0);
        if (providedWinner && providedWinner->plan() != INVALID_EXPR_ID && totalCost >= providedWinner->cost()) {
            finishChain();
            return;
        }
        group.newWinner(fallback, expr_id_, totalCost, /*done=*/last_, out_card);
        finishChain();
        return;
    }

    totalCost = totalCost + effectiveLocal;

    // Check upper bound
    const Cost& localUB = localUpperBound;
    if (!localUB.isInfinity() && totalCost >= localUB) {
        finishChain();
        return;
    }

    // Compare with existing winner
    Winner* existingW = group.getWinner(localReqdProp);
    if (cboTrace())
        spdlog::info("[CBO] g={} e={} tag={} reqd out_card={:.0f} local={:.1f} total={:.1f} best={:.1f}", group.id,
                     expr_id_, static_cast<int>(expr.physOp().tag), out_card, effectiveLocal.value(), totalCost.value(),
                     existingW ? existingW->cost().value() : -1.0);
    if (existingW && existingW->plan() != INVALID_EXPR_ID) {
        if (totalCost >= existingW->cost()) {
            finishChain();
            return;
        }
    }

    group.newWinner(localReqdProp, expr_id_, totalCost, /*done=*/last_, out_card);
    memo.contexts()[context_id_].setUpperBound(totalCost);
    finishChain();
}

OInputsTask::~OInputsTask() {
    // CostContextTask owns context close; O_INPUTS only costs/registers.
}

} // namespace optimizer
} // namespace eugraph
