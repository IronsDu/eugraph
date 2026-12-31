#include "query/optimizer/rules/logical/pattern_comprehension_shared_prefix.hpp"

#include "common/config/env_vars.hpp"
#include "query/catalog/catalog.hpp"
#include "query/function/function_registry.hpp"
#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/optimizer/logical_model/operator_clone.hpp"
#include "query/optimizer/logical_model/operator_eq.hpp"
#include "query/planner/bound_expression/bound_expression.hpp"
#include "query/planner/bound_expression/bound_expression_walk.hpp"
#include "query/planner/bound_logical_plan.hpp"
#include "query/planner/logical_plan/operator/bound_aggregate_op.hpp"
#include "query/planner/logical_plan/operator/bound_binary_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_expand_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_apply_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_fork_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_unwind_op.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdlib>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace eugraph {
namespace optimizer {

namespace {

using binder::BoundAggregateOp;
using binder::BoundExpandOp;
using binder::BoundFilterOp;
using binder::BoundLogicalOperator;
using binder::BoundPatternComprehensionApplyOp;
using binder::BoundPatternComprehensionForkOp;
using binder::BoundProjectOp;
using binder::BoundType;
using binder::SlotId;

bool debugEnabled() {
    static const bool enabled = std::getenv(config::kEnvSharedPrefixDebug) != nullptr;
    return enabled;
}

/// Diagnostics only (env-gated): never changes the produced plan.
void debug(const std::string& message) {
    if (debugEnabled())
        spdlog::info("[shared-prefix] {}", message);
}

void bail(const std::string& why) {
    debug("no candidate: " + why);
}

// ============================================================
// Structural helpers
// ============================================================

std::vector<BoundLogicalOperator*> childRefs(BoundLogicalOperator& op) {
    std::vector<BoundLogicalOperator*> out;
    forEachLogicalChild(op, [&out](BoundLogicalOperator& child) { out.push_back(&child); });
    return out;
}

std::vector<const BoundLogicalOperator*> childRefs(const BoundLogicalOperator& op) {
    std::vector<const BoundLogicalOperator*> out;
    forEachLogicalChild(const_cast<BoundLogicalOperator&>(op),
                        [&out](BoundLogicalOperator& child) { out.push_back(&child); });
    return out;
}

/// True when the two plans are structurally identical: payload equality plus
/// recursive child equality. `equalBoundLogicalOperator` deliberately compares
/// payloads only (children are memo groups), so plan-level comparison has to
/// add the recursion.
bool planTreesEqual(const BoundLogicalOperator& a, const BoundLogicalOperator& b) {
    if (a.index() != b.index())
        return false;
    if (!equalBoundLogicalOperator(a, b))
        return false;
    auto ca = childRefs(a);
    auto cb = childRefs(b);
    if (ca.size() != cb.size())
        return false;
    for (size_t i = 0; i < ca.size(); ++i) {
        if (!planTreesEqual(*ca[i], *cb[i]))
            return false;
    }
    return true;
}

/// Materialize one memo group's *original* logical expression. Using the first
/// expression (not the last, as RBO copyOut does) keeps the two sides of the
/// rule symmetric: transformation rules fire per group and their timing can
/// otherwise make one side look rewritten while the other still has the binder
/// shape.
BoundLogicalOperator materializeExpr(const GroupExpr& expr, Memo& memo);

BoundLogicalOperator materializeGroupFirst(Memo& memo, GroupId gid) {
    Group& group = memo.getGroup(gid);
    if (group.logical_exprs.empty())
        return BoundLogicalOperator(binder::BoundSingletonOp{});
    return materializeExpr(memo.getExpr(group.logical_exprs.front()), memo);
}

BoundLogicalOperator materializeExpr(const GroupExpr& expr, Memo& memo) {
    BoundLogicalOperator result = cloneBoundLogicalOperator(expr.op);
    if (auto* fork = std::get_if<std::unique_ptr<BoundPatternComprehensionForkOp>>(&result); fork && *fork) {
        if (expr.child_groups.size() >= 2) {
            (*fork)->left = materializeGroupFirst(memo, expr.child_groups[0]);
            (*fork)->anchor = materializeGroupFirst(memo, expr.child_groups[1]);
            (*fork)->branches.resize(expr.child_groups.size() - 2);
            for (size_t i = 2; i < expr.child_groups.size(); ++i)
                (*fork)->branches[i - 2] = materializeGroupFirst(memo, expr.child_groups[i]);
        }
        return result;
    }
    if (expr.child_groups.size() == 1) {
        auto child = materializeGroupFirst(memo, expr.child_groups[0]);
        setChild(result, std::move(child));
    } else if (expr.child_groups.size() == 2) {
        if (std::holds_alternative<std::unique_ptr<binder::BoundBinaryJoinOp>>(result)) {
            auto& join = std::get<std::unique_ptr<binder::BoundBinaryJoinOp>>(result);
            join->left = materializeGroupFirst(memo, expr.child_groups[0]);
            join->right = materializeGroupFirst(memo, expr.child_groups[1]);
        } else if (std::holds_alternative<std::unique_ptr<BoundPatternComprehensionApplyOp>>(result)) {
            auto& pc = std::get<std::unique_ptr<BoundPatternComprehensionApplyOp>>(result);
            pc->left = materializeGroupFirst(memo, expr.child_groups[0]);
            pc->right = materializeGroupFirst(memo, expr.child_groups[1]);
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundSemiJoinOp>>(result)) {
            auto& sj = std::get<std::unique_ptr<binder::BoundSemiJoinOp>>(result);
            sj->left = materializeGroupFirst(memo, expr.child_groups[0]);
            sj->right = materializeGroupFirst(memo, expr.child_groups[1]);
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundLeftJoinOp>>(result)) {
            auto& lj = std::get<std::unique_ptr<binder::BoundLeftJoinOp>>(result);
            lj->left = materializeGroupFirst(memo, expr.child_groups[0]);
            lj->right = materializeGroupFirst(memo, expr.child_groups[1]);
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundUnionOp>>(result)) {
            auto& uo = std::get<std::unique_ptr<binder::BoundUnionOp>>(result);
            uo->left = materializeGroupFirst(memo, expr.child_groups[0]);
            uo->right = materializeGroupFirst(memo, expr.child_groups[1]);
        }
    }
    return result;
}

// ============================================================
// Renaming the second comprehension's generated variables onto the first
// ============================================================

struct NameMap {
    std::unordered_map<std::string, std::string> names; // second -> first
    std::unordered_map<SlotId, SlotId> slots;
    // ScopeId is provenance only (AGENTS.md: never a second identity source),
    // but the content comparator includes it, so equivalent bindings from two
    // sibling comprehensions must be mapped as well.
    std::unordered_map<uint32_t, uint32_t> scopes;
    // Binding column index -> canonical column index. Column indices are a
    // bind-time scoping artifact (each comprehension numbers its own columns);
    // payload equality compares them, so the sibling is rewritten to the
    // canonical side's indices. Lowering re-resolves columns through SlotIds.
    std::unordered_map<SlotId, uint32_t> slot_columns;
};

/// Collect binding name -> binding slot from a pattern subtree. Several operand
/// fields are not set by the binder (Expand src/edge slots, LabelScan outputs),
/// so pairing must fall back to the name carried by the expression/operator.
void collectNameSlots(const BoundLogicalOperator& op, std::unordered_map<std::string, SlotId>& out) {
    auto add = [&out](const std::string& name, SlotId slot) {
        if (!name.empty() && slot != binder::INVALID_SLOT_ID && out.find(name) == out.end())
            out[name] = slot;
    };
    auto walkExpr = [&](const binder::BoundExpression& x) {
        std::function<void(const binder::BoundExpression&)> rec = [&](const binder::BoundExpression& e) {
            if (auto* r = std::get_if<binder::BoundColumnRef>(&e))
                add(r->name, r->slot_id);
            if (auto* v = std::get_if<binder::BoundVariableRef>(&e))
                (void)v;
            if (auto* p = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&e)) {
                if (*p)
                    rec((*p)->object);
            } else if (auto* d = std::get_if<std::unique_ptr<binder::BoundDynamicPropertyRef>>(&e)) {
                if (*d)
                    rec((*d)->object);
            } else if (auto* c = std::get_if<std::unique_ptr<binder::BoundLabelCast>>(&e)) {
                if (*c)
                    rec((*c)->object);
            }
            binder::forEachSubExpr(e, rec);
        };
        rec(x);
    };
    std::function<void(const BoundLogicalOperator&)> visit = [&](const BoundLogicalOperator& node) {
        std::visit(
            [&](const auto& v) {
                using T = std::decay_t<decltype(v)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<BoundExpandOp>>) {
                    if (v) {
                        add(v->src_variable, v->src_slot_id);
                        add(v->dst_variable, v->dst_slot_id);
                        add(v->edge_variable, v->edge_slot_id);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                    if (v) {
                        add(v->src_variable, v->src_slot_id);
                        add(v->dst_variable, v->dst_slot_id);
                        add(v->edge_variable, v->edge_slot_id);
                        add(v->path_variable, v->path_slot_id);
                    }
                } else if constexpr (std::is_same_v<T, binder::BoundCorrelatedSourceOp>) {
                    for (size_t i = 0; i < v.variables.size() && i < v.slot_ids.size(); ++i)
                        add(v.variables[i], v.slot_ids[i]);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>>) {
                    if (v)
                        add(v->variable, v->variable_slot_id);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundFilterOp>>) {
                    if (v)
                        walkExpr(v->predicate);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundProjectOp>>) {
                    if (v)
                        for (const auto& item : v->items)
                            walkExpr(item.expr);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundAggregateOp>>) {
                    if (v) {
                        for (const auto& key : v->group_keys)
                            walkExpr(key);
                        for (const auto& item : v->aggregates)
                            for (const auto& arg : item.arguments)
                                walkExpr(arg);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>>) {
                    if (v)
                        for (const auto& cond : v->join_conditions)
                            walkExpr(cond);
                }
            },
            node);
        for (const auto* child : childRefs(node))
            visit(*child);
    };
    visit(op);
}

/// Collect slot -> binding column index from every column reference of a plan
/// subtree (first occurrence wins: one binding has one canonical column).
void collectSlotColumns(const BoundLogicalOperator& op, std::unordered_map<SlotId, uint32_t>& out) {
    std::function<void(const binder::BoundExpression&)> walk = [&](const binder::BoundExpression& x) {
        if (auto* r = std::get_if<binder::BoundColumnRef>(&x)) {
            if (r->slot_id != binder::INVALID_SLOT_ID && out.find(r->slot_id) == out.end())
                out[r->slot_id] = r->column_index;
        }
        if (auto* p = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&x)) {
            if (*p)
                walk((*p)->object);
        } else if (auto* d = std::get_if<std::unique_ptr<binder::BoundDynamicPropertyRef>>(&x)) {
            if (*d)
                walk((*d)->object);
        } else if (auto* c = std::get_if<std::unique_ptr<binder::BoundLabelCast>>(&x)) {
            if (*c)
                walk((*c)->object);
        }
        binder::forEachSubExpr(x, walk);
    };
    std::function<void(const BoundLogicalOperator&)> visit = [&](const BoundLogicalOperator& node) {
        if (auto* f = std::get_if<std::unique_ptr<BoundFilterOp>>(&node)) {
            if (*f)
                walk((*f)->predicate);
        } else if (auto* pr = std::get_if<std::unique_ptr<BoundProjectOp>>(&node)) {
            if (*pr)
                for (const auto& item : (*pr)->items)
                    walk(item.expr);
        } else if (auto* agg = std::get_if<std::unique_ptr<BoundAggregateOp>>(&node)) {
            if (*agg) {
                for (const auto& key : (*agg)->group_keys)
                    walk(key);
                for (const auto& item : (*agg)->aggregates)
                    for (const auto& arg : item.arguments)
                        walk(arg);
            }
        } else if (auto* uw = std::get_if<std::unique_ptr<binder::BoundUnwindOp>>(&node)) {
            if (*uw)
                walk((*uw)->list_expr);
        }
        for (const auto* child : childRefs(node))
            visit(*child);
    };
    visit(op);
}

/// Collect slot -> scope from every column reference of a plan subtree.
void collectSlotScopes(const BoundLogicalOperator& op, std::unordered_map<SlotId, uint32_t>& out) {
    std::function<void(const binder::BoundExpression&)> walk = [&](const binder::BoundExpression& x) {
        if (auto* r = std::get_if<binder::BoundColumnRef>(&x)) {
            if (r->slot_id != binder::INVALID_SLOT_ID && r->scope_id != binder::INVALID_SCOPE_ID &&
                out.find(r->slot_id) == out.end())
                out[r->slot_id] = r->scope_id;
        }
        if (auto* p = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&x)) {
            if (*p)
                walk((*p)->object);
        } else if (auto* d = std::get_if<std::unique_ptr<binder::BoundDynamicPropertyRef>>(&x)) {
            if (*d)
                walk((*d)->object);
        } else if (auto* c = std::get_if<std::unique_ptr<binder::BoundLabelCast>>(&x)) {
            if (*c)
                walk((*c)->object);
        }
        binder::forEachSubExpr(x, walk);
    };
    std::function<void(const BoundLogicalOperator&)> visit = [&](const BoundLogicalOperator& node) {
        if (auto* f = std::get_if<std::unique_ptr<BoundFilterOp>>(&node)) {
            if (*f)
                walk((*f)->predicate);
        } else if (auto* pr = std::get_if<std::unique_ptr<BoundProjectOp>>(&node)) {
            if (*pr)
                for (const auto& item : (*pr)->items)
                    walk(item.expr);
        } else if (auto* agg = std::get_if<std::unique_ptr<BoundAggregateOp>>(&node)) {
            if (*agg) {
                for (const auto& key : (*agg)->group_keys)
                    walk(key);
                for (const auto& item : (*agg)->aggregates)
                    for (const auto& arg : item.arguments)
                        walk(arg);
            }
        } else if (auto* uw = std::get_if<std::unique_ptr<binder::BoundUnwindOp>>(&node)) {
            if (*uw)
                walk((*uw)->list_expr);
        }
        for (const auto* child : childRefs(node))
            visit(*child);
    };
    visit(op);
}

void renameExpression(binder::BoundExpression& expr, const NameMap& map) {
    if (auto* ref = std::get_if<binder::BoundColumnRef>(&expr)) {
        auto it = map.names.find(ref->name);
        if (it != map.names.end())
            ref->name = it->second;
        auto sit = map.slots.find(ref->slot_id);
        if (sit != map.slots.end())
            ref->slot_id = sit->second;
        auto cit = map.slot_columns.find(ref->slot_id);
        if (cit != map.slot_columns.end())
            ref->column_index = cit->second;
        auto scit = map.scopes.find(ref->scope_id);
        if (scit != map.scopes.end())
            ref->scope_id = scit->second;
    } else if (auto* vref = std::get_if<binder::BoundVariableRef>(&expr)) {
        auto it = map.names.find(vref->name);
        if (it != map.names.end())
            vref->name = it->second;
    }
    if (auto* pref = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&expr)) {
        if (*pref)
            renameExpression((*pref)->object, map);
    } else if (auto* dref = std::get_if<std::unique_ptr<binder::BoundDynamicPropertyRef>>(&expr)) {
        if (*dref)
            renameExpression((*dref)->object, map);
    } else if (auto* cast = std::get_if<std::unique_ptr<binder::BoundLabelCast>>(&expr)) {
        if (*cast)
            renameExpression((*cast)->object, map);
    }
    binder::forEachSubExpr(expr, [&map](binder::BoundExpression& child) { renameExpression(child, map); });
}

void renameVars(std::string& name, SlotId& slot, const NameMap& map) {
    auto it = map.names.find(name);
    if (it != map.names.end())
        name = it->second;
    auto sit = map.slots.find(slot);
    if (sit != map.slots.end())
        slot = sit->second;
}

void renameCorrelation(std::vector<BoundPatternComprehensionApplyOp::Correlation>& corrs, const NameMap& map) {
    for (auto& corr : corrs) {
        auto it = map.names.find(corr.left_var);
        if (it != map.names.end())
            corr.left_var = it->second;
        auto sit = map.slots.find(corr.left_slot);
        if (sit != map.slots.end())
            corr.left_slot = sit->second;
        auto rsit = map.slots.find(corr.right_slot);
        if (rsit != map.slots.end())
            corr.right_slot = rsit->second;
    }
}

/// Rename the operator's own payload (expressions, variable names, slots) and
/// recurse into every child.
void renameSubtree(BoundLogicalOperator& op, const NameMap& map) {
    std::visit(
        [&](auto& val) {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<BoundFilterOp>>) {
                if (val)
                    renameExpression(val->predicate, map);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundProjectOp>>) {
                if (val) {
                    for (auto& item : val->items) {
                        renameExpression(item.expr, map);
                        auto it = map.names.find(item.alias);
                        if (it != map.names.end())
                            item.alias = it->second;
                        auto sit = map.slots.find(item.slot);
                        if (sit != map.slots.end())
                            item.slot = sit->second;
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundAggregateOp>>) {
                if (val) {
                    for (auto& key : val->group_keys)
                        renameExpression(key, map);
                    for (auto& agg : val->aggregates)
                        for (auto& arg : agg.arguments)
                            renameExpression(arg, map);
                    for (auto& name : val->output_names) {
                        auto it = map.names.find(name);
                        if (it != map.names.end())
                            name = it->second;
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>>) {
                if (val)
                    for (auto& item : val->items)
                        renameExpression(item.expr, map);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>>) {
                if (val) {
                    renameExpression(val->list_expr, map);
                    renameVars(val->variable, val->variable_slot_id, map);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<BoundExpandOp>>) {
                if (val) {
                    renameVars(val->src_variable, val->src_slot_id, map);
                    renameVars(val->dst_variable, val->dst_slot_id, map);
                    renameVars(val->edge_variable, val->edge_slot_id, map);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                if (val) {
                    // The source is a bound variable, not introduced here, so
                    // carry its binder slot through the rename as well.
                    renameVars(val->src_variable, val->src_slot_id, map);
                    renameVars(val->dst_variable, val->dst_slot_id, map);
                    renameVars(val->edge_variable, val->edge_slot_id, map);
                    renameVars(val->path_variable, val->path_slot_id, map);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>>) {
                if (val) {
                    for (auto& cond : val->join_conditions)
                        renameExpression(cond, map);
                    auto it = map.names.find(val->endpoint_probe_edge_var);
                    if (it != map.names.end())
                        val->endpoint_probe_edge_var = it->second;
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>>) {
                if (val)
                    for (auto& corr : val->correlation) {
                        auto it = map.names.find(corr.left_var);
                        if (it != map.names.end())
                            corr.left_var = it->second;
                        auto sit = map.slots.find(corr.left_slot);
                        if (sit != map.slots.end())
                            corr.left_slot = sit->second;
                    }
            } else if constexpr (std::is_same_v<T, binder::BoundCorrelatedSourceOp>) {
                for (auto& name : val.variables) {
                    auto it = map.names.find(name);
                    if (it != map.names.end())
                        name = it->second;
                }
                for (auto& slot : val.slot_ids) {
                    auto sit = map.slots.find(slot);
                    if (sit != map.slots.end())
                        slot = sit->second;
                }
            } else if constexpr (std::is_same_v<T, binder::BoundScanOp> ||
                                 std::is_same_v<T, binder::BoundLabelScanOp>) {
                auto it = map.names.find(val.variable);
                if (it != map.names.end())
                    val.variable = it->second;
                auto sit = map.slots.find(val.slot_id);
                if (sit != map.slots.end())
                    val.slot_id = sit->second;
            }
        },
        op);
    forEachLogicalChild(op, [&map](BoundLogicalOperator& child) { renameSubtree(child, map); });
}

/// Pair the named fields of two aligned pattern subtrees and extend `map` with
/// second -> first. Returns false when the shapes do not line up.
bool collectNamePairs(BoundLogicalOperator& canonical, BoundLogicalOperator& other, NameMap& map) {
    if (canonical.index() != other.index())
        return false;

    std::visit(
        [&](auto& c) {
            using T = std::decay_t<decltype(c)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<BoundExpandOp>>) {
                auto& o = std::get<std::unique_ptr<BoundExpandOp>>(other);
                if (!c || !o)
                    return;
                auto add = [&map](const std::string& from, const std::string& to, SlotId from_slot, SlotId to_slot) {
                    if (!from.empty() && from != to)
                        map.names[from] = to;
                    if (from_slot != binder::INVALID_SLOT_ID && to_slot != binder::INVALID_SLOT_ID &&
                        from_slot != to_slot)
                        map.slots[from_slot] = to_slot;
                };
                add(o->src_variable, c->src_variable, o->src_slot_id, c->src_slot_id);
                add(o->dst_variable, c->dst_variable, o->dst_slot_id, c->dst_slot_id);
                add(o->edge_variable, c->edge_variable, o->edge_slot_id, c->edge_slot_id);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                auto& o = std::get<std::unique_ptr<binder::BoundVarLenExpandOp>>(other);
                if (!c || !o)
                    return;
                auto add = [&map](const std::string& from, const std::string& to, SlotId from_slot, SlotId to_slot) {
                    if (!from.empty() && from != to)
                        map.names[from] = to;
                    if (from_slot != binder::INVALID_SLOT_ID && to_slot != binder::INVALID_SLOT_ID &&
                        from_slot != to_slot)
                        map.slots[from_slot] = to_slot;
                };
                add(o->src_variable, c->src_variable, o->src_slot_id, c->src_slot_id);
                add(o->dst_variable, c->dst_variable, o->dst_slot_id, c->dst_slot_id);
                add(o->edge_variable, c->edge_variable, o->edge_slot_id, c->edge_slot_id);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                auto& o = std::get<std::unique_ptr<binder::BoundVarLenExpandOp>>(other);
                if (!c || !o)
                    return;
                auto add = [&map](const std::string& from, const std::string& to, SlotId from_slot, SlotId to_slot) {
                    if (!from.empty() && from != to)
                        map.names[from] = to;
                    if (from_slot != binder::INVALID_SLOT_ID && to_slot != binder::INVALID_SLOT_ID &&
                        from_slot != to_slot)
                        map.slots[from_slot] = to_slot;
                };
                add(o->src_variable, c->src_variable, o->src_slot_id, c->src_slot_id);
                add(o->dst_variable, c->dst_variable, o->dst_slot_id, c->dst_slot_id);
                add(o->edge_variable, c->edge_variable, o->edge_slot_id, c->edge_slot_id);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                auto& o = std::get<std::unique_ptr<binder::BoundVarLenExpandOp>>(other);
                if (!c || !o)
                    return;
                auto add = [&map](const std::string& from, const std::string& to, SlotId from_slot, SlotId to_slot) {
                    if (!from.empty() && from != to)
                        map.names[from] = to;
                    if (from_slot != binder::INVALID_SLOT_ID && to_slot != binder::INVALID_SLOT_ID &&
                        from_slot != to_slot)
                        map.slots[from_slot] = to_slot;
                };
                add(o->src_variable, c->src_variable, o->src_slot_id, c->src_slot_id);
                add(o->dst_variable, c->dst_variable, o->dst_slot_id, c->dst_slot_id);
                add(o->edge_variable, c->edge_variable, o->edge_slot_id, c->edge_slot_id);
            } else if constexpr (std::is_same_v<T, binder::BoundCorrelatedSourceOp>) {
                auto& o = std::get<binder::BoundCorrelatedSourceOp>(other);
                const size_t n = std::min(c.variables.size(), o.variables.size());
                for (size_t i = 0; i < n; ++i) {
                    if (o.variables[i] != c.variables[i])
                        map.names[o.variables[i]] = c.variables[i];
                    const SlotId os = i < o.slot_ids.size() ? o.slot_ids[i] : binder::INVALID_SLOT_ID;
                    const SlotId cs = i < c.slot_ids.size() ? c.slot_ids[i] : binder::INVALID_SLOT_ID;
                    if (os != binder::INVALID_SLOT_ID && cs != binder::INVALID_SLOT_ID && os != cs)
                        map.slots[os] = cs;
                }
            } else if constexpr (std::is_same_v<T, binder::BoundScanOp> ||
                                 std::is_same_v<T, binder::BoundLabelScanOp>) {
                auto& o = std::get<T>(other);
                if (o.variable != c.variable)
                    map.names[o.variable] = c.variable;
                if (o.slot_id != binder::INVALID_SLOT_ID && c.slot_id != binder::INVALID_SLOT_ID &&
                    o.slot_id != c.slot_id)
                    map.slots[o.slot_id] = c.slot_id;
            }
        },
        canonical);

    auto cc = childRefs(canonical);
    auto co = childRefs(other);
    if (cc.size() != co.size())
        return false;
    for (size_t i = 0; i < cc.size(); ++i) {
        if (!collectNamePairs(*cc[i], *co[i], map))
            return false;
    }
    return true;
}

// ============================================================
// Side description
// ============================================================

/// Everything the rewrite needs from one stacked comprehension:
///   outer Apply (left = outer pipeline, right = keys=[] collect)
///     -> collect Aggregate
///          -> inner Apply (left = UNWIND, right = pattern aggregate)
///               -> inner Aggregate (groupBy=[batch key], collect)
///                    -> Project (weight literal + batch key)
///                         -> pattern tree
struct Side {
    BoundPatternComprehensionApplyOp* outer = nullptr;
    BoundAggregateOp* outer_collect = nullptr;
    BoundPatternComprehensionApplyOp* inner = nullptr;
    BoundAggregateOp* inner_collect = nullptr;
    BoundProjectOp* project = nullptr;
    BoundLogicalOperator* pattern = nullptr;
};

bool describeSide(BoundLogicalOperator& apply_op, Side& side) {
    auto* outer = std::get_if<std::unique_ptr<BoundPatternComprehensionApplyOp>>(&apply_op);
    if (!outer || !*outer)
        return false;
    side.outer = outer->get();
    if (side.outer->existence_only || side.outer->size_only_output || side.outer->correlation.empty() ||
        side.outer->batch_enabled || side.outer->outputs.size() != 1)
        return false;

    auto* collect = std::get_if<std::unique_ptr<BoundAggregateOp>>(&side.outer->right);
    if (!collect || !*collect || !(*collect)->group_keys.empty() || (*collect)->aggregates.size() != 1 ||
        (*collect)->output_names.size() != 1)
        return false;
    side.outer_collect = collect->get();

    auto* inner = std::get_if<std::unique_ptr<BoundPatternComprehensionApplyOp>>(&side.outer_collect->child);
    if (!inner || !*inner)
        return false;
    side.inner = inner->get();
    if (side.inner->existence_only || side.inner->size_only_output || side.inner->correlation.empty() ||
        !side.inner->batch_enabled || side.inner->batch_var.empty() ||
        side.inner->batch_slot_id == binder::INVALID_SLOT_ID || side.inner->outputs.size() != 1)
        return false;

    auto* inner_collect = std::get_if<std::unique_ptr<BoundAggregateOp>>(&side.inner->right);
    if (!inner_collect || !*inner_collect)
        return false;
    side.inner_collect = inner_collect->get();
    if (side.inner_collect->group_keys.size() != 1 || side.inner_collect->aggregates.size() != 1 ||
        side.inner_collect->output_names.size() != 2)
        return false;

    auto* project = std::get_if<std::unique_ptr<BoundProjectOp>>(&side.inner_collect->child);
    if (!project || !*project || (*project)->items.size() != 2)
        return false;
    side.project = project->get();
    // Item 0 is the constant weight, item 1 the per-comprehension batch key.
    if (!std::holds_alternative<binder::BoundLiteral>((*project)->items[0].expr))
        return false;
    auto* batch_ref = std::get_if<binder::BoundColumnRef>(&(*project)->items[1].expr);
    if (batch_ref == nullptr || batch_ref->slot_id != side.inner->batch_slot_id ||
        (*project)->items[1].alias != side.inner->batch_var)
        return false;
    side.pattern = &(*project)->child;
    return true;
}

// ============================================================
// The single allowed structural difference: one Expand's destination labels
// ============================================================

struct LabelDiff {
    BoundExpandOp* a = nullptr; // canonical side (outer Apply)
    BoundExpandOp* b = nullptr; // renamed side
    std::vector<LabelId> a_labels;
    std::vector<LabelId> b_labels;
};

bool sameLabelSet(std::vector<LabelId> x, std::vector<LabelId> y) {
    std::sort(x.begin(), x.end());
    std::sort(y.begin(), y.end());
    return x == y;
}

/// Compare two renamed pattern trees: identical except at most one Expand whose
/// `dst_label_ids` differ. Any other difference rejects the candidate.
bool comparePatternTrees(BoundLogicalOperator& a, BoundLogicalOperator& b, LabelDiff& diff) {
    if (a.index() != b.index()) {
        debug("pattern type mismatch " + std::to_string(a.index()) + " vs " + std::to_string(b.index()));
        return false;
    }

    if (auto* ea = std::get_if<std::unique_ptr<BoundExpandOp>>(&a)) {
        auto* eb = std::get_if<std::unique_ptr<BoundExpandOp>>(&b);
        if (!ea || !eb || !*ea || !*eb)
            return false;
        // Compare every Expand field except the label restriction.
        auto clone_a = cloneBoundLogicalOperator(a);
        auto clone_b = cloneBoundLogicalOperator(b);
        auto& ca = std::get<std::unique_ptr<BoundExpandOp>>(clone_a);
        auto& cb = std::get<std::unique_ptr<BoundExpandOp>>(clone_b);
        ca->dst_label_ids.clear();
        cb->dst_label_ids.clear();
        if (!equalBoundLogicalOperator(clone_a, clone_b)) {
            debug("Expand payload mismatch (label diff masked)");
            return false;
        }
        if (!sameLabelSet((*ea)->dst_label_ids, (*eb)->dst_label_ids)) {
            if (diff.a != nullptr)
                return false; // only one label difference is supported
            diff.a = ea->get();
            diff.b = eb->get();
            diff.a_labels = (*ea)->dst_label_ids;
            diff.b_labels = (*eb)->dst_label_ids;
        }
    } else if (!equalBoundLogicalOperator(a, b)) {
        debug("payload mismatch at op#" + std::to_string(a.index()));
        return false;
    }

    auto ca = childRefs(a);
    auto cb = childRefs(b);
    if (ca.size() != cb.size()) {
        debug("child count mismatch at op#" + std::to_string(a.index()));
        return false;
    }
    for (size_t i = 0; i < ca.size(); ++i) {
        if (!comparePatternTrees(*ca[i], *cb[i], diff))
            return false;
    }
    return true;
}

// ============================================================
// Branch construction
// ============================================================

std::optional<binder::BoundExpression> labelPredicate(const std::vector<LabelId>& labels, const std::string& var,
                                                      SlotId slot, const catalog::Catalog& catalog,
                                                      const function::FunctionDef* labels_fn) {
    binder::BoundExpression predicate;
    bool first = true;
    std::vector<LabelId> unique = labels;
    std::sort(unique.begin(), unique.end());
    unique.erase(std::unique(unique.begin(), unique.end()), unique.end());
    for (LabelId lid : unique) {
        const auto* def = catalog.lookupLabel(lid);
        if (def == nullptr)
            return std::nullopt;
        auto call = std::make_unique<binder::BoundFunctionCall>();
        call->func_def = labels_fn;
        call->args.push_back(binder::BoundExpression(binder::BoundColumnRef(0, BoundType::Vertex(), var, slot)));
        call->return_type = BoundType::List(BoundType::String());

        auto in = std::make_unique<binder::BoundBinaryOp>();
        in->op = cypher::BinaryOperator::IN;
        in->left = binder::BoundExpression(binder::BoundLiteral(def->name));
        in->right = binder::BoundExpression(std::move(call));
        in->result_type = BoundType::Bool();
        binder::BoundExpression check(std::move(in));
        if (first) {
            predicate = std::move(check);
            first = false;
        } else {
            auto and_op = std::make_unique<binder::BoundBinaryOp>();
            and_op->op = cypher::BinaryOperator::AND;
            and_op->left = std::move(predicate);
            and_op->right = std::move(check);
            and_op->result_type = BoundType::Bool();
            predicate = binder::BoundExpression(std::move(and_op));
        }
    }
    return predicate;
}

/// Re-root one side's per-row collect on a correlated source that replays the
/// anchor rows, adding the branch label filter:
///
///   Aggregate(collect by batch) -> Project(weight, batch) -> [Filter ->] CorrelatedSource
///
std::optional<BoundLogicalOperator> buildBranch(Side& side, const std::vector<LabelId>& labels,
                                                const std::string& target_var, SlotId target_slot,
                                                const catalog::Catalog& catalog,
                                                const function::FunctionDef* labels_fn) {
    BoundLogicalOperator collect_tree = std::move(side.inner->right);
    auto* collect = std::get_if<std::unique_ptr<BoundAggregateOp>>(&collect_tree);
    if (!collect || !*collect)
        return std::nullopt;

    BoundLogicalOperator project_tree = std::move((*collect)->child);
    auto* project = std::get_if<std::unique_ptr<BoundProjectOp>>(&project_tree);
    if (!project || !*project)
        return std::nullopt;

    BoundLogicalOperator leaf = BoundLogicalOperator(binder::BoundCorrelatedSourceOp{});
    if (!labels.empty()) {
        auto predicate = labelPredicate(labels, target_var, target_slot, catalog, labels_fn);
        if (!predicate)
            return std::nullopt;
        auto filter = std::make_unique<BoundFilterOp>();
        filter->predicate = std::move(*predicate);
        filter->child = std::move(leaf);
        leaf = BoundLogicalOperator(std::move(filter));
    }
    (*project)->child = std::move(leaf);
    (*collect)->child = std::move(project_tree);
    return collect_tree;
}

} // namespace

// ============================================================
// Rule
// ============================================================

PatternNode PatternComprehensionSharedPrefixRule::pattern() const {
    // Outer Apply whose left group carries the sibling Apply.
    return {OptNodeType::PatternComprehensionApply, {{OptNodeType::PatternComprehensionApply, {{}, {}}}, {}}};
}

bool PatternComprehensionSharedPrefixRule::condition(GroupExpr& expr, Memo& /*memo*/) const {
    // Same-binary interleaved A/B switch (diagnostics only; unset = candidate
    // enabled and chosen by CBO like every other alternative).
    static const bool disabled = std::getenv(config::kEnvSharedPrefixOff) != nullptr;
    if (disabled)
        return false;
    // Cheap shape gate only; substitute() does the full structural validation
    // on a materialized copy, so a false positive here never mutates the memo.
    const auto* outer = std::get_if<std::unique_ptr<BoundPatternComprehensionApplyOp>>(&expr.op);
    if (outer == nullptr || !*outer || (*outer)->existence_only || (*outer)->size_only_output)
        return false;
    return expr.child_groups.size() >= 2;
}

std::vector<std::unique_ptr<GroupExpr>> PatternComprehensionSharedPrefixRule::substitute(GroupExpr& expr,
                                                                                         Memo& memo) const {
    if (registry_ == nullptr) {
        bail("no function registry (labels() unavailable)");
        return {};
    }
    const catalog::Catalog* catalog = memo.getCatalog();
    if (catalog == nullptr) {
        bail("no catalog");
        return {};
    }
    if (expr.child_groups.size() < 2) {
        bail("outer apply has fewer than 2 child groups");
        return {};
    }

    // The sibling comprehension must be the group's original expression: rules
    // fire per group and a rewritten alternative would make the two sides
    // asymmetric.
    Group& sibling_group = memo.getGroup(expr.child_groups[0]);
    if (sibling_group.logical_exprs.empty()) {
        bail("empty sibling group");
        return {};
    }
    GroupExpr& sibling_expr = memo.getExpr(sibling_group.logical_exprs.front());
    if (!std::holds_alternative<std::unique_ptr<BoundPatternComprehensionApplyOp>>(sibling_expr.op)) {
        bail("sibling group is not a comprehension apply");
        return {};
    }
    if (sibling_expr.child_groups.empty()) {
        bail("sibling apply has no child groups");
        return {};
    }

    BoundLogicalOperator top = materializeExpr(expr, memo);
    BoundLogicalOperator sibling = materializeExpr(sibling_expr, memo);

    Side side0; // canonical (outer)
    Side side1; // sibling
    if (!describeSide(top, side0)) {
        bail("outer side is not a supported comprehension shape");
        return {};
    }
    if (!describeSide(sibling, side1)) {
        bail("sibling side is not a supported comprehension shape");
        return {};
    }

    // ---- Outer envelopes must agree -------------------------------------
    if (side0.outer->correlation != side1.outer->correlation) {
        bail("outer correlations differ");
        return {};
    }
    if (side0.outer->batch_enabled != side1.outer->batch_enabled || side0.outer->batch_var != side1.outer->batch_var ||
        side0.outer->batch_slot_id != side1.outer->batch_slot_id) {
        bail("outer batching differs");
        return {};
    }
    if (!side0.inner->batch_enabled || side0.inner->batch_enabled != side1.inner->batch_enabled) {
        bail("inner batching differs or is off");
        return {};
    }

    // ---- Rename the sibling onto the canonical identities -----------------
    NameMap map;
    if (!collectNamePairs(*side0.pattern, *side1.pattern, map)) {
        bail("name pairing failed");
        return {};
    }
    // Some binder fields do not carry their SlotId (Expand src/edge, the
    // LabelScan output), so pair the remaining slots by binding name. Both
    // comprehensions bind the same names inside their own copies of the same
    // pattern, so the pairing is unambiguous here.
    {
        std::unordered_map<std::string, SlotId> names0;
        std::unordered_map<std::string, SlotId> names1;
        collectNameSlots(*side0.pattern, names0);
        collectNameSlots(*side1.pattern, names1);
        for (const auto& [name1, slot1] : names1) {
            // Alias through the name pairing first: generated edge names differ
            // between comprehensions (__anon_edge_1 vs __anon_edge_10), so a raw
            // name lookup would miss exactly the refs the Expand fields left
            // without a SlotId.
            std::string name0 = name1;
            auto nit = map.names.find(name1);
            if (nit != map.names.end())
                name0 = nit->second;
            auto it = names0.find(name0);
            if (it != names0.end() && it->second != slot1)
                map.slots[slot1] = it->second;
        }
    }
    // The batch key is allocated per comprehension and only appears in the
    // Project/Aggregate expressions, so it is not paired by the operator walk.
    if (side1.inner->batch_var != side0.inner->batch_var)
        map.names[side1.inner->batch_var] = side0.inner->batch_var;
    if (side1.inner->batch_slot_id != side0.inner->batch_slot_id)
        map.slots[side1.inner->batch_slot_id] = side0.inner->batch_slot_id;
    collectSlotColumns(*side0.pattern, map.slot_columns);
    {
        std::unordered_map<SlotId, uint32_t> scope0;
        std::unordered_map<SlotId, uint32_t> scope1;
        collectSlotScopes(*side0.pattern, scope0);
        collectSlotScopes(*side1.pattern, scope1);
        for (const auto& [slot_other, slot_canon] : map.slots) {
            auto it1 = scope1.find(slot_other);
            auto it0 = scope0.find(slot_canon);
            if (it1 != scope1.end() && it0 != scope0.end() && it1->second != it0->second)
                map.scopes[it1->second] = it0->second;
        }
        for (const auto& [slot, scope_other] : scope1) {
            auto it0 = scope0.find(slot);
            if (it0 != scope0.end() && it0->second != scope_other)
                map.scopes[scope_other] = it0->second;
        }
    }
    // Rename only the sibling comprehension's own sub-plans. The outer
    // envelope (outer Apply / aggregate / base pipeline) belongs to a
    // different plan level and its names are already canonical. Column indices
    // are operator-local; `slot_columns` (collected from the pattern) makes the
    // two sides' binder indices comparable. The hoist/property materialisation
    // columns are added after CBO (extraction), so the rule never sees them.
    renameSubtree(side1.inner->right, map);
    renameSubtree(side1.inner->left, map);
    renameCorrelation(side1.inner->correlation, map);
    side1.inner->batch_var = side0.inner->batch_var;
    side1.inner->batch_slot_id = side0.inner->batch_slot_id;

    // ---- The two sides must be the same plan except the label/weight ------
    if (!planTreesEqual(side0.inner->left, side1.inner->left)) {
        bail("per-row driving sub-plans differ");
        return {};
    }
    if (side0.inner->batch_var != side1.inner->batch_var || side0.inner->batch_slot_id != side1.inner->batch_slot_id) {
        bail("batch key differs after rename");
        return {};
    }
    // The inner correlation references the per-comprehension UNWIND variable,
    // so it can only be compared after the sibling was renamed; a mismatch here
    // means the two sub-plans do not consume the same driving rows.
    if (side0.inner->correlation != side1.inner->correlation) {
        bail("inner correlation differs after rename");
        return {};
    }

    // Inner collect: identical payloads (group key + collect argument + names).
    {
        auto c0 = cloneBoundLogicalOperator(side0.inner->right);
        auto c1 = cloneBoundLogicalOperator(side1.inner->right);
        if (!equalBoundLogicalOperator(c0, c1)) {
            bail("inner aggregates differ");
            return {};
        }
    }

    // Project: item 1 (batch key) identical, item 0 both constant weights.
    {
        const auto& i0 = side0.project->items[0];
        const auto& i1 = side1.project->items[0];
        if (i0.alias != i1.alias || !(i0.result_type == i1.result_type)) {
            bail("weight projection alias/type differs");
            return {};
        }
        if (!equalBoundExpression(side0.project->items[1].expr, side1.project->items[1].expr) ||
            side0.project->items[1].alias != side1.project->items[1].alias ||
            side0.project->items[1].slot != side1.project->items[1].slot) {
            bail("batch projection differs");
            return {};
        }
    }

    // Pattern trees: identical except at most one Expand destination-label set.
    LabelDiff diff;
    if (!comparePatternTrees(*side0.pattern, *side1.pattern, diff)) {
        bail("pattern trees differ beyond one destination-label set");
        return {};
    }
    if (diff.a == nullptr) {
        bail("no destination-label difference");
        return {};
    }
    if (diff.a->dst_variable.empty() || diff.a->dst_slot_id == binder::INVALID_SLOT_ID ||
        diff.a->dst_variable != diff.b->dst_variable || diff.a->dst_slot_id != diff.b->dst_slot_id) {
        bail("label difference is not on one shared destination variable");
        return {};
    }

    const function::FunctionDef* labels_fn = registry_->lookup("labels", {BoundType::Vertex()});
    if (labels_fn == nullptr) {
        bail("labels(Vertex) is not registered");
        return {};
    }

    // ---- Build the replacement -------------------------------------------
    // Fork left = the canonical per-row driving sub-plan (UNWIND).
    BoundLogicalOperator fork_left = std::move(side0.inner->left);
    // Anchor = the shared pattern tree with the destination-label restriction
    // removed. The Expand filter is AND-semantics, so writing the label union
    // would demand both labels; each branch narrows with its own exact set.
    BoundLogicalOperator anchor = std::move(*side0.pattern);
    diff.a->dst_label_ids.clear();

    auto branch1 = buildBranch(side1, diff.b_labels, diff.a->dst_variable, diff.a->dst_slot_id, *catalog, labels_fn);
    if (!branch1) {
        bail("cannot build sibling branch label filter");
        return {};
    }
    auto branch0 = buildBranch(side0, diff.a_labels, diff.a->dst_variable, diff.a->dst_slot_id, *catalog, labels_fn);
    if (!branch0) {
        bail("cannot build canonical branch label filter");
        return {};
    }

    // Fork group: left, anchor, then one branch each (fork descriptor order).
    std::vector<GroupId> fork_children;
    fork_children.push_back(memo.copyIn(fork_left));
    fork_children.push_back(memo.copyIn(anchor));
    std::vector<BoundLogicalOperator> branches;
    branches.push_back(std::move(*branch1));
    branches.push_back(std::move(*branch0));

    auto fork_op = std::make_unique<BoundPatternComprehensionForkOp>();
    // left/anchor/branches are restored from the group's child_groups.
    fork_op->branches.resize(branches.size());
    fork_op->correlation = side0.inner->correlation;
    fork_op->outputs.push_back(side1.inner->outputs[0]);
    fork_op->outputs.push_back(side0.inner->outputs[0]);
    fork_op->batch_enabled = side0.inner->batch_enabled;
    fork_op->batch_slot_id = side0.inner->batch_slot_id;
    fork_op->batch_var = side0.inner->batch_var;
    for (auto& branch : branches)
        fork_children.push_back(memo.copyIn(branch));

    GroupId fork_gid = memo.createGroupWithExpr(BoundLogicalOperator(std::move(fork_op)), fork_children)->group_id;

    // Merged outer collect: one aggregate item per branch, in output order
    // [sibling (weight 1), canonical (weight 2)] so the merged Apply's outputs
    // keep the original column order.
    auto merged_collect = std::make_unique<BoundAggregateOp>();
    merged_collect->aggregates.push_back(std::move(side1.outer_collect->aggregates[0]));
    merged_collect->aggregates.push_back(std::move(side0.outer_collect->aggregates[0]));
    merged_collect->output_names.push_back(side1.outer_collect->output_names[0]);
    merged_collect->output_names.push_back(side0.outer_collect->output_names[0]);
    GroupId collect_gid =
        memo.createGroupWithExpr(BoundLogicalOperator(std::move(merged_collect)), {fork_gid})->group_id;

    // Replacement for the outer Apply group: one Apply whose right is the
    // merged collect. Its left is the sibling Apply's left child group.
    auto merged_apply = std::make_unique<BoundPatternComprehensionApplyOp>();
    merged_apply->correlation = side1.outer->correlation;
    merged_apply->outputs.push_back(side1.outer->outputs[0]);
    merged_apply->outputs.push_back(side0.outer->outputs[0]);
    merged_apply->batch_enabled = side1.outer->batch_enabled;
    merged_apply->batch_slot_id = side1.outer->batch_slot_id;
    merged_apply->batch_var = side1.outer->batch_var;

    std::vector<GroupId> apply_children;
    apply_children.push_back(sibling_expr.child_groups[0]);
    apply_children.push_back(collect_gid);

    debug("produced fork candidate: anchor label sets [" + std::to_string(diff.a_labels.size()) + "] and [" +
          std::to_string(diff.b_labels.size()) + "], branches=" + std::to_string(branches.size()));

    std::vector<std::unique_ptr<GroupExpr>> result;
    result.push_back(std::make_unique<GroupExpr>(
        INVALID_EXPR_ID, expr.group_id, BoundLogicalOperator(std::move(merged_apply)), std::move(apply_children)));
    return result;
}

} // namespace optimizer
} // namespace eugraph
