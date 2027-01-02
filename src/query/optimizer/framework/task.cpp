#include "query/optimizer/framework/task.hpp"

#include "common/config/env_vars.hpp"
#include "query/optimizer/framework/bindery.hpp"
#include "query/optimizer/framework/logical_op_descriptor.hpp"
#include "query/optimizer/framework/physical_op_descriptor.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>

namespace eugraph {
namespace optimizer {

namespace {

/// CBO cost trace (EUGRAPH_CBO_TRACE): one line per candidate registration /
/// rejection.
bool cboTrace() {
    static const bool enabled = std::getenv(config::kEnvCboTrace) != nullptr;
    return enabled;
}

} // namespace

// ============================================================
// OGroupTask — unified two-phase Cascades group optimizer
//
// Gatekeeper: consults Group::searchCircle (Columbia 4-case) first:
//   Case (1)/(2) [moreSearch == false] -> terminate immediately in O(1).
//   Case (3)/(4) [moreSearch == true]:
//     Phase 1 (if group.needsBuild()):
//       Enumerate logical + physical rules on unbuilt logical_exprs via
//       OExprTask + BuildDoneTask; defer pending contexts.
//     Phase 2 (once built):
//       Initialize/update winner placeholder, guard re-entrancy via
//       costing_props, and schedule CostContextTask.
// ============================================================
void OGroupTask::perform(Memo& memo, RuleSet& /*rules*/, TaskQueue& queue) {
    const GroupId gid = memo.resolveGroup(group_id_);
    Group& group = memo.getGroup(gid);

    if (group.logical_exprs.empty())
        return;

    // RBO-only invocation (no valid CBO context): fire O_EXPR on every logical expr.
    if (context_id_ < 0 || context_id_ >= static_cast<int>(memo.contexts().size())) {
        for (size_t i = group.logical_exprs.size(); i > 0; --i) {
            ExprId eid = group.logical_exprs[i - 1];
            bool is_last = (i == group.logical_exprs.size()) && last_;
            queue.push(std::make_unique<OExprTask>(eid, /*explore=*/false, memo, context_id_, is_last));
        }
        return;
    }

    // Copy context values upfront — memo.addContext() below may reallocate contexts_.
    const Context ctx = memo.contexts()[context_id_];

    if (group.building) {
        if (std::find(group.pending_contexts.begin(), group.pending_contexts.end(), context_id_) ==
            group.pending_contexts.end()) {
            group.pending_contexts.push_back(context_id_);
        }
        return;
    }

    if (group.needsBuild()) {
        group.building = true;
        int build_ctx_id = context_id_;
        if (ctx.getPhysProp().hasOrder()) {
            Context any_ctx(PhysProp{}, Cost::infinity());
            build_ctx_id = memo.addContext(std::move(any_ctx));
            if (std::find(group.pending_contexts.begin(), group.pending_contexts.end(), context_id_) ==
                group.pending_contexts.end()) {
                group.pending_contexts.push_back(context_id_);
            }
        }

        const size_t start = group.built_logical_count;
        const size_t count = group.logical_exprs.size();
        const size_t prev_phys = group.physical_exprs.size();
        queue.push(std::make_unique<BuildDoneTask>(gid, build_ctx_id, count, start, prev_phys, /*last=*/true));
        for (size_t i = count; i > start; --i) {
            ExprId eid = group.logical_exprs[i - 1];
            queue.push(std::make_unique<OExprTask>(eid, /*explore=*/false, memo, build_ctx_id, /*last=*/false));
        }
        return;
    }

    bool moreSearch = false;
    group.searchCircle(ctx, moreSearch);
    if (!moreSearch) {
        // Case (1): impossible under ctx UB, or Case (2): done winner satisfies ctx UB.
        return;
    }

    // Phase 2: group's logical/physical expressions are enumerated; cost under ctx.
    if (group.isCosting(ctx.getPhysProp()))
        return;

    Winner* existing = group.getWinner(ctx.getPhysProp());
    if (existing == nullptr ||
        (existing->done() && existing->plan() == INVALID_EXPR_ID && existing->cost() < ctx.getUpperBound())) {
        // Case (3): initialize null-plan placeholder with ctx UB;
        // Case (4): widen previous failed bound to the looser ctx UB.
        group.newWinner(ctx.getPhysProp(), INVALID_EXPR_ID, Cost(ctx.getUpperBound()), /*done=*/false);
    }

    group.markCosting(ctx.getPhysProp());
    queue.push(std::make_unique<CostContextTask>(gid, context_id_, /*next_expr=*/0, /*last=*/true));
}

void BuildDoneTask::perform(Memo& memo, RuleSet& /*rules*/, TaskQueue& queue) {
    const GroupId gid = memo.resolveGroup(group_id_);
    Group& group = memo.getGroup(gid);
    group.building = false;
    group.built_logical_count = std::min(logical_count_, group.logical_exprs.size());

    // If an incremental build (late-arriving logical exprs via rules or
    // mergeGroups) produced new physical candidates, reopen existing done
    // winners (keeping their incumbent plan & cost) so the new candidates can
    // compete under CostContextTask.
    if (prev_built_count_ > 0 && group.physical_exprs.size() > prev_phys_count_) {
        for (Winner& w : group.winners) {
            if (w.done())
                w.setDone(false);
        }
    }

    if (group.needsBuild()) {
        // New logical expressions arrived during enumeration (rules or mergeGroups):
        // keep pending contexts queued and run an incremental build pass for the delta.
        if (std::find(group.pending_contexts.begin(), group.pending_contexts.end(), context_id_) ==
            group.pending_contexts.end()) {
            group.pending_contexts.push_back(context_id_);
        }
        std::vector<int> deferred = std::move(group.pending_contexts);
        group.pending_contexts.clear();
        for (int ctx : deferred)
            queue.push(std::make_unique<OGroupTask>(gid, ctx, /*last=*/true));
        return;
    }

    std::vector<int> deferred = std::move(group.pending_contexts);
    group.pending_contexts.clear();
    // Re-enter OGroupTask (single searchCircle + CostContext gatekeeper).
    // Push deferred contexts first, then the build/ANY context last: LIFO runs
    // ANY first so base winners exist before sorted contexts are costed.
    for (int ctx : deferred) {
        if (ctx != context_id_)
            queue.push(std::make_unique<OGroupTask>(gid, ctx, /*last=*/true));
    }
    queue.push(std::make_unique<OGroupTask>(gid, context_id_, /*last=*/true));
}

void CostContextTask::perform(Memo& memo, RuleSet& /*rules*/, TaskQueue& queue) {
    const GroupId gid = memo.resolveGroup(group_id_);
    Group& group = memo.getGroup(gid);

    if (next_expr_ >= group.physical_exprs.size()) {
        if (context_id_ >= 0 && context_id_ < static_cast<int>(memo.contexts().size())) {
            const PhysProp prop = memo.contexts()[context_id_].getPhysProp();
            if (Winner* w = group.getWinner(prop))
                w->setDone(true);
            group.clearCosting(prop);
        }
        return;
    }

    queue.push(std::make_unique<OInputsTask>(group.physical_exprs[next_expr_], context_id_, /*last=*/false,
                                             /*pushed_input=*/-1, /*next_physical=*/static_cast<int>(next_expr_ + 1)));
}

// ============================================================
// EGroupTask — matches Columbia E_GROUP::perform
// ============================================================
void EGroupTask::perform(Memo& memo, RuleSet& /*rules*/, TaskQueue& queue) {
    const GroupId gid = memo.resolveGroup(group_id_);
    Group& group = memo.getGroup(gid);

    if (group.explored || group.exploring)
        return;

    group.exploring = true;
    group.explored = false;

    // Explore every logical expression. The last O_EXPR of the cascade always
    // closes E_GROUP regardless of whether the E_GROUP task itself was Last.
    for (size_t i = group.logical_exprs.size(); i > 0; --i) {
        ExprId eid = group.logical_exprs[i - 1];
        bool is_last = (i == group.logical_exprs.size());
        queue.push(std::make_unique<OExprTask>(eid, /*explore=*/true, memo, context_id_, is_last));
    }
}

// ============================================================
// OExprTask — matches Columbia O_EXPR::perform
//
// Filters rules using O(1) topMatch only (never calls fullMatch before
// child groups are explored). Pushes ApplyRuleTask first and EGroupTask
// for unexplored child groups second so LIFO explores children before
// Bindery enumerates multi-level bindings inside ApplyRuleTask.
// ============================================================
void OExprTask::perform(Memo& memo, RuleSet& rules, TaskQueue& queue) {
    GroupExpr& expr = memo.getExpr(expr_id_);
    if (expr.dead)
        return;

    struct RulePromise {
        int promise;
        int index;
    };
    std::vector<RulePromise> applicable;
    for (const auto& rule : rules.rules()) {
        if (!expr.canFire(rule->index()))
            continue;
        if (explore_ && rule->isImplementation())
            continue;
        if (!rule->topMatch(expr))
            continue;
        int p = rule->promise();
        if (p <= 0)
            continue;
        applicable.push_back({p, rule->index()});
    }
    std::sort(applicable.begin(), applicable.end(), [](const auto& a, const auto& b) { return a.promise > b.promise; });

    bool has_last = last_;
    last_ = false;
    for (size_t i = applicable.size(); i > 0; --i) {
        size_t idx = i - 1;
        bool is_last_rule = (i == applicable.size()) && has_last;
        queue.push(
            std::make_unique<ApplyRuleTask>(applicable[idx].index, expr_id_, explore_, context_id_, is_last_rule));
    }
    if (applicable.empty()) {
        last_ = has_last;
    }

    // Explore child groups before the scheduled ApplyRuleTasks pop (LIFO).
    for (GroupId raw_child_gid : expr.child_groups) {
        const GroupId child_gid = memo.resolveGroup(raw_child_gid);
        Group& child_group = memo.getGroup(child_gid);
        if (child_group.explored || child_group.exploring)
            continue;
        queue.push(std::make_unique<EGroupTask>(child_gid, context_id_));
    }
}

OExprTask::~OExprTask() {
    if (!last_ || !memo_)
        return;
    if (!explore_)
        return; // BuildDone closes Phase 1; CostContext closes Phase 2.
    const GroupId gid = memo_->resolveGroup(memo_->getExpr(expr_id_).group_id);
    Group& group = memo_->getGroup(gid);
    group.explored = true;
    group.exploring = false;
}

// ============================================================
// ApplyRuleTask — matches Columbia APPLY_RULE::perform
//
// Uses Bindery to enumerate every concrete multi-level binding of the rule's
// pattern, applies rule subsumption masks (Columbia: RULE::mask) to newly
// generated expressions, and triggers Memo::mergeGroups on cross-group dups.
// ============================================================
void ApplyRuleTask::perform(Memo& memo, RuleSet& rules, TaskQueue& queue) {
    memo_ = &memo;
    GroupExpr& expr = memo.getExpr(expr_id_);
    if (expr.dead)
        return;
    const auto& rule = rules.rules()[rule_idx_];

    if (!expr.canFire(rule->index())) {
        return;
    }
    expr.markRuleFired(rule->index());

    const RuleMask subsumed = rule->subsumedMask();
    Bindery bindery(expr, rule->pattern(), memo);
    while (bindery.advance()) {
        const BoundMatch match = bindery.current();
        if (!rule->condition(match, memo))
            continue;

        auto new_exprs = rule->substitute(match, memo);
        for (size_t i = 0; i < new_exprs.size(); ++i) {
            auto& new_expr = new_exprs[i];
            const GroupId target_group = memo.resolveGroup(memo.getExpr(expr_id_).group_id);

            GroupExpr* dup = new_expr->isPhysical() ? memo.findPhysDuplicate(new_expr->physOp(), new_expr->child_groups)
                                                    : memo.findDuplicate(new_expr->op, new_expr->child_groups);
            if (dup) {
                const GroupId dup_group = memo.resolveGroup(dup->group_id);
                if (dup_group != target_group) {
                    memo.mergeGroups(target_group, dup_group);
                }
                continue;
            }

            const bool is_physical = new_expr->isPhysical();
            GroupExpr* inserted = is_physical ? memo.insertPhysExpr(std::move(new_expr), target_group)
                                              : memo.insertExpr(std::move(new_expr), target_group);

            // Apply rule subsumption mask (Columbia: NewMExpr->set_rule_mask(Rule->get_mask())).
            inserted->rule_mask |= subsumed;

            bool pass_last = false;
            if (last_) {
                last_ = false;
                pass_last = true;
            }

            if (explore_) {
                queue.push(std::make_unique<OExprTask>(inserted->id, true, memo, context_id_, pass_last));
            } else if (is_physical) {
                if (!memo.getGroup(inserted->group_id).building)
                    queue.push(std::make_unique<OInputsTask>(inserted->id, context_id_, pass_last));
            } else {
                queue.push(std::make_unique<OExprTask>(inserted->id, false, memo, context_id_, pass_last));
            }
        }
    }
}

ApplyRuleTask::~ApplyRuleTask() {
    if (!last_ || !memo_ || !explore_)
        return;
    const GroupId gid = memo_->resolveGroup(memo_->getExpr(expr_id_).group_id);
    Group& group = memo_->getGroup(gid);
    group.explored = true;
    group.exploring = false;
}

// ============================================================
// OInputsTask — costs a physical expression by optimizing inputs
//
// Uses Group::searchCircle on every child group so previously costed or
// already-failed (group, prop) subproblems terminate in O(1) without
// creating redundant child contexts or re-costing.
// ============================================================
void OInputsTask::perform(Memo& memo, RuleSet& /*rules*/, TaskQueue& queue) {
    memo_ = &memo;
    GroupExpr& expr = memo.getExpr(expr_id_);
    const GroupId gid = memo.resolveGroup(expr.group_id);
    Group& group = memo.getGroup(gid);

    auto finishChain = [&]() {
        if (next_physical_ >= 0)
            queue.push(std::make_unique<CostContextTask>(gid, context_id_, static_cast<size_t>(next_physical_)));
    };

    if (expr.dead || context_id_ < 0 || context_id_ >= static_cast<int>(memo.contexts().size())) {
        finishChain();
        return;
    }

    const Context& ctx = memo.contexts()[context_id_];
    // Copy required properties upfront — memo.addContext() may reallocate contexts_.
    PhysProp localReqdProp = ctx.getPhysProp();
    Cost localUpperBound = ctx.getUpperBound();
    const PhysicalExpr& phys = expr.physOp();
    const PhysicalOpDescriptor& pdesc = physicalOpDescriptor(phys.tag);
    int arity = static_cast<int>(expr.child_groups.size());

    // Zero-arity: leaf operator.
    if (arity == 0) {
        LogProp group_lp = group.getLogProp(memo, memo.getCatalog());
        Cost localCost = pdesc.find_local_cost ? pdesc.find_local_cost(group_lp, {}, &phys) : Cost(0.0);
        PhysProp provided = pdesc.find_phys_prop ? pdesc.find_phys_prop(phys, {}, memo) : PhysProp{};
        const auto& src_desc = logicalOpDescriptorForOp(phys.source);
        const double out_card =
            src_desc.derive_candidate_cardinality
                ? src_desc.derive_candidate_cardinality(phys.source, group_lp, {}, memo.getCatalog())
                : group_lp.cardinality;
        const bool satisfies = provided.satisfies(localReqdProp);
        if (satisfies && !localCost.isInfinity()) {
            bool accept = localUpperBound.isInfinity() || localCost < localUpperBound;
            if (accept) {
                Winner* existingW = group.getWinner(localReqdProp);
                if (existingW && existingW->plan() != INVALID_EXPR_ID && localCost >= existingW->cost())
                    accept = false;
            }
            if (accept) {
                group.newWinner(localReqdProp, expr_id_, localCost, /*done=*/last_, out_card);
                memo.contexts()[context_id_].setUpperBound(localCost);
            }
        }
        finishChain();
        if (cboTrace())
            spdlog::info("[CBO] g={} e={} op={} leaf out_card={:.0f} local={:.1f} order={}", group.id, expr_id_,
                         pdesc.name, out_card, localCost.value(), provided.order().size());
        return;
    }

    LogProp group_lp = group.getLogProp(memo, memo.getCatalog());
    std::vector<LogProp> input_lps;
    input_lps.reserve(arity);
    for (int i = 0; i < arity; i++)
        input_lps.push_back(memo.getGroup(expr.child_groups[i]).getLogProp(memo, memo.getCatalog()));
    Cost localCost = pdesc.find_local_cost ? pdesc.find_local_cost(group_lp, input_lps, &phys) : Cost(0.0);

    const bool has_child_discount = pdesc.has_child_cost_discount && pdesc.has_child_cost_discount(phys);

    Cost totalCost(0.0);
    bool impossible = false;
    std::vector<double> input_cards(static_cast<size_t>(arity), -1.0);
    std::vector<PhysProp> input_props(static_cast<size_t>(arity));

    ChildCostAdjustContext adjust_ctx{phys, expr, input_lps, input_cards, memo};

    auto computeSoundChildBound = [&]() -> Cost {
        if (has_child_discount || localUpperBound.isInfinity())
            return Cost::infinity();
        return localUpperBound - totalCost;
    };

    auto pushInputContext = [&](int i, const PhysProp& prop, GroupId child_gid) {
        Cost inputBound = Cost::infinity();
        if (!has_child_discount && !localUpperBound.isInfinity()) {
            if (totalCost >= localUpperBound) {
                finishChain();
                return;
            }
            Cost costSoFar = localCost + totalCost;
            if (costSoFar < localUpperBound) {
                inputBound = localUpperBound - costSoFar;
            } else {
                inputBound = localUpperBound - totalCost;
            }
        }
        queue.push(std::make_unique<OInputsTask>(expr_id_, context_id_, last_, i, next_physical_));
        last_ = false;
        Context inputCtx(prop, inputBound);
        int inputCtxId = memo.addContext(std::move(inputCtx));
        queue.push(std::make_unique<OGroupTask>(child_gid, inputCtxId, /*last=*/true));
    };

    for (int i = 0; i < arity; i++) {
        if (!has_child_discount && !localUpperBound.isInfinity() && totalCost >= localUpperBound) {
            impossible = true;
            break;
        }
        const GroupId child_gid = memo.resolveGroup(expr.child_groups[i]);
        Group& ig = memo.getGroup(child_gid);
        const LogProp& input_lp = input_lps[static_cast<size_t>(i)];
        InputPropResult req =
            pdesc.input_reqd_prop ? pdesc.input_reqd_prop(phys, localReqdProp, i, input_lp, memo) : InputPropResult{};
        if (!req.possible) {
            impossible = true;
            break;
        }
        PhysProp inputProp;
        inputProp.setOrder(std::move(req.order));

        // Consult child group's winner's circle via searchCircle (Columbia 4-case).
        const Cost soundBound = computeSoundChildBound();
        Context probeCtx(inputProp, soundBound);
        bool moreSearch = false;
        const bool found = ig.searchCircle(probeCtx, moreSearch);

        if (!moreSearch) {
            if (!found) {
                // Case (1): child's optimal plan exceeds soundBound, or child
                // already failed under >= soundBound -> prune without re-costing.
                impossible = true;
                break;
            }
            // Case (2): done winner satisfies soundBound.
            Winner* w = ig.getWinner(inputProp);
            Cost childCost = w->cost();
            if (pdesc.adjust_child_cost)
                childCost = pdesc.adjust_child_cost(adjust_ctx, i, childCost, w->outputCardinality());
            totalCost = totalCost + childCost;
            if (!has_child_discount && !localUpperBound.isInfinity() && totalCost >= localUpperBound) {
                impossible = true;
                break;
            }
            input_cards[static_cast<size_t>(i)] = w->outputCardinality();
            input_props[static_cast<size_t>(i)] = w->physProp();
            continue;
        }

        // Case (3) or Case (4): child needs optimization under a (looser) bound.
        if (pushed_input_ != i) {
            pushInputContext(i, inputProp, child_gid);
            return;
        }
        impossible = true;
        break;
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
    Cost effectiveLocal = pdesc.find_local_cost ? pdesc.find_local_cost(group_lp, effective_lps, &phys) : Cost(0.0);
    const auto& src_desc = logicalOpDescriptorForOp(phys.source);
    const double out_card =
        src_desc.derive_candidate_cardinality
            ? src_desc.derive_candidate_cardinality(phys.source, group_lp, input_cards, memo.getCatalog())
            : group_lp.cardinality;

    std::vector<const PhysProp*> input_prop_ptrs;
    input_prop_ptrs.reserve(input_props.size());
    for (const auto& p : input_props)
        input_prop_ptrs.push_back(&p);
    PhysProp provided = pdesc.find_phys_prop ? pdesc.find_phys_prop(phys, input_prop_ptrs, memo) : PhysProp{};
    if (!provided.satisfies(localReqdProp)) {
        finishChain();
        return;
    }

    totalCost = totalCost + effectiveLocal;
    if (totalCost.isInfinity()) {
        finishChain();
        return;
    }

    if (!localUpperBound.isInfinity() && totalCost >= localUpperBound) {
        finishChain();
        return;
    }

    Winner* existingW = group.getWinner(localReqdProp);
    if (cboTrace())
        spdlog::info("[CBO] g={} e={} op={} reqd out_card={:.0f} local={:.1f} total={:.1f} best={:.1f}", group.id,
                     expr_id_, pdesc.name, out_card, effectiveLocal.value(), totalCost.value(),
                     existingW ? existingW->cost().value() : -1.0);
    if (existingW && existingW->plan() != INVALID_EXPR_ID && totalCost >= existingW->cost()) {
        finishChain();
        return;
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
