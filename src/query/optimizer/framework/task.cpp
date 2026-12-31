#include "query/optimizer/framework/task.hpp"

#include "common/config/env_vars.hpp"
#include "query/optimizer/framework/logical_op_descriptor.hpp"
#include "query/optimizer/framework/physical_op_descriptor.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>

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
    // runs ANY first, so base winners exist before sorted contexts are costed.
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

        GroupExpr* dup = new_expr->isPhysical() ? memo.findPhysDuplicate(new_expr->physOp(), new_expr->child_groups)
                                                : memo.findDuplicate(new_expr->op, new_expr->child_groups);
        if (dup) {
            if (dup->group_id != target_group) {
                memo.mergeGroups(target_group, dup->group_id);
            }
            continue;
        }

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
    if (!last_ || !memo_)
        return;

    Group& group = memo_->getGroup(memo_->getExpr(expr_id_).group_id);
    if (explore_) {
        group.explored = true;
        group.exploring = false;
        return;
    }

    if (group.changed) {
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
        for (Winner& w : group.winners) {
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
// All operator-specific cost, property, and child-cost adjustments are
// dispatched through PhysicalOpDescriptor (mirrors Columbia PHYS_OP).
// ============================================================
void OInputsTask::perform(Memo& memo, RuleSet& /*rules*/, TaskQueue& queue) {
    memo_ = &memo;
    GroupExpr& expr = memo.getExpr(expr_id_);
    Group& group = memo.getGroup(expr.group_id);

    if (context_id_ < 0 || context_id_ >= static_cast<int>(memo.contexts().size())) {
        return;
    }
    const Context& ctx = memo.contexts()[context_id_];
    // Copy required properties upfront — memo.addContext() may reallocate contexts_.
    PhysProp localReqdProp = ctx.getPhysProp();
    Cost localUpperBound = ctx.getUpperBound();
    const PhysicalExpr& phys = expr.physOp();
    const PhysicalOpDescriptor& pdesc = physicalOpDescriptor(phys.tag);
    int arity = static_cast<int>(expr.child_groups.size());

    auto finishChain = [&]() {
        if (next_physical_ >= 0)
            queue.push(
                std::make_unique<CostContextTask>(expr.group_id, context_id_, static_cast<size_t>(next_physical_)));
    };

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

    // Local cost is needed before pushing child O_GROUP tasks so we can
    // compute each child's remaining upper bound (Columbia InputBd).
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

    auto pushInputContext = [&](int i, const PhysProp& prop) {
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
        const LogProp& input_lp = input_lps[static_cast<size_t>(i)];
        InputPropResult req =
            pdesc.input_reqd_prop ? pdesc.input_reqd_prop(phys, localReqdProp, i, input_lp, memo) : InputPropResult{};
        if (!req.possible) {
            impossible = true;
            break;
        }
        PhysProp inputProp;
        inputProp.setOrder(std::move(req.order));

        Winner* w = ig.getWinner(inputProp);
        if (w && w->done() && w->plan() != INVALID_EXPR_ID) {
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

        if (pushed_input_ != i) {
            pushInputContext(i, inputProp);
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
