#include "query/optimizer/framework/memo.hpp"

#include "query/catalog/catalog.hpp"
#include "query/optimizer/analysis/order_analysis.hpp"
#include "query/optimizer/analysis/physical_properties.hpp"
#include "query/optimizer/framework/logical_op_descriptor.hpp"

#include <algorithm>
#include <spdlog/spdlog.h>
#include <unordered_set>

namespace eugraph {
namespace optimizer {

namespace {

bool isEnricherTag(PhysicalOpTag tag) {
    return tag == PhysicalOpTag::VertexEnrich || tag == PhysicalOpTag::EdgeEnrich || tag == PhysicalOpTag::PathEnrich ||
           tag == PhysicalOpTag::VertexPropertyExtract || tag == PhysicalOpTag::EdgePropertyExtract ||
           tag == PhysicalOpTag::PathPropertyExtract;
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
// Memo — global hash (Columbia: SSP::HashTbl)
// ============================================================

GroupId Memo::newGroupId() {
    auto id = next_group_id_++;
    groups_.push_back(std::make_unique<Group>(id));
    return id;
}

ExprId Memo::newExprId() {
    return next_expr_id_++;
}

uint64_t Memo::computeHash(const binder::BoundLogicalOperator& op, const std::vector<GroupId>& child_groups) const {
    // FNV-1a style hash combining op type, op content (via LogicalOpDescriptor),
    // and child group IDs.
    const auto& desc = logicalOpDescriptorForOp(op);
    uint64_t h = desc.hash_payload ? desc.hash_payload(op) : 0ULL;
    for (GroupId gid : child_groups) {
        h ^= gid;
        h *= 1099511628211ULL;
    }
    return h;
}

uint64_t Memo::computePhysHash(const PhysicalExpr& phys, const std::vector<GroupId>& child_groups) const {
    uint64_t h = hashPhysicalExpr(phys);
    for (GroupId gid : child_groups) {
        h ^= gid;
        h *= 1099511628211ULL;
    }
    return h;
}

void Memo::registerInHash(ExprId eid) {
    const GroupExpr& expr = getExpr(eid);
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
    // Extract children via LogicalOpDescriptor into heap-allocated boxes (keeps
    // recursion frames small on deep CREATE chains so ASan never overflows the
    // stack), then insert children bottom-up.
    const auto& desc = logicalOpDescriptorForOp(op);
    std::vector<LogicalOpPtr> children;
    if (desc.extract_children)
        desc.extract_children(op, children);

    std::vector<GroupId> child_groups;
    child_groups.reserve(children.size());
    for (auto& child : children) {
        if (child)
            child_groups.push_back(copyIn(*child));
    }

    // Content-aware dedup (Columbia SSP::FindDup + OP::operator==).
    if (auto* dup = findDuplicate(op, child_groups)) {
        return dup->group_id;
    }

    // No duplicate — create a new group
    GroupId gid = newGroupId();
    ExprId eid = newExprId();
    auto expr = makeLogicalGroupExpr(eid, gid, op, std::move(child_groups));
    if (desc.collect_requirements) {
        groups_[gid]->setRequirements(desc.collect_requirements(expr->op, catalog_));
    }
    groups_[gid]->logical_exprs.push_back(eid);
    exprs_.push_back(std::move(expr));
    registerInHash(eid);
    return gid;
}

LogicalOpPtr Memo::copyOutBoxed(GroupId root_gid) {
    Group& group = getGroup(root_gid);
    // RBO: take the last RBO-eligible logical expression (skipping CBO-only
    // alternatives such as IndexProbeJoin and PatternComprehensionFork).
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
            children.push_back(copyOutBoxed(child_gid));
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

        // copyOut feeds the planBound RBO fallback path, which re-derives all
        // materialization requirements itself. Keep child recursion at "any".
        if (!expr.child_groups.empty() && desc.attach_children) {
            std::vector<LogicalOpPtr> children;
            children.reserve(expr.child_groups.size());
            for (GroupId child_gid : expr.child_groups)
                children.push_back(copyOutBoxed(child_gid, PhysProp{}));
            desc.attach_children(*result, std::move(children));
        }
        return result;
    }

    // Fallback: RBO extraction (last RBO-eligible logical expression)
    return copyOutBoxed(root_gid);
}

void Memo::finalizeWinners() {
    for (auto& group : groups_) {
        for (Winner& winner : group->winners) {
            if (!winner.done() && winner.plan() != INVALID_EXPR_ID)
                winner.setDone(true);
        }
    }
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

    auto plan = std::make_unique<ChosenPlan>();
    plan->tag = expr.physOp().tag;
    plan->build_left = expr.physOp().build_left;
    plan->batch_shortest_path = expr.physOp().batch_shortest_path;
    plan->exists_probe = expr.physOp().exists_probe;
    plan->input_ordered = expr.physOp().sort_streaming;
    plan->input_ordered_prefix = expr.physOp().sort_prefix_streaming;
    const auto& src_desc = logicalOpDescriptorForOp(expr.physOp().source);
    if (src_desc.clone_payload_into)
        src_desc.clone_payload_into(expr.physOp().source, plan->op);
    plan->enrich_variable = expr.physOp().enrich_variable;
    plan->enrich_output = expr.physOp().output_mat;

    for (size_t i = 0; i < expr.child_groups.size(); ++i) {
        GroupId child_gid = expr.child_groups[i];
        VarRequirements child_mat;
        const LogProp& child_lp = getGroup(child_gid).getLogProp(*this, catalog_);
        if (i < expr.physOp().required_input_mat.size())
            mergeOnlyVariablesProducedBy(child_mat, expr.physOp().required_input_mat[i], child_lp);
        mergeOnlyVariablesProducedBy(child_mat, prop.materializations(), child_lp);

        bool is_enricher = isEnricherTag(expr.physOp().tag);
        if (is_enricher) {
            child_mat.clear();
        }

        if (is_enricher && child_gid == root_gid) {
            Winner* topology = group.getWinner(PhysProp{});
            if (!topology || !topology->done() || topology->plan() == INVALID_EXPR_ID || topology->plan() == expr.id) {
                return nullptr;
            }
            auto child_plan = extractChosen(child_gid, PhysProp{}, topology->plan());
            if (!child_plan)
                return nullptr;
            plan->children.push_back(std::move(child_plan));
            continue;
        }

        PhysProp child_prop;
        child_prop.setMaterializations(std::move(child_mat));
        auto order = PhysicalProperties::inputReqdProp(expr.physOp(), prop, i, child_lp, *this);
        if (!order.possible)
            return nullptr;
        child_prop.setOrder(std::move(order.order));
        auto child_plan = extractChosen(child_gid, child_prop);
        if (!child_plan && !child_prop.order().empty()) {
            PhysProp order_only;
            order_only.setOrder(child_prop.order());
            child_plan = extractChosen(child_gid, order_only);
        }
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
    PhysProp provided = PhysicalProperties::findPhysProp(expr.physOp(), child_prop_ptrs, *this);
    plan->provided_order = provided.order();

    PhysicalProperties::applyPostExtractSortFallback(*plan, *this);
    return plan;
}

GroupExpr* Memo::findDuplicate(const binder::BoundLogicalOperator& op, const std::vector<GroupId>& child_groups) {
    uint64_t h = computeHash(op, child_groups);
    auto it = hash_table_.find(h);
    if (it == hash_table_.end())
        return nullptr;
    const auto& desc = logicalOpDescriptorForOp(op);
    for (ExprId eid : it->second) {
        const GroupExpr& existing = getExpr(eid);
        if (existing.isPhysical())
            continue;
        if (existing.child_groups != child_groups)
            continue;
        if (existing.op.index() != op.index())
            continue;
        if (!desc.equals_payload || !desc.equals_payload(existing.op, op))
            continue;
        return const_cast<GroupExpr*>(&existing);
    }
    return nullptr;
}

GroupExpr* Memo::findPhysDuplicate(const PhysicalExpr& phys, const std::vector<GroupId>& child_groups) {
    uint64_t h = computePhysHash(phys, child_groups);
    auto it = hash_table_.find(h);
    if (it == hash_table_.end())
        return nullptr;
    for (ExprId eid : it->second) {
        const GroupExpr& existing = getExpr(eid);
        if (!existing.isPhysical())
            continue;
        if (existing.child_groups != child_groups)
            continue;
        if (!equalPhysicalExpr(existing.physOp(), phys))
            continue;
        return const_cast<GroupExpr*>(&existing);
    }
    return nullptr;
}

GroupId Memo::mergeGroups(GroupId g1, GroupId g2) {
    if (g1 == g2)
        return g1;

    if (g1 > g2)
        std::swap(g1, g2);

    Group& to_group = getGroup(g1);
    Group& from_group = getGroup(g2);

    auto references = [this](const Group& group, GroupId gid) {
        for (ExprId eid : group.logical_exprs) {
            for (GroupId child : getExpr(eid).child_groups) {
                if (child == gid)
                    return true;
            }
        }
        return false;
    };
    if (references(to_group, g2) || references(from_group, g1)) {
        spdlog::warn("[memo] refusing group merge {} <- {}: would create a self-referencing group", g2, g1);
        return g1;
    }

    for (auto& expr : exprs_) {
        bool references_merged_group = false;
        for (GroupId cg : expr->child_groups) {
            if (cg == g2) {
                references_merged_group = true;
                break;
            }
        }
        if (!references_merged_group)
            continue;

        unregisterInHash(*expr);
        for (GroupId& cg : expr->child_groups) {
            if (cg == g2)
                cg = g1;
        }
        registerInHash(expr->id);
    }

    for (const Winner& w : from_group.winners) {
        Winner* existing = to_group.getWinner(w.physProp());
        if (!existing) {
            to_group.winners.push_back(w);
            continue;
        }
        bool from_has_plan = w.plan() != INVALID_EXPR_ID;
        bool to_has_plan = existing->plan() != INVALID_EXPR_ID;
        if ((!to_has_plan && from_has_plan) || (to_has_plan && from_has_plan && w.cost() < existing->cost())) {
            existing->setPlan(w.plan());
            existing->setCost(w.cost());
            existing->setDone(w.done());
        }
    }
    from_group.winners.clear();

    if (from_group.requirementsValid()) {
        if (!to_group.requirementsValid()) {
            to_group.setRequirements(from_group.requirements());
        } else {
            VarRequirements merged = to_group.requirements();
            mergeVarRequirements(merged, from_group.requirements());
            to_group.setRequirements(std::move(merged));
        }
    }

    for (ExprId eid : from_group.logical_exprs) {
        exprs_[eid]->group_id = g1;
        to_group.logical_exprs.push_back(eid);
    }
    from_group.logical_exprs.clear();

    for (ExprId eid : from_group.physical_exprs) {
        exprs_[eid]->group_id = g1;
        to_group.physical_exprs.push_back(eid);
    }
    from_group.physical_exprs.clear();

    to_group.explored = to_group.explored && from_group.explored;
    to_group.optimized = to_group.optimized && from_group.optimized;
    to_group.exploring = to_group.exploring || from_group.exploring;
    to_group.optimizing = to_group.optimizing || from_group.optimizing;
    to_group.changed = to_group.changed || from_group.changed;

    to_group.invalidateLogProp(*this);
    from_group.invalidateLogProp(*this);

    return g1;
}

GroupExpr* Memo::insertExpr(std::unique_ptr<GroupExpr> expr, GroupId target_group) {
    if (expr->id == INVALID_EXPR_ID)
        expr->id = newExprId();
    expr->group_id = target_group;
    GroupExpr* raw = expr.get();
    exprs_.push_back(std::move(expr));
    getGroup(target_group).logical_exprs.push_back(raw->id);
    registerInHash(raw->id);
    getGroup(target_group).changed = true;
    getGroup(target_group).invalidateLogProp(*this);
    return raw;
}

GroupExpr* Memo::insertPhysExpr(std::unique_ptr<GroupExpr> expr, GroupId target_group) {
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

ExprId Memo::insertEnricherEnforcer(GroupId g, const VarRequirements& req_mat) {
    bool any_needed = false;
    for (const auto& [_, req] : req_mat) {
        if (!req.empty()) {
            any_needed = true;
            break;
        }
    }
    if (!any_needed)
        return INVALID_EXPR_ID;

    Group& group = getGroup(g);
    Winner* any_w = group.getWinner(PhysProp{});
    if (!any_w || !any_w->done() || any_w->plan() == INVALID_EXPR_ID)
        return INVALID_EXPR_ID;

    const LogProp& lp = group.getLogProp(*this, catalog_);

    auto baseTagFor = [&](const std::string& var) {
        for (const auto& col : lp.columns) {
            if (col.variable != var)
                continue;
            if (col.type_kind == binder::BoundTypeKind::EDGE || col.type_kind == binder::BoundTypeKind::EDGE_KEY)
                return PhysicalOpTag::EdgeEnrich;
            if (col.type_kind == binder::BoundTypeKind::PATH || col.type_kind == binder::BoundTypeKind::PATH_TOPOLOGY)
                return PhysicalOpTag::PathEnrich;
            break;
        }
        return PhysicalOpTag::VertexEnrich;
    };

    auto expandNeedEntire = [&](MaterializationReq req) {
        if (!req.need_entire || !catalog_)
            return req;
        const auto& labels = catalog_->allLabels();
        for (const auto& [lid, ldef] : labels) {
            for (const auto& pd : ldef.properties)
                req.need_props[lid].insert(pd.id);
        }
        return req;
    };

    auto makeTag = [&](PhysicalOpTag base, bool need_entire) {
        if (need_entire)
            return base;
        if (base == PhysicalOpTag::EdgeEnrich)
            return PhysicalOpTag::EdgePropertyExtract;
        if (base == PhysicalOpTag::PathEnrich)
            return PhysicalOpTag::PathPropertyExtract;
        return PhysicalOpTag::VertexPropertyExtract;
    };

    std::vector<std::pair<std::string, MaterializationReq>> needed;
    for (const auto& [var, req] : req_mat) {
        if (!req.empty())
            needed.emplace_back(var, expandNeedEntire(req));
    }
    if (needed.empty())
        return INVALID_EXPR_ID;

    PhysicalOpTag tag;
    VarRequirements output;
    if (needed.size() == 1) {
        const auto& [var, req] = needed.front();
        PhysicalOpTag base = baseTagFor(var);
        tag = makeTag(base, req.need_entire);
        output[var] = req;

        auto phys = std::make_unique<PhysicalExpr>();
        phys->tag = tag;
        phys->enrich_variable = var;
        phys->output_mat = output;
        auto gexpr = std::make_unique<GroupExpr>(INVALID_EXPR_ID, g, std::move(phys), std::vector<GroupId>{g});
        return insertPhysExpr(std::move(gexpr), g)->id;
    }

    bool any_entire = false;
    bool any_edge = false;
    bool any_path = false;
    for (const auto& [var, req] : needed) {
        any_entire = any_entire || req.need_entire;
        PhysicalOpTag base = baseTagFor(var);
        any_edge = any_edge || base == PhysicalOpTag::EdgeEnrich;
        any_path = any_path || base == PhysicalOpTag::PathEnrich;
        output[var] = req;
    }

    PhysicalOpTag base = PhysicalOpTag::VertexEnrich;
    if (any_edge && !any_path)
        base = PhysicalOpTag::EdgeEnrich;
    else if (any_path && !any_edge)
        base = PhysicalOpTag::PathEnrich;
    tag = makeTag(base, any_entire);

    auto phys = std::make_unique<PhysicalExpr>();
    phys->tag = tag;
    phys->enrich_variable.clear();
    phys->output_mat = std::move(output);
    auto gexpr = std::make_unique<GroupExpr>(INVALID_EXPR_ID, g, std::move(phys), std::vector<GroupId>{g});
    return insertPhysExpr(std::move(gexpr), g)->id;
}

GroupExpr* Memo::createGroupWithExprBoxed(LogicalOpPtr op, std::vector<GroupId> child_groups) {
    if (!op)
        return nullptr;
    if (auto* dup = findDuplicate(*op, child_groups))
        return dup;

    const auto& desc = logicalOpDescriptorForOp(*op);
    GroupId gid = newGroupId();
    ExprId eid = newExprId();
    auto expr = makeLogicalGroupExprFromBox(eid, gid, std::move(op), std::move(child_groups));
    GroupExpr* raw = expr.get();
    if (desc.collect_requirements) {
        groups_[gid]->setRequirements(desc.collect_requirements(expr->op, catalog_));
    }
    groups_[gid]->logical_exprs.push_back(eid);
    exprs_.push_back(std::move(expr));
    registerInHash(eid);
    getGroup(gid).changed = true;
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

    if (!winner) {
        moreSearch = true;
        return false;
    }

    if (!winner->done() && winner->plan() != INVALID_EXPR_ID) {
        moreSearch = true;
        return false;
    }

    const Cost& wCost = winner->cost();
    const Cost& cCost = ctx.getUpperBound();

    if (winner->plan() != INVALID_EXPR_ID) {
        if (wCost <= cCost) {
            moreSearch = false;
            return true;
        }
        moreSearch = false;
        return false;
    } else {
        if (wCost >= cCost) {
            moreSearch = false;
            return false;
        }
        moreSearch = true;
        return true;
    }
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
        if (!physical_exprs.empty()) {
            GroupExpr& pe = memo.getExpr(physical_exprs.front());
            if (isEnricherTag(pe.physOp().tag) && pe.child_groups.size() == 1) {
                Group& child = memo.getGroup(pe.child_groups[0]);
                log_prop_ = child.getLogProp(memo, catalog);
                child.parents_.insert(id);
                log_prop_valid_ = true;
                return log_prop_;
            }
        }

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
        child.parents_.insert(id);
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
    if (isAny())
        return "any";
    std::string out;
    if (order_ != SortOrder::any) {
        std::string dir = (order_ == SortOrder::ascending) ? "asc" : "desc";
        out = "sort(prop=" + std::to_string(prop_id_) + "," + dir + ")";
    }
    if (hasMaterializations()) {
        if (!out.empty())
            out += "+";
        out += "mat{";
        bool first = true;
        for (const auto& [var, req] : materializations_) {
            if (req.empty())
                continue;
            if (!first)
                out += ",";
            first = false;
            out += var;
            out += ":";
            if (req.need_labels)
                out += "L";
            for (const auto& [lid, props] : req.need_props) {
                out += "[label=" + std::to_string(lid) + ":";
                bool pfirst = true;
                for (uint16_t pid : props) {
                    if (!pfirst)
                        out += ",";
                    pfirst = false;
                    out += std::to_string(pid);
                }
                out += "]";
            }
        }
        out += "}";
    }
    return out.empty() ? "any" : out;
}

bool PhysProp::satisfies(const PhysProp& required) const {
    if (!required.order_keys_.empty()) {
        if (!orderCovers(order_keys_, required.order_keys_)) {
            return false;
        }
    } else if (required.order_ != SortOrder::any) {
        if (order_ != required.order_ || prop_id_ != required.prop_id_)
            return false;
    }
    if (!satisfiesVarRequirements(materializations_, required.materializations_)) {
        return false;
    }
    return true;
}

std::string Context::dump() const {
    return "Context{prop=" + prop_.dump() + ", ub=" + upper_bound_.dump() + (done_ ? ", done}" : "}");
}

} // namespace optimizer
} // namespace eugraph
