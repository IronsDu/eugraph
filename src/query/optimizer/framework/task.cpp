#include "query/optimizer/framework/task.hpp"

#include <cstdio>

#include "query/catalog/catalog.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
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

bool indexableOrderType(PropertyType type) {
    return type == PropertyType::BOOL || type == PropertyType::INT64 || type == PropertyType::DOUBLE ||
           type == PropertyType::STRING;
}

std::vector<uint16_t> indexOrderProps(const binder::BoundLabelScanOp& scan, const catalog::Catalog* catalog) {
    if (scan.index_id == 0 || scan.label_ids.size() != 1 || catalog == nullptr)
        return {};
    const auto label_it = catalog->allLabels().find(scan.label_ids[0]);
    if (label_it == catalog->allLabels().end())
        return {};
    const LabelDef& label = label_it->second;
    auto propType = [&](uint16_t prop_id) -> std::optional<PropertyType> {
        for (const auto& property : label.properties) {
            if (property.id == prop_id)
                return property.type;
        }
        return std::nullopt;
    };
    if (!scan.index_prop_ids.empty()) {
        std::vector<uint16_t> order;
        for (uint16_t prop_id : scan.index_prop_ids) {
            const auto type = propType(prop_id);
            if (!type.has_value() || !indexableOrderType(*type))
                return {};
            order.push_back(prop_id);
        }
        return order;
    }
    for (const auto& index : label.indexes) {
        if (index.index_id != scan.index_id)
            continue;
        std::vector<uint16_t> order;
        if (index.accessors.empty()) {
            for (uint16_t prop_id : index.prop_ids) {
                const auto type = propType(prop_id);
                if (!type.has_value() || !indexableOrderType(*type))
                    return {};
                order.push_back(prop_id);
            }
            return order;
        }
        for (const auto& accessor : index.accessors) {
            const PropertyDef* found = nullptr;
            for (const auto& property : label.properties) {
                if (property.name == accessor.property_name) {
                    found = &property;
                    break;
                }
            }
            if (found == nullptr || !indexableOrderType(found->type))
                return {};
            order.push_back(found->id);
        }
        return order;
    }
    return {};
}

std::vector<OrderKey> indexOrderFor(const binder::BoundLabelScanOp& scan, const catalog::Catalog* catalog) {
    if (!scan.index_scan || scan.index_scan_values || scan.index_prefix || scan.label_ids.size() != 1 ||
        scan.slot_id == binder::INVALID_SLOT_ID)
        return {};
    const auto props = indexOrderProps(scan, catalog);
    const size_t start = std::min<size_t>(scan.index_eq_values.size(), props.size());
    if (start >= props.size())
        return {};
    std::vector<OrderKey> order;
    for (size_t i = start; i < props.size(); ++i)
        order.push_back(OrderKey{scan.slot_id, scan.label_ids[0], props[i], true});
    return order;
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

    // CBO: check search_circle first
    if (context_id_ >= 0 && context_id_ < static_cast<int>(memo.contexts().size())) {
        const Context& ctx = memo.contexts()[context_id_];

        // Const group short-circuit (Columbia: O_GROUP lines 208-215)
        // If first expression has no children and is a leaf type, treat as const.
        // (Graph DB doesn't have traditional const, but the framework supports it.)

        bool moreSearch = false;
        // searchCircle's return value distinguishes case (1) impossible vs
        // case (2) satisfying — both terminate O_GROUP, so we only need
        // moreSearch to decide whether to push O_EXPR.
        (void)group.searchCircle(ctx, moreSearch);

        if (!moreSearch) {
            // Case (1) or (2): terminate
            return;
        }

        // Case (3) or (4): need to optimize
        if (!group.optimized && !group.optimizing) {
            // Prevent re-entrant O_GROUP (Columbia: set_optimizing flag)
            group.optimizing = true;
            group.optimized = false;

            // Create winner with null plan (Columbia line 270)
            group.newWinner(ctx.getPhysProp(), INVALID_EXPR_ID, Cost(ctx.getUpperBound()), /*done=*/false);

            // Reset changed flag before optimization — will be set by insertExpr
            // if rules add new expressions during this round.
            group.changed = false;

            // Push O_EXPR on EVERY logical expression, not just the first.
            // Columbia's O_GROUP only pushes on the first expr and relies on
            // transformation-rule confluence to reach the rest. Our
            // FilterPushdown violates that assumption — its substitute
            // produces a different operator type (Filter → Expand), so once
            // it fires on the first expr the new Expand has no remaining
            // rule connecting it back, and its ImplExpand never fires.
            // Iterating all exprs here is the same shape Columbia uses for
            // case (4) (re-cost under new context → O_INPUTS on every
            // physical expr).
            //
            // Reverse order so logical_exprs[0] ends up on top of the LIFO
            // stack (popped first); last_ goes on logical_exprs[N-1] which
            // fires last and triggers cleanup in ~OExprTask.
            bool has_last = last_;
            last_ = false;
            for (size_t i = group.logical_exprs.size(); i > 0; --i) {
                ExprId eid = group.logical_exprs[i - 1];
                bool is_last = (i == group.logical_exprs.size()) && has_last;
                queue.push(std::make_unique<OExprTask>(eid, /*explore=*/false, memo, context_id_, is_last));
            }
        } else if (group.optimized) {
            // Phase B case (4): the group was already optimized for some
            // property; the new context requires re-costing under a new
            // property (e.g. a child group now needs materialized form).
            // Physical exprs are already in place — re-run O_INPUTS on
            // each under the new context to register winners for this
            // property. Columbia: O_GROUP case (4) re-cost path.
            group.newWinner(ctx.getPhysProp(), INVALID_EXPR_ID, Cost(ctx.getUpperBound()), /*done=*/false);
            bool has_last = last_;
            last_ = false;
            // If there are no physical exprs yet (group has only logical
            // exprs and no impl rule has fired), fall back to O_EXPR so
            // impl rules fire under the new context.
            if (group.physical_exprs.empty()) {
                for (size_t i = group.logical_exprs.size(); i > 0; --i) {
                    ExprId eid = group.logical_exprs[i - 1];
                    bool is_last = (i == group.logical_exprs.size()) && has_last;
                    queue.push(std::make_unique<OExprTask>(eid, /*explore=*/false, memo, context_id_, is_last));
                }
            } else {
                for (size_t i = group.physical_exprs.size(); i > 0; --i) {
                    ExprId eid = group.physical_exprs[i - 1];
                    bool is_last = (i == group.physical_exprs.size()) && has_last;
                    queue.push(std::make_unique<OInputsTask>(eid, context_id_, is_last));
                }
            }
        }
        return;
    }

    // RBO path: no context → push O_EXPR on every logical expr.
    for (size_t i = group.logical_exprs.size(); i > 0; --i) {
        ExprId eid = group.logical_exprs[i - 1];
        bool is_last = (i == group.logical_exprs.size()) && last_;
        queue.push(std::make_unique<OExprTask>(eid, /*explore=*/false, memo, context_id_, is_last));
    }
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
    // Columbia ~O_EXPR: if Last, mark group as explored/optimized.
    if (!last_ || !memo_)
        return;
    Group& group = memo_->getGroup(memo_->getExpr(expr_id_).group_id);
    if (explore_) {
        group.explored = true;
        group.exploring = false;
    } else {
        // CBO: check whether the group was changed during optimization.
        // If new expressions were added (by rule firing), the winner is not
        // yet final — skip marking it done and leave the group open for
        // another optimization round.
        if (group.changed) {
            group.optimized = false;
            group.optimizing = false;
            group.changed = false;
        } else {
            if (context_id_ >= 0 && context_id_ < static_cast<int>(memo_->contexts().size())) {
                const Context& ctx = memo_->contexts()[context_id_];
                Winner* w = group.getWinner(ctx.getPhysProp());
                if (w) {
                    w->setDone(true);
                }
            }
            group.optimized = true;
            group.optimizing = false;
        }
    }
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

        bool is_first_new = (i == 0) && last_;
        if (is_first_new)
            last_ = false;

        // Columbia APPLY_RULE lines 1656-1722:
        //   explore → O_EXPR(explore=true) for logical
        //   optimize → logical: O_EXPR(explore=false); physical: O_INPUTS
        if (explore_) {
            queue.push(std::make_unique<OExprTask>(inserted->id, true, memo, context_id_, is_first_new));
        } else {
            if (is_physical) {
                queue.push(std::make_unique<OInputsTask>(inserted->id, context_id_, is_first_new));
            } else {
                queue.push(std::make_unique<OExprTask>(inserted->id, false, memo, context_id_, is_first_new));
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

    // Zero-arity: leaf operator. Cost is its own local cost (e.g. LabelScan
    // cost = cardinality), not 0. Using 0 here made every leaf free, which
    // distorted downstream comparisons.
    if (arity == 0) {
        // Phase C: always register the winner under the property the leaf
        // actually provides (its `output_mat`). For topology-stage leaves
        // (Scan, Expand) this is "any". The parent's input lookup uses
        // getSatisfyingWinner, which finds this winner when the parent's
        // required input property is a SUBSET of provided. When the parent
        // demands materialization the leaf cannot satisfy, the parent's
        // enforcer-insertion path picks up the any-winner and wraps it
        // with an Enricher.
        LogProp group_lp = group.getLogProp(memo, memo.getCatalog());
        Cost localCost = findLocalCost(expr.physOp().tag, group_lp, {}, &expr.physOp());
        PhysProp provided;
        provided.setMaterializations(expr.physOp().output_mat);
        std::vector<OrderKey> provided_order;
        if (expr.physOp().tag == PhysicalOpTag::IndexScan) {
            if (const auto* scan = std::get_if<binder::BoundLabelScanOp>(&expr.physOp().source); scan != nullptr) {
                provided_order = indexOrderFor(*scan, memo.getCatalog());
                provided.setOrder(provided_order);
            }
        }
        LogPropDeriver deriver(memo.getCatalog());
        const double out_card = deriver.deriveCandidateCardinality(expr.physOp().source, group_lp, {});
        const bool satisfies = provided.satisfies(localReqdProp);
        if (satisfies) {
            // Register under the requested property so searchCircle's exact
            // lookup terminates; the actual order travels separately.
            group.newWinner(localReqdProp, expr_id_, localCost, /*done=*/last_, out_card, provided_order);
        } else {
            // Enricher fallback: keep a materialisation-only property (no
            // order) so a parent can still find the topology winner.
            PhysProp fallback;
            fallback.setMaterializations(expr.physOp().output_mat);
            group.newWinner(fallback, expr_id_, localCost, /*done=*/last_, out_card);
            if (!provided_order.empty()) {
                // Order-only provision: the streaming Sort/order lookup must
                // see the index order even when this leaf cannot satisfy the
                // materialisation demand (extraction materialises later).
                PhysProp order_only;
                order_only.setOrder(provided_order);
                group.newWinner(order_only, expr_id_, localCost, /*done=*/last_, out_card, provided_order);
            }
        }
        if (cboTrace())
            spdlog::info("[CBO] g={} e={} tag={} leaf out_card={:.0f} local={:.1f} order={}", group.id, expr_id_,
                         static_cast<int>(expr.physOp().tag), out_card, localCost.value(), provided_order.size());
        if (satisfies)
            memo.contexts()[context_id_].setUpperBound(localCost);
        return;
    }

    // Local cost is needed before pushing child O_GROUP tasks so we can
    // compute each child's remaining upper bound (Columbia InputBd).
    LogProp group_lp = group.getLogProp(memo, memo.getCatalog());
    std::vector<LogProp> input_lps;
    input_lps.reserve(arity);
    for (int i = 0; i < arity; i++) {
        input_lps.push_back(memo.getGroup(expr.child_groups[i]).getLogProp(memo, memo.getCatalog()));
    }
    Cost localCost = findLocalCost(expr.physOp().tag, group_lp, input_lps, &expr.physOp());

    // Build per-input required materializations: union of what this operator
    // declares for that input and the subset of the parent demand that this
    // input can actually produce. Variables produced by the other join side
    // (or introduced by this operator) are intentionally NOT passed down —
    // an Enricher wrapping THIS group will satisfy them instead.
    //
    // Enricher enforcers are exempt: they PROVIDE materialization (so they
    // satisfy the parent's demand themselves) and their input is the same
    // group's topology-form winner — they must NOT propagate the parent's
    // materialization demand to the input, or they recurse forever.
    auto inputRequiredProp = [&](int i) -> PhysProp {
        PhysicalOpTag tag = expr.physOp().tag;
        if (tag == PhysicalOpTag::VertexEnrich || tag == PhysicalOpTag::EdgeEnrich ||
            tag == PhysicalOpTag::PathEnrich || tag == PhysicalOpTag::VertexPropertyExtract ||
            tag == PhysicalOpTag::EdgePropertyExtract || tag == PhysicalOpTag::PathPropertyExtract) {
            return PhysProp{}; // any — enricher/extract provides its own materializations
        }
        VarRequirements mat;
        const LogProp& input_lp = memo.getGroup(expr.child_groups[i]).getLogProp(memo, memo.getCatalog());
        if (i < static_cast<int>(expr.physOp().required_input_mat.size()))
            mergeOnlyVariablesProducedBy(mat, expr.physOp().required_input_mat[i], input_lp);
        mergeOnlyVariablesProducedBy(mat, localReqdMat, input_lp);
        PhysProp p;
        p.setMaterializations(std::move(mat));
        return p;
    };

    // Cost pass: check each input for a satisfying done winner. The winner's
    // plan-dependent output cardinality (if known) is what the parent's local
    // cost and cardinality must use; the group LogProp is plan-independent and
    // cannot see e.g. a point-lookup's selectivity.
    Cost totalCost(0.0);
    bool allCosted = true;
    bool impossible = false;
    std::vector<double> input_cards(static_cast<size_t>(arity), -1.0);
    std::vector<Winner*> input_winners(static_cast<size_t>(arity), nullptr);

    for (int i = 0; i < arity; i++) {
        Group& ig = memo.getGroup(expr.child_groups[i]);
        PhysProp inputProp = inputRequiredProp(i);
        PhysProp lookupProp = inputProp;
        Winner* w = ig.getSatisfyingWinner(lookupProp);
        if (w && w->done() && w->plan() != INVALID_EXPR_ID) {
            totalCost = totalCost + w->cost();
            input_cards[static_cast<size_t>(i)] = w->outputCardinality();
            input_winners[static_cast<size_t>(i)] = w;
            continue;
        }

        // No satisfying winner. If the input is fully optimized, attempt
        // Enricher enforcer insertion.
        if (ig.optimized && !ig.optimizing) {
            if (inputProp.hasMaterializations()) {
                ExprId enforcer_id = memo.insertEnricherEnforcer(expr.child_groups[i], inputProp.materializations());
                if (enforcer_id != INVALID_EXPR_ID) {
                    GroupExpr& enforcer_expr = memo.getExpr(enforcer_id);
                    PhysProp provided;
                    provided.setMaterializations(enforcer_expr.physOp().output_mat);
                    if (!provided.satisfies(inputProp)) {
                        impossible = true;
                        break;
                    }

                    // Cost the enforcer: local cost (input cardinality) +
                    // wrapped "any"-winner cost.
                    LogProp child_lp = ig.getLogProp(memo, memo.getCatalog());
                    Cost enforcer_local = findLocalCost(enforcer_expr.physOp().tag, child_lp, {child_lp});
                    Winner* any_w = ig.getWinner(PhysProp{});
                    Cost wrapped =
                        (any_w && any_w->done() && any_w->plan() != INVALID_EXPR_ID) ? any_w->cost() : Cost(0.0);
                    Cost enforcer_total = enforcer_local + wrapped;
                    const double enforcer_card = (any_w && any_w->done() && any_w->plan() != INVALID_EXPR_ID)
                                                     ? any_w->outputCardinality()
                                                     : -1.0;
                    ig.newWinner(inputProp, enforcer_id, enforcer_total, /*done=*/true, enforcer_card);
                    totalCost = totalCost + enforcer_total;
                    input_cards[static_cast<size_t>(i)] = enforcer_card;
                    continue;
                }
            }
            impossible = true;
            break;
        }

        allCosted = false;
    }

    if (impossible) {
        return; // Can't cost this plan
    }

    if (!allCosted) {
        // Push O_GROUP for uncosted inputs (under input-specific property),
        // then re-push self.
        queue.push(std::make_unique<OInputsTask>(expr_id_, context_id_, last_));
        last_ = false;

        for (int i = 0; i < arity; i++) {
            Group& ig = memo.getGroup(expr.child_groups[i]);
            PhysProp inputProp = inputRequiredProp(i);
            PhysProp lookupProp = inputProp;
            if (expr.physOp().tag == PhysicalOpTag::Sort && expr.physOp().sort_streaming)
                lookupProp.setOrder(sortKeysUnambiguous(expr.physOp().source));
            Winner* w = ig.getSatisfyingWinner(lookupProp);
            if (!(w && w->done() && w->plan() != INVALID_EXPR_ID) && !ig.optimized && !ig.optimizing) {
                Cost inputBound = localUpperBound;
                if (!inputBound.isInfinity()) {
                    Cost costSoFar = localCost + totalCost;
                    inputBound = inputBound - costSoFar;
                    if (inputBound < Cost(0.0))
                        inputBound = Cost::infinity();
                }
                Context inputCtx(inputProp, inputBound);
                int inputCtxId = memo.addContext(std::move(inputCtx));
                queue.push(std::make_unique<OGroupTask>(expr.child_groups[i], inputCtxId, /*last=*/true));
            }
        }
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
    std::vector<OrderKey> provided_order;
    if (expr.physOp().tag == PhysicalOpTag::Sort) {
        provided_order = sortKeysUnambiguous(expr.physOp().source);
    } else if (isOrderPreservingTag(expr.physOp().tag) && arity == 1 && input_winners[0] != nullptr) {
        provided_order = input_winners[0]->providedOrder();
    }

    PhysProp provided;
    provided.setMaterializations(expr.physOp().output_mat);
    provided.setOrder(provided_order);
    if (!provided.satisfies(localReqdProp)) {
        // 该算子不能满足父需求的物化属性：先按“实际提供”的属性注册候选，
        // 父层会插入 Enricher。注册的代价必须包含本算子 local cost；否则
        // 所有 join 算法都只按子输入代价比较，HashJoin/CrossProduct 会打平。
        totalCost = totalCost + effectiveLocal;
        PhysProp fallback;
        fallback.setMaterializations(expr.physOp().output_mat);
        Winner* providedWinner = group.getWinner(fallback);
        if (cboTrace())
            spdlog::info("[CBO] g={} e={} tag={} provided out_card={:.0f} local={:.1f} total={:.1f} best={:.1f}",
                         group.id, expr_id_, static_cast<int>(expr.physOp().tag), out_card, effectiveLocal.value(),
                         totalCost.value(), providedWinner ? providedWinner->cost().value() : -1.0);
        if (providedWinner && providedWinner->plan() != INVALID_EXPR_ID && totalCost >= providedWinner->cost())
            return;
        group.newWinner(fallback, expr_id_, totalCost, /*done=*/last_, out_card);
        return;
    }

    totalCost = totalCost + effectiveLocal;

    // Check upper bound
    const Cost& localUB = localUpperBound;
    if (!localUB.isInfinity() && totalCost >= localUB) {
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
            return;
        }
    }

    group.newWinner(localReqdProp, expr_id_, totalCost, /*done=*/last_, out_card, provided_order);
    memo.contexts()[context_id_].setUpperBound(totalCost);
}

OInputsTask::~OInputsTask() {
    // Columbia ~O_INPUTS: when Last, mark owning group optimized so
    // O_GROUP can iterate (case 4) or terminate (search_circle). The
    // Last flag is propagated down the cascade O_GROUP → O_EXPR →
    // APPLY_RULE → O_INPUTS, so the O_INPUTS at the bottom of the
    // cascade is responsible for closing out the round. Without this
    // destructor the group stayed optimizing=true forever, breaking
    // the parent group's O_INPUTS re-run scheduling — that manifested
    // as the max-iterations infinite loop.
    if (!last_ || !memo_)
        return;
    Group& group = memo_->getGroup(memo_->getExpr(expr_id_).group_id);
    if (group.changed) {
        // New logical exprs appeared during this round — keep the
        // group open so O_GROUP iterates again to optimize them.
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

} // namespace optimizer
} // namespace eugraph
