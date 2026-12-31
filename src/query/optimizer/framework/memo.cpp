#include "query/optimizer/framework/memo.hpp"

#include "query/optimizer/framework/logical_op_descriptor.hpp"
#include "query/optimizer/framework/physical_op_descriptor.hpp"

#include <algorithm>
#include <deque>
#include <spdlog/spdlog.h>

namespace eugraph {
namespace optimizer {

// ============================================================
// Memo — union-find & global hash (Columbia: SSP::HashTbl)
// ============================================================

GroupId Memo::newGroupId() {
    auto id = next_group_id_++;
    groups_.push_back(std::make_unique<Group>(id));
    group_parent_.push_back(id);
    return id;
}

ExprId Memo::newExprId() {
    return next_expr_id_++;
}

GroupId Memo::resolveGroup(GroupId id) const {
    if (id >= group_parent_.size())
        return id;
    GroupId root = id;
    while (group_parent_[root] != root)
        root = group_parent_[root];
    GroupId cur = id;
    while (group_parent_[cur] != root) {
        GroupId next = group_parent_[cur];
        group_parent_[cur] = root;
        cur = next;
    }
    return root;
}

std::vector<GroupId> Memo::canonicalizeChildren(const std::vector<GroupId>& child_groups) const {
    std::vector<GroupId> canonical;
    canonical.reserve(child_groups.size());
    for (GroupId gid : child_groups)
        canonical.push_back(resolveGroup(gid));
    return canonical;
}

uint64_t Memo::computeHash(const binder::BoundLogicalOperator& op, const std::vector<GroupId>& child_groups) const {
    const auto& desc = logicalOpDescriptorForOp(op);
    uint64_t h = desc.hash_payload ? desc.hash_payload(op) : 0ULL;
    for (GroupId gid : child_groups) {
        h ^= resolveGroup(gid);
        h *= 1099511628211ULL;
    }
    return h;
}

uint64_t Memo::computePhysHash(const PhysicalExpr& phys, const std::vector<GroupId>& child_groups) const {
    uint64_t h = hashPhysicalExpr(phys);
    for (GroupId gid : child_groups) {
        h ^= resolveGroup(gid);
        h *= 1099511628211ULL;
    }
    return h;
}

void Memo::registerInHash(ExprId eid) {
    const GroupExpr& expr = getExpr(eid);
    if (expr.dead)
        return;
    uint64_t h =
        expr.isPhysical() ? computePhysHash(expr.physOp(), expr.child_groups) : computeHash(expr.op, expr.child_groups);
    hash_table_[h].push_back(eid);
}

void Memo::unregisterInHash(const GroupExpr& expr) {
    uint64_t h =
        expr.isPhysical() ? computePhysHash(expr.physOp(), expr.child_groups) : computeHash(expr.op, expr.child_groups);
    auto it = hash_table_.find(h);
    if (it != hash_table_.end()) {
        auto& vec = it->second;
        vec.erase(std::remove(vec.begin(), vec.end(), expr.id), vec.end());
        if (vec.empty())
            hash_table_.erase(it);
    }
}

GroupId Memo::copyIn(binder::BoundLogicalOperator& op) {
    const auto& desc = logicalOpDescriptorForOp(op);
    std::vector<LogicalOpPtr> children;
    if (desc.extract_children)
        desc.extract_children(op, children);

    std::vector<GroupId> child_groups;
    child_groups.reserve(children.size());
    for (auto& child : children) {
        if (child)
            child_groups.push_back(resolveGroup(copyIn(*child)));
    }

    if (auto* dup = findDuplicate(op, child_groups)) {
        return resolveGroup(dup->group_id);
    }

    GroupId gid = newGroupId();
    ExprId eid = newExprId();
    auto expr = makeLogicalGroupExpr(eid, gid, op, std::move(child_groups));
    groups_[gid]->logical_exprs.push_back(eid);
    exprs_.push_back(std::move(expr));
    registerInHash(eid);
    return gid;
}

LogicalOpPtr Memo::copyOutBoxed(GroupId root_gid) {
    Group& group = getGroup(root_gid);
    ExprId eid = group.logical_exprs.back();
    for (auto it = group.logical_exprs.rbegin(); it != group.logical_exprs.rend(); ++it) {
        const auto& candidate = getExpr(*it).op;
        if (!logicalOpDescriptorForOp(candidate).rbo_eligible)
            continue;
        eid = *it;
        break;
    }
    GroupExpr& expr = getExpr(eid);
    const auto& desc = logicalOpDescriptorForOp(expr.op);
    LogicalOpPtr result = desc.clone_payload(expr.op);

    if (!expr.child_groups.empty() && desc.attach_children) {
        std::vector<LogicalOpPtr> children;
        children.reserve(expr.child_groups.size());
        for (GroupId child_gid : expr.child_groups)
            children.push_back(copyOutBoxed(resolveGroup(child_gid)));
        desc.attach_children(*result, std::move(children));
    }
    return result;
}

LogicalOpPtr Memo::copyOutBoxed(GroupId root_gid, const PhysProp& prop) {
    Group& group = getGroup(root_gid);

    Winner* winner = group.getWinner(prop);
    if (winner && winner->done() && winner->plan() != INVALID_EXPR_ID) {
        GroupExpr& expr = getExpr(winner->plan());
        const binder::BoundLogicalOperator& src = expr.isPhysical() ? expr.physOp().source : expr.op;
        const auto& desc = logicalOpDescriptorForOp(src);
        LogicalOpPtr result = desc.clone_payload(src);

        if (!expr.child_groups.empty() && desc.attach_children) {
            std::vector<LogicalOpPtr> children;
            children.reserve(expr.child_groups.size());
            for (GroupId child_gid : expr.child_groups)
                children.push_back(copyOutBoxed(resolveGroup(child_gid), PhysProp{}));
            desc.attach_children(*result, std::move(children));
        }
        return result;
    }

    return copyOutBoxed(root_gid);
}

std::unique_ptr<ChosenPlan> Memo::extractChosen(GroupId root_gid, const PhysProp& prop, ExprId preferred_winner) {
    Group& group = getGroup(root_gid);
    Winner* winner = nullptr;
    if (preferred_winner != INVALID_EXPR_ID) {
        for (Winner& w : group.winners) {
            if (w.plan() == preferred_winner && w.done() && w.physProp() == prop) {
                winner = &w;
                break;
            }
        }
    }
    if (!winner)
        winner = group.getWinner(prop);
    if (!winner || !winner->done() || winner->plan() == INVALID_EXPR_ID) {
        return nullptr;
    }

    GroupExpr& expr = getExpr(winner->plan());
    if (!expr.isPhysical()) {
        return nullptr;
    }

    const PhysicalExpr& phys = expr.physOp();
    const PhysicalOpDescriptor& pdesc = physicalOpDescriptor(phys.tag);

    auto plan = std::make_unique<ChosenPlan>();
    plan->tag = phys.tag;
    plan->payload = phys.payload;
    const auto& src_desc = logicalOpDescriptorForOp(phys.source);
    if (src_desc.clone_payload_into)
        src_desc.clone_payload_into(phys.source, plan->op);

    for (size_t i = 0; i < expr.child_groups.size(); ++i) {
        GroupId child_gid = resolveGroup(expr.child_groups[i]);
        const LogProp& child_lp = getGroup(child_gid).getLogProp(*this, catalog_);

        InputPropResult order = pdesc.input_reqd_prop
                                    ? pdesc.input_reqd_prop(phys, prop, static_cast<int>(i), child_lp, *this)
                                    : InputPropResult{};
        if (!order.possible)
            return nullptr;

        PhysProp child_prop;
        child_prop.setOrder(std::move(order.order));
        auto child_plan = extractChosen(child_gid, child_prop);
        if (!child_plan && child_prop.order().empty())
            child_plan = extractChosen(child_gid, PhysProp{});
        if (!child_plan)
            return nullptr;
        plan->children.push_back(std::move(child_plan));
    }

    std::vector<PhysProp> child_props;
    child_props.reserve(plan->children.size());
    for (const auto& child : plan->children) {
        PhysProp p;
        p.setOrder(child->provided_order);
        child_props.push_back(std::move(p));
    }
    std::vector<const PhysProp*> child_prop_ptrs;
    child_prop_ptrs.reserve(child_props.size());
    for (const auto& p : child_props)
        child_prop_ptrs.push_back(&p);
    PhysProp provided = pdesc.find_phys_prop ? pdesc.find_phys_prop(phys, child_prop_ptrs, *this) : PhysProp{};
    plan->provided_order = provided.order();

    if (pdesc.post_extract)
        pdesc.post_extract(*plan, *this);
    return plan;
}

GroupExpr* Memo::findDuplicate(const binder::BoundLogicalOperator& op, const std::vector<GroupId>& child_groups,
                               ExprId exclude_eid) {
    const std::vector<GroupId> canonical = canonicalizeChildren(child_groups);
    uint64_t h = computeHash(op, canonical);
    auto it = hash_table_.find(h);
    if (it == hash_table_.end())
        return nullptr;
    const auto& desc = logicalOpDescriptorForOp(op);
    for (ExprId eid : it->second) {
        if (eid == exclude_eid)
            continue;
        const GroupExpr& existing = getExpr(eid);
        if (existing.dead || existing.isPhysical())
            continue;
        if (existing.child_groups.size() != canonical.size())
            continue;
        bool children_match = true;
        for (size_t i = 0; i < canonical.size(); ++i) {
            if (resolveGroup(existing.child_groups[i]) != canonical[i]) {
                children_match = false;
                break;
            }
        }
        if (!children_match)
            continue;
        if (existing.op.index() != op.index())
            continue;
        if (!desc.equals_payload || !desc.equals_payload(existing.op, op))
            continue;
        return const_cast<GroupExpr*>(&existing);
    }
    return nullptr;
}

GroupExpr* Memo::findPhysDuplicate(const PhysicalExpr& phys, const std::vector<GroupId>& child_groups,
                                   ExprId exclude_eid) {
    const std::vector<GroupId> canonical = canonicalizeChildren(child_groups);
    uint64_t h = computePhysHash(phys, canonical);
    auto it = hash_table_.find(h);
    if (it == hash_table_.end())
        return nullptr;
    for (ExprId eid : it->second) {
        if (eid == exclude_eid)
            continue;
        const GroupExpr& existing = getExpr(eid);
        if (existing.dead || !existing.isPhysical())
            continue;
        if (existing.child_groups.size() != canonical.size())
            continue;
        bool children_match = true;
        for (size_t i = 0; i < canonical.size(); ++i) {
            if (resolveGroup(existing.child_groups[i]) != canonical[i]) {
                children_match = false;
                break;
            }
        }
        if (!children_match)
            continue;
        if (!equalPhysicalExpr(existing.physOp(), phys))
            continue;
        return const_cast<GroupExpr*>(&existing);
    }
    return nullptr;
}

GroupId Memo::mergeGroups(GroupId g1, GroupId g2) {
    std::deque<std::pair<GroupId, GroupId>> pending_merges;
    pending_merges.emplace_back(g1, g2);

    while (!pending_merges.empty()) {
        auto [raw_a, raw_b] = pending_merges.front();
        pending_merges.pop_front();

        GroupId a = resolveGroup(raw_a);
        GroupId b = resolveGroup(raw_b);
        if (a == b)
            continue;
        if (a > b)
            std::swap(a, b);

        Group& to_group = *groups_[a];
        Group& from_group = *groups_[b];

        auto references = [this](const Group& group, GroupId gid) {
            auto scan = [&](const std::vector<ExprId>& list) {
                for (ExprId eid : list) {
                    const GroupExpr& e = getExpr(eid);
                    if (e.dead)
                        continue;
                    for (GroupId child : e.child_groups) {
                        if (resolveGroup(child) == gid)
                            return true;
                    }
                }
                return false;
            };
            return scan(group.logical_exprs) || scan(group.physical_exprs);
        };
        if (references(to_group, b) || references(from_group, a)) {
            spdlog::warn("[memo] refusing group merge {} <- {}: would create a self-referencing group", b, a);
            continue;
        }

        // First move expressions & state from `b` into `a`, and establish
        // union-find forwarding `b -> a` so any subsequent lookup sees `a`.
        group_parent_[b] = a;

        // Reroute all active parent expressions referencing `b` -> `a`,
        // detecting cascading duplicates and queuing cross-group parent merges.
        for (auto& expr : exprs_) {
            if (expr->dead)
                continue;
            bool references_merged_group = false;
            for (GroupId cg : expr->child_groups) {
                if (cg == b) {
                    references_merged_group = true;
                    break;
                }
            }
            if (!references_merged_group)
                continue;

            // Unregister under old hash (temporarily restore `b` identity for
            // hash computation by computing hash with old children before rewrite).
            // Note: computeHash calls resolveGroup, so remove by scanning the
            // bucket containing expr->id if needed, or remove directly from
            // `hash_table_` before mutating group_parent_. Since we set
            // group_parent_[b] = a above, let's keep group_parent_[b] = b while
            // unregistering!
            group_parent_[b] = b;
            unregisterInHash(*expr);
            group_parent_[b] = a;

            for (GroupId& cg : expr->child_groups) {
                if (cg == b)
                    cg = a;
            }

            GroupExpr* dup = expr->isPhysical() ? findPhysDuplicate(expr->physOp(), expr->child_groups, expr->id)
                                                : findDuplicate(expr->op, expr->child_groups, expr->id);
            if (dup != nullptr) {
                const GroupId dup_g = resolveGroup(dup->group_id);
                const GroupId expr_g = resolveGroup(expr->group_id);
                expr->dead = true;

                // Remove dead expression from its owning group's list and
                // redirect any winner pointing at it to `dup->id`.
                Group& owner = *groups_[expr_g];
                auto& list = expr->isPhysical() ? owner.physical_exprs : owner.logical_exprs;
                list.erase(std::remove(list.begin(), list.end(), expr->id), list.end());
                if (!expr->isPhysical())
                    owner.built_logical_count = std::min(owner.built_logical_count, owner.logical_exprs.size());
                for (Winner& w : owner.winners) {
                    if (w.plan() == expr->id)
                        w.setPlan(dup->id);
                }

                if (dup_g != expr_g) {
                    pending_merges.emplace_back(dup_g, expr_g);
                }
                continue;
            }

            registerInHash(expr->id);
        }

        // Merge winner's circles (preserve cheaper real plan or stronger failure bound).
        for (const Winner& w : from_group.winners) {
            Winner* existing = to_group.getWinner(w.physProp());
            if (!existing) {
                to_group.winners.push_back(w);
                continue;
            }
            const bool from_has_plan = w.plan() != INVALID_EXPR_ID;
            const bool to_has_plan = existing->plan() != INVALID_EXPR_ID;
            if ((!to_has_plan && from_has_plan) || (to_has_plan && from_has_plan && w.cost() < existing->cost())) {
                existing->setPlan(w.plan());
                existing->setCost(w.cost());
                existing->setDone(w.done());
                existing->setOutputCardinality(w.outputCardinality());
            } else if (!to_has_plan && !from_has_plan && existing->cost() < w.cost()) {
                existing->setCost(w.cost());
                existing->setDone(existing->done() || w.done());
            }
        }
        from_group.winners.clear();

        // Move logical & physical expressions from `b` into `a`, deduplicating
        // any expressions that became identical inside `a`.
        for (ExprId eid : from_group.logical_exprs) {
            GroupExpr& expr = *exprs_[eid];
            if (expr.dead)
                continue;
            if (GroupExpr* dup = findDuplicate(expr.op, expr.child_groups, eid)) {
                unregisterInHash(expr);
                expr.dead = true;
                for (Winner& w : to_group.winners) {
                    if (w.plan() == eid)
                        w.setPlan(dup->id);
                }
                continue;
            }
            expr.group_id = a;
            to_group.logical_exprs.push_back(eid);
        }
        from_group.logical_exprs.clear();
        from_group.built_logical_count = 0;

        for (ExprId eid : from_group.physical_exprs) {
            GroupExpr& expr = *exprs_[eid];
            if (expr.dead)
                continue;
            if (GroupExpr* dup = findPhysDuplicate(expr.physOp(), expr.child_groups, eid)) {
                unregisterInHash(expr);
                expr.dead = true;
                for (Winner& w : to_group.winners) {
                    if (w.plan() == eid)
                        w.setPlan(dup->id);
                }
                continue;
            }
            expr.group_id = a;
            to_group.physical_exprs.push_back(eid);
        }
        from_group.physical_exprs.clear();

        // Merge unified two-phase state. Keep to_group.built_logical_count at
        // its pre-merge value (clamped to size) so any newly moved logical
        // expressions are enumerated incrementally if the group is re-visited.
        to_group.explored = to_group.explored && from_group.explored;
        to_group.exploring = to_group.exploring || from_group.exploring;
        to_group.building = to_group.building || from_group.building;
        to_group.built_logical_count = std::min(to_group.built_logical_count, to_group.logical_exprs.size());

        for (int ctx : from_group.pending_contexts) {
            if (std::find(to_group.pending_contexts.begin(), to_group.pending_contexts.end(), ctx) ==
                to_group.pending_contexts.end()) {
                to_group.pending_contexts.push_back(ctx);
            }
        }
        from_group.pending_contexts.clear();

        for (const PhysProp& prop : from_group.costing_props)
            to_group.markCosting(prop);
        from_group.costing_props.clear();

        to_group.invalidateLogProp(*this);
        from_group.invalidateLogProp(*this);
    }

    return resolveGroup(g1);
}

GroupExpr* Memo::insertExpr(std::unique_ptr<GroupExpr> expr, GroupId target_group) {
    target_group = resolveGroup(target_group);
    expr->child_groups = canonicalizeChildren(expr->child_groups);
    if (expr->id == INVALID_EXPR_ID)
        expr->id = newExprId();
    expr->group_id = target_group;
    GroupExpr* raw = expr.get();
    exprs_.push_back(std::move(expr));
    Group& group = getGroup(target_group);
    group.logical_exprs.push_back(raw->id);
    registerInHash(raw->id);
    group.invalidateLogProp(*this);
    return raw;
}

GroupExpr* Memo::insertPhysExpr(std::unique_ptr<GroupExpr> expr, GroupId target_group) {
    target_group = resolveGroup(target_group);
    expr->child_groups = canonicalizeChildren(expr->child_groups);
    if (auto* dup = findPhysDuplicate(expr->physOp(), expr->child_groups))
        return dup;

    if (expr->id == INVALID_EXPR_ID)
        expr->id = newExprId();
    expr->group_id = target_group;
    GroupExpr* raw = expr.get();
    exprs_.push_back(std::move(expr));
    getGroup(target_group).physical_exprs.push_back(raw->id);
    registerInHash(raw->id);
    return raw;
}

GroupExpr* Memo::createGroupWithExprBoxed(LogicalOpPtr op, std::vector<GroupId> child_groups) {
    if (!op)
        return nullptr;
    child_groups = canonicalizeChildren(child_groups);
    if (auto* dup = findDuplicate(*op, child_groups))
        return dup;

    GroupId gid = newGroupId();
    ExprId eid = newExprId();
    auto expr = makeLogicalGroupExprFromBox(eid, gid, std::move(op), std::move(child_groups));
    GroupExpr* raw = expr.get();
    groups_[gid]->logical_exprs.push_back(eid);
    exprs_.push_back(std::move(expr));
    registerInHash(eid);
    return raw;
}

// ============================================================
// Group — CBO methods
// ============================================================

Winner* Group::getWinner(const PhysProp& prop) {
    for (auto& w : winners) {
        if (w.physProp() == prop)
            return &w;
    }
    return nullptr;
}

void Group::newWinner(PhysProp prop, ExprId plan, Cost cost, bool done, double output_cardinality) {
    for (auto& w : winners) {
        if (w.physProp() == prop) {
            w.setPlan(plan);
            w.setCost(std::move(cost));
            w.setDone(done);
            w.setOutputCardinality(output_cardinality);
            return;
        }
    }
    winners.emplace_back(plan, std::move(prop), std::move(cost), done, output_cardinality);
}

bool Group::searchCircle(const Context& ctx, bool& moreSearch) const {
    const Winner* winner = nullptr;
    for (const auto& w : winners) {
        if (w.physProp() == ctx.getPhysProp()) {
            winner = &w;
            break;
        }
    }

    // Case (3): no winner for this property yet.
    if (!winner) {
        moreSearch = true;
        return false;
    }

    // In-progress winner (not yet done): cannot terminate search.
    if (!winner->done()) {
        moreSearch = true;
        return false;
    }

    const Cost& wCost = winner->cost();
    const Cost& cCost = ctx.getUpperBound();

    if (winner->plan() != INVALID_EXPR_ID) {
        if (wCost <= cCost) {
            // Case (2): real winner within context upper bound.
            moreSearch = false;
            return true;
        }
        // Case (1): real winner exceeds context upper bound -> impossible.
        moreSearch = false;
        return false;
    }

    // Completed failed search (plan == INVALID_EXPR_ID, done == true):
    if (wCost >= cCost) {
        // Case (1): previous failure bound >= current UB -> guaranteed impossible.
        moreSearch = false;
        return false;
    }
    // Case (4): current UB is looser than previous failure bound -> retry.
    moreSearch = true;
    return true;
}

bool Group::hasDoneWinner() const {
    for (const auto& w : winners) {
        if (w.done())
            return true;
    }
    return false;
}

// ============================================================
// Group — LogProp methods (delegates via LogicalOpDescriptor)
// ============================================================

const LogProp& Group::getLogProp(Memo& memo, const catalog::Catalog* catalog) {
    if (log_prop_valid_)
        return log_prop_;

    if (logical_exprs.empty()) {
        log_prop_.cardinality = 0.0;
        log_prop_.columns.clear();
        log_prop_.valid = true;
        log_prop_valid_ = true;
        return log_prop_;
    }

    GroupExpr& expr = memo.getExpr(logical_exprs.front());

    std::vector<LogProp> input_lps;
    input_lps.reserve(expr.child_groups.size());
    for (GroupId child_gid : expr.child_groups) {
        Group& child = memo.getGroup(child_gid);
        input_lps.push_back(child.getLogProp(memo, catalog));
        child.parents_.insert(memo.resolveGroup(id));
    }

    const auto& desc = logicalOpDescriptorForOp(expr.op);
    log_prop_ = desc.derive_log_prop ? desc.derive_log_prop(expr.op, input_lps, catalog) : LogProp{};
    log_prop_valid_ = true;
    return log_prop_;
}

void Group::invalidateLogProp(Memo& memo) {
    if (!log_prop_valid_ && parents_.empty())
        return;

    log_prop_valid_ = false;
    log_prop_.valid = false;

    auto parents_copy = std::move(parents_);
    parents_.clear();

    for (GroupId parent_gid : parents_copy) {
        memo.getGroup(parent_gid).invalidateLogProp(memo);
    }
}

// ============================================================
// Dump methods for CBO types
// ============================================================

std::string Cost::dump() const {
    if (isInfinity())
        return "INF";
    return std::to_string(value_);
}

std::string PhysProp::dump() const {
    if (order_keys_.empty())
        return "any";
    std::string out = "order[";
    for (size_t i = 0; i < order_keys_.size(); ++i) {
        if (i > 0)
            out += ",";
        const auto& key = order_keys_[i];
        out += "slot=" + std::to_string(key.slot_id);
        if (key.has_property) {
            if (!key.property_name.empty())
                out += "." + key.property_name;
            else
                out += ".p" + std::to_string(key.prop_id);
        }
        out += key.ascending ? " ASC" : " DESC";
    }
    out += "]";
    return out;
}

bool PhysProp::satisfies(const PhysProp& required) const {
    if (!required.order_keys_.empty()) {
        return orderCovers(order_keys_, required.order_keys_);
    }
    return true;
}

std::string Context::dump() const {
    return "Context{prop=" + prop_.dump() + ", ub=" + upper_bound_.dump() + (done_ ? ", done}" : "}");
}

} // namespace optimizer
} // namespace eugraph
