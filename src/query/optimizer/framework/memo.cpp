#include "query/optimizer/framework/memo.hpp"

#include <algorithm>
#include <cstdlib>
#include <spdlog/spdlog.h>
#include <unordered_set>

#include "query/catalog/catalog.hpp"
#include "query/optimizer/analysis/order_analysis.hpp"
#include "query/optimizer/analysis/physical_properties.hpp"
#include "query/optimizer/analysis/requirement_collector.hpp"
#include "query/optimizer/framework/operator_eq.hpp"
#include "query/optimizer/framework/operator_hash.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/bound_logical_plan.hpp"
#include "query/planner/logical_plan/operator/bound_binary_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_foreach_op.hpp"
#include "query/planner/logical_plan/operator/bound_index_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_left_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_fork_op.hpp"
#include "query/planner/logical_plan/operator/bound_semi_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_sort_op.hpp"
#include "query/planner/logical_plan/operator/bound_unwind_op.hpp"
#include "query/planner/logical_plan/operator/bound_varlen_expand_op.hpp"

namespace eugraph {
namespace optimizer {

namespace {

bool isEnricherTag(PhysicalOpTag tag) {
    return tag == PhysicalOpTag::VertexEnrich || tag == PhysicalOpTag::EdgeEnrich || tag == PhysicalOpTag::PathEnrich ||
           tag == PhysicalOpTag::VertexPropertyExtract || tag == PhysicalOpTag::EdgePropertyExtract ||
           tag == PhysicalOpTag::PathPropertyExtract;
}

/// Index cursor order: key = sortable(indexed values...) + entity_id. The
/// vertex index metadata keeps accessor names rather than prop_ids; resolve
/// them through the label so callers get a stable property-id order.
bool indexableOrderType(PropertyType type) {
    // The sortable index encoding only orders these faithfully; temporal and
    // array values fall back to a single 0xFE tag and cannot provide order.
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
        order.reserve(scan.index_prop_ids.size());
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
        order.reserve(index.accessors.empty() ? index.prop_ids.size() : index.accessors.size());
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

std::vector<OrderKey> indexProvidedOrder(const binder::BoundLabelScanOp& scan, const catalog::Catalog* catalog) {
    if (!scan.index_scan || scan.index_scan_values || scan.index_prefix || scan.label_ids.size() != 1)
        return {};
    const auto props = indexOrderProps(scan, catalog);
    if (scan.slot_id == binder::INVALID_SLOT_ID)
        return {};
    // Leading equality components are constant for the whole scan; the order
    // that can satisfy ORDER BY starts at the first non-equality component.
    const size_t start = std::min<size_t>(scan.index_eq_values.size(), props.size());
    if (start >= props.size())
        return {};
    std::vector<OrderKey> order;
    order.reserve(props.size() - start);
    for (size_t i = start; i < props.size(); ++i)
        order.push_back(OrderKey{scan.slot_id, scan.label_ids[0], props[i], true});
    return order;
}

/// Sort keys are bound as property refs; weak access (n.name) can have several
/// label candidates. Use the child's provided order to pick the candidate that
/// belongs to the scan actually chosen for that position.
std::vector<OrderKey> sortRequiredOrder(const binder::BoundSortOp& sort, const std::vector<OrderKey>& child_order) {
    std::vector<OrderKey> order;
    order.reserve(sort.items.size());
    for (size_t i = 0; i < sort.items.size(); ++i) {
        const auto* prop = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&sort.items[i].expr);
        if (prop == nullptr || !*prop)
            return {};
        const auto* object = std::get_if<binder::BoundColumnRef>(&(*prop)->object);
        if (object == nullptr || object->slot_id == binder::INVALID_SLOT_ID)
            return {};
        const binder::BoundPropertyRef::ResolvedProperty* chosen = nullptr;
        if (i < child_order.size() && child_order[i].slot_id == object->slot_id) {
            for (const auto& candidate : (*prop)->candidates) {
                if (candidate.label_id == child_order[i].label_id && candidate.prop_id == child_order[i].prop_id) {
                    chosen = &candidate;
                    break;
                }
            }
        } else if ((*prop)->candidates.size() == 1) {
            chosen = &(*prop)->candidates[0];
        }
        if (chosen == nullptr)
            return {};
        order.push_back(OrderKey{object->slot_id, chosen->label_id, chosen->prop_id,
                                 sort.items[i].direction == cypher::OrderBy::Direction::ASC});
    }
    return order;
}

std::vector<OrderKey> chosenProvidedOrder(const ChosenPlan& plan, const catalog::Catalog* catalog) {
    switch (plan.tag) {
    case PhysicalOpTag::IndexScan: {
        const auto* scan = std::get_if<binder::BoundLabelScanOp>(&plan.op);
        return scan != nullptr ? indexProvidedOrder(*scan, catalog) : std::vector<OrderKey>{};
    }
    case PhysicalOpTag::Sort:
        // Derived inline from the chosen child order; see extractChosen.
        return {};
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
        return plan.children.size() == 1 ? plan.children[0]->provided_order : std::vector<OrderKey>{};
    default:
        return {};
    }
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
// Helper: setChild — rebuild child reference in a BoundLogicalOperator
// ============================================================
void setChild(binder::BoundLogicalOperator& op, binder::BoundLogicalOperator child) {
    std::visit(
        [&child](auto& val) {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, binder::BoundSingletonOp> ||
                          std::is_same_v<T, binder::BoundCorrelatedSourceOp> ||
                          std::is_same_v<T, binder::BoundScanOp> || std::is_same_v<T, binder::BoundLabelScanOp> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeOp>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundCallOp>>) {
                // Leaf operators — no child field
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSemiJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionForkOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundUnionOp>>) {
                // Binary/multi-input operators carry their inputs in their own
                // fields (or several of them); a single `child` cannot be
                // attached here.
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeJoinOp>>) {
                if (val)
                    val->anchor = std::move(child);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexJoinOp>>) {
                if (val)
                    val->left = std::move(child);
            } else {
                // All non-leaf operators are wrapped in unique_ptr
                // BoundCreateNodeOp has optional<BoundLogicalOperator> child,
                // which is assignable from BoundLogicalOperator
                if (!val) {
                    // Defensive: null unique_ptr in variant (moved-from or shared group)
                    return;
                }
                val->child = std::move(child);
            }
        },
        op);
}

int getChildCount(const binder::BoundLogicalOperator& op) {
    return std::visit(
        [](const auto& val) -> int {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, binder::BoundSingletonOp> ||
                          std::is_same_v<T, binder::BoundCorrelatedSourceOp> ||
                          std::is_same_v<T, binder::BoundScanOp> || std::is_same_v<T, binder::BoundLabelScanOp> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundCallOp>>) {
                return 0;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSemiJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundUnionOp>>) {
                return 2; // two inputs: FOREACH's (input row, body sub-plan)
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeJoinOp>>) {
                // anchor group + probe group (the probe is a logical leaf that
                // gets its own group so rules can refine it independently).
                return val ? static_cast<int>(binder::BoundIndexProbeJoinOp::kChildCount) : 0;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionForkOp>>) {
                // left + anchor + one group per branch.
                return val ? static_cast<int>(
                                 binder::BoundPatternComprehensionForkOp::childCountFor(val->branchCount()))
                           : 0;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                return (val && val->child.has_value()) ? 1 : 0;
            } else {
                return val ? 1 : 0;
            }
        },
        op);
}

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
    // FNV-1a style hash combining op type, op content, and child group IDs.
    uint64_t h = hashBoundLogicalOperator(op);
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
    // Recursively insert children first (bottom-up)
    std::vector<GroupId> child_groups;
    int n_children = getChildCount(op);
    if (std::holds_alternative<std::unique_ptr<binder::BoundPatternComprehensionForkOp>>(op)) {
        // N-ary operator: left + anchor + one branch per group. Each field is
        // moved into its own group and replaced by a leaf placeholder so the
        // memo payload only carries the operator's own descriptor.
        auto& fork = std::get<std::unique_ptr<binder::BoundPatternComprehensionForkOp>>(op);
        if (fork) {
            auto take = [&](binder::BoundLogicalOperator& field) {
                auto child = std::make_unique<binder::BoundLogicalOperator>(std::move(field));
                field = binder::BoundScanOp{};
                child_groups.push_back(copyIn(*child));
            };
            take(fork->left);
            take(fork->anchor);
            for (auto& branch : fork->branches) {
                auto child = std::make_unique<binder::BoundLogicalOperator>(std::move(branch));
                branch = binder::BoundScanOp{};
                child_groups.push_back(copyIn(*child));
            }
        }
    } else if (n_children == 1) {
        // 子节点在**堆**上持有：Create4 "Many CREATE clauses" 会产生 100+ 层的
        // 单子链；若每层递归都在栈上放完整 BoundLogicalOperator 变体，ASan 放大
        // 栈帧后会 SEGV（栈溢出）。堆持有把每帧缩到指针大小，语义不变。
        auto child = std::make_unique<binder::BoundLogicalOperator>(std::visit(
            [](auto& val) -> binder::BoundLogicalOperator {
                using T = std::decay_t<decltype(val)>;
                if constexpr (std::is_same_v<T, binder::BoundSingletonOp> ||
                              std::is_same_v<T, binder::BoundCorrelatedSourceOp> ||
                              std::is_same_v<T, binder::BoundScanOp> || std::is_same_v<T, binder::BoundLabelScanOp> ||
                              std::is_same_v<T, std::unique_ptr<binder::BoundCallOp>>) {
                    return binder::BoundScanOp{};
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>> ||
                                     std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>> ||
                                     std::is_same_v<T, std::unique_ptr<binder::BoundSemiJoinOp>> ||
                                     std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>> ||
                                     std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionForkOp>> ||
                                     std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>> ||
                                     std::is_same_v<T, std::unique_ptr<binder::BoundUnionOp>> ||
                                     std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeJoinOp>>) {
                    // Two/multi-input operators: handled by the arity-2 branch
                    // below, never by the single-child extraction.
                    return binder::BoundScanOp{};
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                    auto c = std::move(val->child.value());
                    val->child = std::nullopt;
                    return c;
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeOp>>) {
                    // Probe is a leaf descriptor: its group is created explicitly
                    // by the ProbeJoin 2-child path below.
                    return binder::BoundScanOp{};
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexJoinOp>>) {
                    auto c = std::move(val->left);
                    val->left = binder::BoundScanOp{};
                    return c;
                } else {
                    if (!val)
                        return binder::BoundScanOp{};
                    auto c = std::move(val->child);
                    val->child = binder::BoundScanOp{};
                    return c;
                }
            },
            op));
        child_groups.push_back(copyIn(*child));
    } else if (n_children == 2) {
        if (std::holds_alternative<std::unique_ptr<binder::BoundBinaryJoinOp>>(op)) {
            auto& join = std::get<std::unique_ptr<binder::BoundBinaryJoinOp>>(op);
            auto left = std::make_unique<binder::BoundLogicalOperator>(std::move(join->left));
            join->left = binder::BoundScanOp{};
            child_groups.push_back(copyIn(*left));
            auto right = std::make_unique<binder::BoundLogicalOperator>(std::move(join->right));
            join->right = binder::BoundScanOp{};
            child_groups.push_back(copyIn(*right));
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundSemiJoinOp>>(op)) {
            auto& sj = std::get<std::unique_ptr<binder::BoundSemiJoinOp>>(op);
            auto left = std::make_unique<binder::BoundLogicalOperator>(std::move(sj->left));
            sj->left = binder::BoundScanOp{};
            child_groups.push_back(copyIn(*left));
            auto right = std::make_unique<binder::BoundLogicalOperator>(std::move(sj->right));
            sj->right = binder::BoundScanOp{};
            child_groups.push_back(copyIn(*right));
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundLeftJoinOp>>(op)) {
            auto& lj = std::get<std::unique_ptr<binder::BoundLeftJoinOp>>(op);
            auto left = std::make_unique<binder::BoundLogicalOperator>(std::move(lj->left));
            lj->left = binder::BoundScanOp{};
            child_groups.push_back(copyIn(*left));
            auto right = std::make_unique<binder::BoundLogicalOperator>(std::move(lj->right));
            lj->right = binder::BoundScanOp{};
            child_groups.push_back(copyIn(*right));
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(op)) {
            auto& pc = std::get<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(op);
            auto left = std::make_unique<binder::BoundLogicalOperator>(std::move(pc->left));
            pc->left = binder::BoundScanOp{};
            child_groups.push_back(copyIn(*left));
            auto right = std::make_unique<binder::BoundLogicalOperator>(std::move(pc->right));
            pc->right = binder::BoundScanOp{};
            child_groups.push_back(copyIn(*right));
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundForeachOp>>(op)) {
            // Two inputs: the row source, and the body sub-plan (which is opaque
            // to the rewriter but must still be carried through the memo, so it is
            // canonicalised as a child group like any binary operator's input).
            auto& fe = std::get<std::unique_ptr<binder::BoundForeachOp>>(op);
            auto child = std::make_unique<binder::BoundLogicalOperator>(std::move(fe->child));
            fe->child = binder::BoundScanOp{};
            child_groups.push_back(copyIn(*child));
            auto body = std::make_unique<binder::BoundLogicalOperator>(std::move(fe->body));
            fe->body = binder::BoundScanOp{};
            child_groups.push_back(copyIn(*body));
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundUnionOp>>(op)) {
            auto& uo = std::get<std::unique_ptr<binder::BoundUnionOp>>(op);
            auto left = std::make_unique<binder::BoundLogicalOperator>(std::move(uo->left));
            uo->left = binder::BoundScanOp{};
            child_groups.push_back(copyIn(*left));
            auto right = std::make_unique<binder::BoundLogicalOperator>(std::move(uo->right));
            uo->right = binder::BoundScanOp{};
            child_groups.push_back(copyIn(*right));
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundIndexProbeJoinOp>>(op)) {
            // child 0 = anchor subtree (already containing the complete left
            // pipeline), child 1 = probe leaf in its own group. Both groups are
            // real memo children so groups are never re-derived from the
            // ProbeJoin's inline fields.
            auto& pj = std::get<std::unique_ptr<binder::BoundIndexProbeJoinOp>>(op);
            auto anchor = std::make_unique<binder::BoundLogicalOperator>(std::move(pj->anchor));
            pj->anchor = binder::BoundScanOp{};
            child_groups.push_back(copyIn(*anchor));
            auto probe =
                std::make_unique<binder::BoundLogicalOperator>(std::make_unique<binder::BoundIndexProbeOp>(pj->probe));
            child_groups.push_back(copyIn(*probe));
        }
    }

    // Content-aware dedup (Columbia SSP::FindDup + OP::operator==): if an
    // equivalent expression is already in the memo, reuse its group. The
    // hash narrows the bucket; equalBoundLogicalOperator confirms structural
    // equality before we merge. Distinct operators of the same variant
    // type (e.g. two BoundLabelScanOp with different label_ids) no longer
    // collide — they hash differently and compare unequal.
    if (auto* dup = findDuplicate(op, child_groups)) {
        return dup->group_id;
    }

    // No duplicate — create a new group
    GroupId gid = newGroupId();
    ExprId eid = newExprId();
    auto expr = std::make_unique<GroupExpr>(eid, gid, std::move(op), std::move(child_groups));
    // Phase B: walk the operator once at copyIn time to derive the
    // materialization requirements for this group. The walk is on a
    // *clone* — `op` is about to be moved into the GroupExpr and we
    // need a stable reference to collect from.
    {
        VarRequirements reqs = collectOpRequirements(expr->op, catalog_);
        groups_[gid]->setRequirements(std::move(reqs));
    }
    groups_[gid]->logical_exprs.push_back(eid);
    exprs_.push_back(std::move(expr));
    registerInHash(eid);
    return gid;
}

binder::BoundLogicalOperator Memo::copyOut(GroupId root_gid) {
    Group& group = getGroup(root_gid);
    // RBO: take the last (most recently added) logical expression. Access-path
    // candidates (IndexProbeJoin) are CBO-only alternatives: they are not part
    // of the RBO plan, and an unresolved probe has no executable lowering. A
    // write plan often has no CBO winner, so skipping them here is what keeps
    // the RBO fallback a valid plan.
    ExprId eid = group.logical_exprs.back();
    for (auto it = group.logical_exprs.rbegin(); it != group.logical_exprs.rend(); ++it) {
        // CBO-only alternatives are not part of the RBO plan: an unresolved
        // probe has no RBO lowering, and the shared-prefix fork must be a CBO
        // candidate so that "not chosen" leaves the binder plan untouched.
        const auto& candidate = getExpr(*it).op;
        if (std::holds_alternative<std::unique_ptr<binder::BoundIndexProbeJoinOp>>(candidate) ||
            std::holds_alternative<std::unique_ptr<binder::BoundPatternComprehensionForkOp>>(candidate))
            continue;
        eid = *it;
        break;
    }
    GroupExpr& expr = getExpr(eid);

    // Clone (not move) the operator out — copyOut may be invoked recursively on
    // the same group when a child group is referenced from multiple parents
    // (this is the norm once content-aware dedup is on, since Columbia-style
    // memoization canonicalizes shared subtrees into one group). Moving the
    // operator out would empty the variant for the second parent.
    binder::BoundLogicalOperator result = cloneBoundLogicalOperator(expr.op);

    // Recursively rebuild children
    if (std::holds_alternative<std::unique_ptr<binder::BoundPatternComprehensionForkOp>>(result) &&
        expr.child_groups.size() >= 2) {
        auto& fork = *std::get<std::unique_ptr<binder::BoundPatternComprehensionForkOp>>(result);
        fork.left = copyOut(expr.child_groups[0]);
        fork.anchor = copyOut(expr.child_groups[1]);
        fork.branches.resize(expr.child_groups.size() - 2);
        for (size_t i = 2; i < expr.child_groups.size(); ++i)
            fork.branches[i - 2] = copyOut(expr.child_groups[i]);
    } else if (expr.child_groups.size() == 1) {
        auto child = copyOut(expr.child_groups[0]);
        setChild(result, std::move(child));
    } else if (expr.child_groups.size() == 2) {
        if (std::holds_alternative<std::unique_ptr<binder::BoundBinaryJoinOp>>(result)) {
            auto& join = std::get<std::unique_ptr<binder::BoundBinaryJoinOp>>(result);
            join->left = copyOut(expr.child_groups[0]);
            join->right = copyOut(expr.child_groups[1]);
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundIndexProbeJoinOp>>(result)) {
            auto& pj = std::get<std::unique_ptr<binder::BoundIndexProbeJoinOp>>(result);
            pj->anchor = copyOut(expr.child_groups[binder::BoundIndexProbeJoinOp::kAnchorChild]);
            auto probe = copyOut(expr.child_groups[binder::BoundIndexProbeJoinOp::kProbeChild]);
            if (auto* p = std::get_if<std::unique_ptr<binder::BoundIndexProbeOp>>(&probe); p && *p)
                pj->probe = **p;
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundSemiJoinOp>>(result)) {
            auto& sj = std::get<std::unique_ptr<binder::BoundSemiJoinOp>>(result);
            sj->left = copyOut(expr.child_groups[0]);
            sj->right = copyOut(expr.child_groups[1]);
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundLeftJoinOp>>(result)) {
            auto& lj = std::get<std::unique_ptr<binder::BoundLeftJoinOp>>(result);
            lj->left = copyOut(expr.child_groups[0]);
            lj->right = copyOut(expr.child_groups[1]);
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundUnionOp>>(result)) {
            auto& uo = std::get<std::unique_ptr<binder::BoundUnionOp>>(result);
            uo->left = copyOut(expr.child_groups[0]);
            uo->right = copyOut(expr.child_groups[1]);
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(result)) {
            auto& pc = std::get<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(result);
            pc->left = copyOut(expr.child_groups[0]);
            pc->right = copyOut(expr.child_groups[1]);
        } else if (std::holds_alternative<std::unique_ptr<binder::BoundForeachOp>>(result)) {
            auto& fe = std::get<std::unique_ptr<binder::BoundForeachOp>>(result);
            fe->child = copyOut(expr.child_groups[0]);
            fe->body = copyOut(expr.child_groups[1]);
        }
    }

    return result;
}

binder::BoundLogicalOperator Memo::copyOut(GroupId root_gid, const PhysProp& prop) {
    Group& group = getGroup(root_gid);

    // Winner circles are keyed by the exact required property (Columbia
    // GROUP::GetWinner). A candidate with a stronger provided property is
    // registered under the required property after validation, so no
    // satisfying scan is needed here.
    Winner* winner = group.getWinner(prop);
    if (winner && winner->done() && winner->plan() != INVALID_EXPR_ID) {
        GroupExpr& expr = getExpr(winner->plan());
        // For physical expressions, use the cloned source operator;
        // for logical expressions, use the operator directly.
        binder::BoundLogicalOperator result =
            expr.isPhysical() ? cloneBoundLogicalOperator(expr.physOp().source) : cloneBoundLogicalOperator(expr.op);

        // copyOut feeds the planBound RBO fallback path, which re-derives all
        // materialization requirements itself. Keep child recursion at
        // "any" here; extracting the CBO winner chain with per-input
        // properties is extractChosen's responsibility.
        if (std::holds_alternative<std::unique_ptr<binder::BoundPatternComprehensionForkOp>>(result) &&
            expr.child_groups.size() >= 2) {
            auto& fork = *std::get<std::unique_ptr<binder::BoundPatternComprehensionForkOp>>(result);
            fork.left = copyOut(expr.child_groups[0], PhysProp{});
            fork.anchor = copyOut(expr.child_groups[1], PhysProp{});
            fork.branches.resize(expr.child_groups.size() - 2);
            for (size_t i = 2; i < expr.child_groups.size(); ++i)
                fork.branches[i - 2] = copyOut(expr.child_groups[i], PhysProp{});
        } else if (expr.child_groups.size() == 1) {
            auto child = copyOut(expr.child_groups[0], PhysProp{});
            setChild(result, std::move(child));
        } else if (expr.child_groups.size() == 2) {
            if (std::holds_alternative<std::unique_ptr<binder::BoundBinaryJoinOp>>(result)) {
                auto& join = std::get<std::unique_ptr<binder::BoundBinaryJoinOp>>(result);
                join->left = copyOut(expr.child_groups[0], PhysProp{});
                join->right = copyOut(expr.child_groups[1], PhysProp{});
            } else if (std::holds_alternative<std::unique_ptr<binder::BoundIndexProbeJoinOp>>(result)) {
                auto& pj = std::get<std::unique_ptr<binder::BoundIndexProbeJoinOp>>(result);
                pj->anchor = copyOut(expr.child_groups[binder::BoundIndexProbeJoinOp::kAnchorChild], PhysProp{});
                auto probe = copyOut(expr.child_groups[binder::BoundIndexProbeJoinOp::kProbeChild], PhysProp{});
                if (auto* p = std::get_if<std::unique_ptr<binder::BoundIndexProbeOp>>(&probe); p && *p)
                    pj->probe = **p;
            } else if (std::holds_alternative<std::unique_ptr<binder::BoundSemiJoinOp>>(result)) {
                auto& sj = std::get<std::unique_ptr<binder::BoundSemiJoinOp>>(result);
                sj->left = copyOut(expr.child_groups[0], PhysProp{});
                sj->right = copyOut(expr.child_groups[1], PhysProp{});
            } else if (std::holds_alternative<std::unique_ptr<binder::BoundLeftJoinOp>>(result)) {
                auto& lj = std::get<std::unique_ptr<binder::BoundLeftJoinOp>>(result);
                lj->left = copyOut(expr.child_groups[0], PhysProp{});
                lj->right = copyOut(expr.child_groups[1], PhysProp{});
            } else if (std::holds_alternative<std::unique_ptr<binder::BoundUnionOp>>(result)) {
                auto& uo = std::get<std::unique_ptr<binder::BoundUnionOp>>(result);
                uo->left = copyOut(expr.child_groups[0], PhysProp{});
                uo->right = copyOut(expr.child_groups[1], PhysProp{});
            } else if (std::holds_alternative<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(result)) {
                auto& pc = std::get<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(result);
                pc->left = copyOut(expr.child_groups[0], PhysProp{});
                pc->right = copyOut(expr.child_groups[1], PhysProp{});
            } else if (std::holds_alternative<std::unique_ptr<binder::BoundForeachOp>>(result)) {
                auto& fe = std::get<std::unique_ptr<binder::BoundForeachOp>>(result);
                fe->child = copyOut(expr.child_groups[0], PhysProp{});
                fe->body = copyOut(expr.child_groups[1], PhysProp{});
            }
        }
        return result;
    }

    // Fallback: RBO extraction (last logical expression)
    return copyOut(root_gid);
}

void Memo::finalizeWinners() {
    // The task cascade normally publishes a winner when the group closes. A
    // transformation rule that expands the ROOT group during the optimization
    // pass sets `changed`, the closing cascade clears it, and then nothing
    // re-enters O_GROUP for the root: candidates that cannot provide the
    // context's required property (registered under their "provided" PhysProp,
    // see O_INPUTS) would stay invisible to extractChosen. Every winner with a
    // valid plan was registered only after its inputs were costed, so
    // publishing them once the queue has drained is safe.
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
    plan->op = cloneBoundLogicalOperator(expr.physOp().source);
    plan->enrich_variable = expr.physOp().enrich_variable;
    plan->enrich_output = expr.physOp().output_mat;

    for (size_t i = 0; i < expr.child_groups.size(); ++i) {
        GroupId child_gid = expr.child_groups[i];
        // Compute the property required of this child: union of the
        // operator's per-input declaration and what the parent context
        // demands transitively. Must mirror OInputsTask::inputRequiredProp.
        VarRequirements child_mat;
        const LogProp& child_lp = getGroup(child_gid).getLogProp(*this, catalog_);
        if (i < expr.physOp().required_input_mat.size())
            mergeOnlyVariablesProducedBy(child_mat, expr.physOp().required_input_mat[i], child_lp);
        mergeOnlyVariablesProducedBy(child_mat, prop.materializations(), child_lp);
        // Enricher enforcers themselves contribute their output to the
        // transitively-required materializations for their (recursive)
        // input — but Enrichers don't *require* materialization from
        // their input, they only upgrade it. So if this child is the
        // enricher's own group (recursive), require "any".
        if (child_gid == root_gid && expr.physOp().tag != PhysicalOpTag::VertexEnrich &&
            expr.physOp().tag != PhysicalOpTag::EdgeEnrich && expr.physOp().tag != PhysicalOpTag::PathEnrich &&
            expr.physOp().tag != PhysicalOpTag::VertexPropertyExtract &&
            expr.physOp().tag != PhysicalOpTag::EdgePropertyExtract &&
            expr.physOp().tag != PhysicalOpTag::PathPropertyExtract) {
            // Self-referential non-enforcer expr — unusual; leave as-is.
        }
        bool is_enricher = isEnricherTag(expr.physOp().tag);
        if (is_enricher) {
            // Enricher/Extract's input is topology form — require "any".
            child_mat.clear();
        }

        // Enrichers are inserted into the SAME group they wrap, so their
        // child_groups entry is a self-reference. Following that self-edge
        // through getSatisfyingWinner(any) can pick the enforcer again and
        // recurse forever. Instead, unwrap through the group's exact
        // any-property topology winner.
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
            // Materialisation is a lowering/extraction concern for ordered
            // inputs; the CBO winner may only exist for the order context.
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

    // Lowering-safe fallback: even when CBO selected the normal Sort
    // candidate (e.g. a weak property key it could not resolve at cost time),
    // the chosen child may already provide the exact order. Keep the Sort in
    // the logical tree but let lowering stream it.
    if (plan->tag == PhysicalOpTag::Sort && !plan->input_ordered && std::getenv("EUGRAPH_INDEX_ORDER_OFF") == nullptr &&
        !plan->children.empty()) {
        const auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&plan->op);
        if (sort != nullptr && *sort) {
            auto required = sortKeysOf(**sort, &plan->children[0]->provided_order, getSlotSemantics());
            plan->input_ordered = orderCoversResolved(plan->children[0]->provided_order, required, getSlotSemantics());
        }
    }

    return plan;
}

GroupExpr* Memo::findDuplicate(const binder::BoundLogicalOperator& op, const std::vector<GroupId>& child_groups) {
    uint64_t h = computeHash(op, child_groups);
    auto it = hash_table_.find(h);
    if (it == hash_table_.end())
        return nullptr;
    for (ExprId eid : it->second) {
        const GroupExpr& existing = getExpr(eid);
        if (existing.isPhysical())
            continue; // skip physical exprs when looking for logical dup
        if (existing.child_groups != child_groups)
            continue;
        if (!equalBoundLogicalOperator(existing.op, op))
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

    // Merge the larger group into the smaller one
    if (g1 > g2)
        std::swap(g1, g2);

    Group& to_group = getGroup(g1);
    Group& from_group = getGroup(g2);

    // Merging is only valid when neither side references the other: every
    // expression that references g2 is rewritten to g1, so a moved expression
    // referencing g1 (or a kept expression in g1 referencing g2) would become a
    // self-reference and make copyOut recurse forever. Content equality should
    // already prevent this; the guard keeps a future hash/eq gap from turning
    // into a crash.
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

    // The global hash index depends on child_groups. Unregister every
    // expression whose child reference is about to be rewritten, rewrite it,
    // then register it again under the new hash. Without this step
    // findDuplicate misses already-existing expressions after a merge.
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

    // Winner-circle entries are group state and must survive the merge.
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

    // Requirements are group-level metadata as well. If both sides have
    // requirements, union them conservatively.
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

    // State flags: the survivor is only fully explored/optimized when both
    // sides were; if either side is still in flight, the survivor is too.
    to_group.explored = to_group.explored && from_group.explored;
    to_group.optimized = to_group.optimized && from_group.optimized;
    to_group.exploring = to_group.exploring || from_group.exploring;
    to_group.optimizing = to_group.optimizing || from_group.optimizing;
    to_group.changed = to_group.changed || from_group.changed;

    // Invalidate LogProp on both groups — g1 gained new expressions,
    // g2's parents_ cascade handles groups that previously derived from g2.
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
    // Mark the group as changed (Columbia: Group->set_changed(true))
    getGroup(target_group).changed = true;
    // Invalidate cached LogProp (new expression may change cardinality/schema)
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
    // Intentionally NOT setting changed=true. The flag's contract is
    // "a new LOGICAL equivalence was added during this optimization
    // round, so O_GROUP should iterate again to apply transformation
    // rules to it." Physical exprs (impl rules, enforcer insertions)
    // don't expand the logical search space — they only physicalize
    // what's already there — so they must not trigger re-iteration.
    // Setting changed here previously caused an infinite loop: every
    // ImplXxx insertion flipped changed, ~OExprTask saw it and refused
    // to mark the group optimized, O_GROUP re-ran, the impl rule had
    // already fired (rule_mask) so no new work was pushed, but the
    // group was still optimizing=true → next O_GROUP fell through
    // without clearing, and the cycle repeated.
    return raw;
}

ExprId Memo::insertEnricherEnforcer(GroupId g, const VarRequirements& req_mat) {
    // No requirements → nothing to insert.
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

    // Materialize one combined enforcer for multi-variable requirements.
    // materializeChosen applies the whole enrich_output map to the wrapped
    // topology plan, so a single physical GroupExpr can satisfy every
    // variable. The tag is only a cost-model approximation for mixed
    // vertex/edge/path requirements.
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
    phys->enrich_variable.clear(); // combined: all variables live in output_mat
    phys->output_mat = std::move(output);
    auto gexpr = std::make_unique<GroupExpr>(INVALID_EXPR_ID, g, std::move(phys), std::vector<GroupId>{g});
    return insertPhysExpr(std::move(gexpr), g)->id;
}

GroupExpr* Memo::createGroupWithExpr(binder::BoundLogicalOperator op, std::vector<GroupId> child_groups) {
    if (auto* dup = findDuplicate(op, child_groups))
        return dup;

    GroupId gid = newGroupId();
    ExprId eid = newExprId();
    auto expr = std::make_unique<GroupExpr>(eid, gid, std::move(op), std::move(child_groups));
    GroupExpr* raw = expr.get();
    groups_[gid]->logical_exprs.push_back(eid);
    exprs_.push_back(std::move(expr));
    registerInHash(eid);
    getGroup(gid).changed = true;
    return raw;
}

// ============================================================
// Helper: clone a BoundSetOp::SetItem (contains optional<BoundExpression>)
// ============================================================
namespace {

binder::BoundSetOp::SetItem cloneSetItem(const binder::BoundSetOp::SetItem& item) {
    binder::BoundSetOp::SetItem ci;
    ci.kind = item.kind;
    ci.target_variable = item.target_variable;
    ci.target_slot = item.target_slot;
    ci.prop_name = item.prop_name;
    ci.label = item.label;
    ci.prop_id = item.prop_id;
    ci.value_expr = item.value_expr.has_value()
                        ? std::optional<binder::BoundExpression>(cloneBoundExpression(*item.value_expr))
                        : std::nullopt;
    ci.label_id = item.label_id;
    ci.strong_mode = item.strong_mode;
    ci.is_add_assign = item.is_add_assign;
    return ci;
}

} // namespace

// ============================================================
// Deep clone BoundLogicalOperator (operator data only, child/left/right NOT cloned)
// ============================================================
binder::BoundLogicalOperator cloneBoundLogicalOperator(const binder::BoundLogicalOperator& op) {
    return std::visit(
        [](const auto& val) -> binder::BoundLogicalOperator {
            using T = std::decay_t<decltype(val)>;
            // Value types (leaf operators): trivially copyable
            if constexpr (std::is_same_v<T, binder::BoundSingletonOp> ||
                          std::is_same_v<T, binder::BoundCorrelatedSourceOp> ||
                          std::is_same_v<T, binder::BoundScanOp> || std::is_same_v<T, binder::BoundLabelScanOp>) {
                return val;
            }
            // All unique_ptr types below — child/left/right fields intentionally skipped

            // Operators with no BoundExpression — copy scalar fields only
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                if (!val)
                    return binder::BoundScanOp{};
                auto c = std::make_unique<binder::BoundExpandOp>();
                c->src_variable = val->src_variable;
                c->src_column_index = val->src_column_index;
                c->src_slot_id = val->src_slot_id;
                c->edge_variable = val->edge_variable;
                c->edge_column_index = val->edge_column_index;
                c->edge_slot_id = val->edge_slot_id;
                c->dst_variable = val->dst_variable;
                c->dst_column_index = val->dst_column_index;
                c->dst_slot_id = val->dst_slot_id;
                c->edge_label_ids = val->edge_label_ids;
                c->all_edge_labels = val->all_edge_labels;
                c->direction = val->direction;
                c->dst_label_ids = val->dst_label_ids;
                c->probe_bound_dst = val->probe_bound_dst;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSkipOp>>) {
                auto c = std::make_unique<binder::BoundSkipOp>();
                c->constant = val->constant;
                if (val->expr)
                    c->expr = cloneBoundExpression(*val->expr);
                c->absorbed_by_top_n = val->absorbed_by_top_n;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLimitOp>>) {
                auto c = std::make_unique<binder::BoundLimitOp>();
                c->constant = val->constant;
                if (val->expr)
                    c->expr = cloneBoundExpression(*val->expr);
                c->absorbed_by_top_n = val->absorbed_by_top_n;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDistinctOp>>) {
                return std::make_unique<binder::BoundDistinctOp>();
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundRemoveOp>>) {
                auto c = std::make_unique<binder::BoundRemoveOp>();
                c->items = val->items;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>>) {
                auto c = std::make_unique<binder::BoundDeleteOp>();
                c->detach = val->detach;
                for (const auto& t : val->targets) {
                    binder::BoundDeleteOp::DeleteTarget ct;
                    ct.kind = t.kind;
                    ct.variable_name = t.variable_name;
                    ct.variable_slot = t.variable_slot;
                    if (t.expr)
                        ct.expr = cloneBoundExpression(*t.expr);
                    c->targets.push_back(std::move(ct));
                }
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPathCountOp>>) {
                auto c = std::make_unique<binder::BoundPathCountOp>();
                c->source_variable = val->source_variable;
                c->dst_variable = val->dst_variable;
                c->previous_edge_variables = val->previous_edge_variables;
                c->edge_label_ids = val->edge_label_ids;
                c->output_name = val->output_name;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPathBuildOp>>) {
                auto c = std::make_unique<binder::BoundPathBuildOp>();
                c->path_variable = val->path_variable;
                c->path_column_index = val->path_column_index;
                c->element_variables = val->element_variables;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                auto c = std::make_unique<binder::BoundVarLenExpandOp>();
                c->src_variable = val->src_variable;
                c->src_column_index = val->src_column_index;
                c->src_slot_id = val->src_slot_id;
                c->dst_variable = val->dst_variable;
                c->dst_column_index = val->dst_column_index;
                c->dst_slot_id = val->dst_slot_id;
                c->cost_cardinality_hint = val->cost_cardinality_hint;
                c->edge_label_ids = val->edge_label_ids;
                c->all_edge_labels = val->all_edge_labels;
                c->direction = val->direction;
                c->min_hops = val->min_hops;
                c->max_hops = val->max_hops;
                c->dst_label_ids = val->dst_label_ids;
                c->dst_label_missing = val->dst_label_missing;
                c->anchor_at_destination = val->anchor_at_destination;
                c->path_variable = val->path_variable;
                c->path_column_index = val->path_column_index;
                c->path_slot_id = val->path_slot_id;
                c->path_handled_by_varlen = val->path_handled_by_varlen;
                c->shortest_path = val->shortest_path;
                c->all_shortest_paths = val->all_shortest_paths;
                c->edge_variable = val->edge_variable;
                c->edge_column_index = val->edge_column_index;
                c->edge_slot_id = val->edge_slot_id;
                c->bound_edge_list = val->bound_edge_list;
                c->bound_edge_list_col_index = val->bound_edge_list_col_index;
                c->prev_edge_var = val->prev_edge_var;
                c->prev_edge_col_index = val->prev_edge_col_index;
                c->src_filter_index_id = val->src_filter_index_id;
                c->src_filter_value = val->src_filter_value;
                c->dst_filter_index_id = val->dst_filter_index_id;
                c->dst_filter_value = val->dst_filter_value;
                c->edge_prop_filters = val->edge_prop_filters;
                c->edge_prop_filter_exprs = val->edge_prop_filter_exprs;
                return c;
            }
            // Binary operators — copy scalar fields, skip left/right
            else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>>) {
                auto c = std::make_unique<binder::BoundBinaryJoinOp>();
                c->join_type = val->join_type;
                c->endpoint_probe_edge_var = val->endpoint_probe_edge_var;
                c->join_conditions.reserve(val->join_conditions.size());
                for (const auto& cond : val->join_conditions)
                    c->join_conditions.push_back(cloneBoundExpression(cond));
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>>) {
                auto c = std::make_unique<binder::BoundLeftJoinOp>();
                c->correlation = val->correlation;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSemiJoinOp>>) {
                auto c = std::make_unique<binder::BoundSemiJoinOp>();
                c->correlation = val->correlation;
                c->anti = val->anti;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnionOp>>) {
                auto c = std::make_unique<binder::BoundUnionOp>();
                c->all = val->all;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>) {
                auto c = std::make_unique<binder::BoundPatternComprehensionApplyOp>();
                c->correlation = val->correlation;
                c->batch_enabled = val->batch_enabled;
                c->batch_slot_id = val->batch_slot_id;
                c->batch_var = val->batch_var;
                c->size_only_output = val->size_only_output;
                for (const auto& out : val->outputs) {
                    binder::BoundPatternComprehensionApplyOp::Output co;
                    co.slot_id = out.slot_id;
                    co.name = out.name;
                    co.element_type = out.element_type;
                    c->outputs.push_back(std::move(co));
                }
                return c;
            }
            // Operators with BoundExpression — clone expressions, skip child
            else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>>) {
                auto c = std::make_unique<binder::BoundFilterOp>();
                c->predicate = cloneBoundExpression(val->predicate);
                c->uniqueness_scope = val->uniqueness_scope;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>>) {
                auto c = std::make_unique<binder::BoundSortOp>();
                for (const auto& item : val->items) {
                    typename binder::BoundSortOp::SortItem ci;
                    ci.expr = cloneBoundExpression(item.expr);
                    ci.direction = item.direction;
                    c->items.push_back(std::move(ci));
                }
                // Top-N descriptor produced by AnnotateTopNNormalization; losing it
                // would silently turn the bounded operator back into a full Sort.
                c->top_n = val->top_n;
                c->input_ordered = val->input_ordered;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                auto c = std::make_unique<binder::BoundProjectOp>();
                for (const auto& item : val->items) {
                    typename binder::BoundProjectOp::ProjectItem ci;
                    ci.expr = cloneBoundExpression(item.expr);
                    ci.alias = item.alias;
                    ci.result_type = item.result_type;
                    ci.slot = item.slot;
                    c->items.push_back(std::move(ci));
                }
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>>) {
                auto c = std::make_unique<binder::BoundAggregateOp>();
                for (const auto& gk : val->group_keys)
                    c->group_keys.push_back(cloneBoundExpression(gk));
                for (const auto& agg : val->aggregates) {
                    typename binder::BoundAggregateOp::AggregateItem ca;
                    ca.function_name = agg.function_name;
                    for (const auto& arg : agg.arguments)
                        ca.arguments.push_back(cloneBoundExpression(arg));
                    ca.alias = agg.alias;
                    ca.result_type = agg.result_type;
                    ca.func_def = agg.func_def;
                    ca.distinct = agg.distinct;
                    ca.is_internal = agg.is_internal;
                    ca.keeps_nulls = agg.keeps_nulls;
                    c->aggregates.push_back(std::move(ca));
                }
                c->output_names = val->output_names;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                auto c = std::make_unique<binder::BoundCreateNodeOp>();
                c->variable = val->variable;
                c->variable_slot = val->variable_slot;
                c->label_ids = val->label_ids;
                c->label_names = val->label_names;
                for (const auto& [label_id, props] : val->label_properties) {
                    std::vector<std::pair<uint16_t, binder::BoundExpression>> cloned_props;
                    for (const auto& [prop_id, expr] : props)
                        cloned_props.emplace_back(prop_id, cloneBoundExpression(expr));
                    c->label_properties.emplace_back(label_id, std::move(cloned_props));
                }
                for (const auto& [name, expr] : val->pending_props)
                    c->pending_props.emplace_back(name, cloneBoundExpression(expr));
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>>) {
                auto c = std::make_unique<binder::BoundCreateEdgeOp>();
                c->variable = val->variable;
                c->variable_slot = val->variable_slot;
                c->label_id = val->label_id;
                c->label_name = val->label_name;
                c->src_variable = val->src_variable;
                c->dst_variable = val->dst_variable;
                for (const auto& [prop_id, expr] : val->properties)
                    c->properties.emplace_back(prop_id, cloneBoundExpression(expr));
                for (const auto& [name, expr] : val->pending_props)
                    c->pending_props.emplace_back(name, cloneBoundExpression(expr));
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>>) {
                auto c = std::make_unique<binder::BoundSetOp>();
                for (const auto& item : val->items)
                    c->items.push_back(cloneSetItem(item));
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>>) {
                auto c = std::make_unique<binder::BoundMergeOp>();
                c->path_variable = val->path_variable;
                c->start_var = val->start_var;
                c->start_slot = val->start_slot;
                c->start_pre_bound = val->start_pre_bound;
                c->start_labels = val->start_labels;
                for (const auto& [prop_id, expr] : val->start_prop_filters)
                    c->start_prop_filters.emplace_back(prop_id, cloneBoundExpression(expr));
                for (const auto& [name, expr] : val->start_pending_props)
                    c->start_pending_props.emplace_back(name, cloneBoundExpression(expr));
                c->has_relationship = val->has_relationship;
                c->edge_var = val->edge_var;
                c->edge_slot = val->edge_slot;
                c->edge_label_id = val->edge_label_id;
                c->edge_label_name = val->edge_label_name;
                c->direction = val->direction;
                for (const auto& [prop_id, expr] : val->edge_prop_filters)
                    c->edge_prop_filters.emplace_back(prop_id, cloneBoundExpression(expr));
                for (const auto& [name, expr] : val->edge_pending_props)
                    c->edge_pending_props.emplace_back(name, cloneBoundExpression(expr));
                c->end_var = val->end_var;
                c->end_slot = val->end_slot;
                c->end_pre_bound = val->end_pre_bound;
                c->end_labels = val->end_labels;
                for (const auto& [prop_id, expr] : val->end_prop_filters)
                    c->end_prop_filters.emplace_back(prop_id, cloneBoundExpression(expr));
                for (const auto& [name, expr] : val->end_pending_props)
                    c->end_pending_props.emplace_back(name, cloneBoundExpression(expr));
                for (const auto& item : val->on_create_items)
                    c->on_create_items.push_back(cloneSetItem(item));
                for (const auto& item : val->on_match_items)
                    c->on_match_items.push_back(cloneSetItem(item));
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>>) {
                auto c = std::make_unique<binder::BoundUnwindOp>();
                c->list_expr = cloneBoundExpression(val->list_expr);
                c->variable = val->variable;
                c->variable_column_index = val->variable_column_index;
                c->variable_slot_id = val->variable_slot_id;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexJoinOp>>) {
                auto c = std::make_unique<binder::BoundIndexJoinOp>();
                c->source_variable = val->source_variable;
                c->target_variable = val->target_variable;
                c->target_label = val->target_label;
                c->index_id = val->index_id;
                c->index_prop = val->index_prop;
                c->index_property_name = val->index_property_name;
                c->equality = val->equality;
                c->lower = val->lower;
                c->upper = val->upper;
                c->lower_inclusive = val->lower_inclusive;
                c->upper_inclusive = val->upper_inclusive;
                c->dynamic_key = val->dynamic_key;
                c->dynamic_key_variable = val->dynamic_key_variable;
                c->build_left = val->build_left;
                c->chain = val->chain;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeJoinOp>>) {
                auto c = std::make_unique<binder::BoundIndexProbeJoinOp>();
                // `probe` is operator data (not a child): copy it so a cloned
                // tree still describes the access path. `anchor` is restored
                // from the memo's child groups by copyOut.
                c->probe = val->probe;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionForkOp>>) {
                // Only the fork descriptor is operator data; left/anchor/
                // branches are restored from the memo's child groups.
                auto c = std::make_unique<binder::BoundPatternComprehensionForkOp>();
                c->correlation = val->correlation;
                c->batch_enabled = val->batch_enabled;
                c->batch_slot_id = val->batch_slot_id;
                c->batch_var = val->batch_var;
                c->outputs = val->outputs;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeOp>>) {
                auto c = std::make_unique<binder::BoundIndexProbeOp>();
                c->source_variable = val->source_variable;
                c->target_variable = val->target_variable;
                c->edge_variable = val->edge_variable;
                c->edge_label_ids = val->edge_label_ids;
                c->direction = val->direction;
                c->target_label_ids = val->target_label_ids;
                c->index_id = val->index_id;
                c->index_prop = val->index_prop;
                c->index_property_name = val->index_property_name;
                c->equality = val->equality;
                c->lower = val->lower;
                c->upper = val->upper;
                c->lower_inclusive = val->lower_inclusive;
                c->upper_inclusive = val->upper_inclusive;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>>) {
                auto c = std::make_unique<binder::BoundForeachOp>();
                c->list_expr = cloneBoundExpression(val->list_expr);
                c->variable = val->variable;
                c->element_type = binder::BoundType::clone(val->element_type);
                c->element_column = val->element_column;
                c->input_columns = val->input_columns;
                return c; // child + body are restored from the memo's child groups
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCallOp>>) {
                auto c = std::make_unique<binder::BoundCallOp>();
                c->procedure_name = val->procedure_name;
                for (const auto& arg : val->arguments)
                    c->arguments.push_back(cloneBoundExpression(arg));
                c->yield_items = val->yield_items;
                c->output_names = val->output_names;
                c->output_types = val->output_types;
                return c;
            }
            // This line reached only if variant type not handled — compile error preferred
            return binder::BoundScanOp{};
        },
        op);
}

// ============================================================
// Deep clone BoundExpression
// ============================================================
namespace {

std::optional<binder::BoundExpression> cloneOptExpr(const std::optional<binder::BoundExpression>& opt) {
    if (opt.has_value())
        return cloneBoundExpression(*opt);
    return std::nullopt;
}

} // namespace

binder::BoundExpression cloneBoundExpression(const binder::BoundExpression& expr) {
    return std::visit(
        [](const auto& val) -> binder::BoundExpression {
            using T = std::decay_t<decltype(val)>;
            // Value types: trivially copyable
            if constexpr (std::is_same_v<T, binder::BoundLiteral> || std::is_same_v<T, binder::BoundColumnRef> ||
                          std::is_same_v<T, binder::BoundVariableRef> || std::is_same_v<T, binder::BoundParameter> ||
                          std::is_same_v<T, binder::BoundPatternComprehension>) {
                // ast pointer is non-owning — shallow copy is safe.
                return val;
            }
            // unique_ptr types that need deep cloning for nested BoundExpressions
            else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryOp>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundBinaryOp>();
                c->op = val->op;
                c->left = cloneBoundExpression(val->left);
                c->right = cloneBoundExpression(val->right);
                c->result_type = val->result_type;
                c->fallback_fn = val->fallback_fn;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnaryOp>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundUnaryOp>();
                c->op = val->op;
                c->operand = cloneBoundExpression(val->operand);
                c->result_type = val->result_type;
                c->fallback_fn = val->fallback_fn;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundFunctionCall>();
                c->func_def = val->func_def;
                for (const auto& arg : val->args)
                    c->args.push_back(cloneBoundExpression(arg));
                c->return_type = val->return_type;
                c->distinct = val->distinct;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundList>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundList>();
                for (const auto& elem : val->elements)
                    c->elements.push_back(cloneBoundExpression(elem));
                c->element_type = val->element_type;
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundMap>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundMap>();
                for (const auto& [k, v] : val->entries)
                    c->entries.emplace_back(k, cloneBoundExpression(v));
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCase>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundCase>();
                c->subject = cloneOptExpr(val->subject);
                for (const auto& [w, t] : val->when_thens)
                    c->when_thens.emplace_back(cloneBoundExpression(w), cloneBoundExpression(t));
                c->else_expr = cloneOptExpr(val->else_expr);
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSubscript>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundSubscript>();
                c->list = cloneBoundExpression(val->list);
                c->index = cloneBoundExpression(val->index);
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSlice>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundSlice>();
                c->list = cloneBoundExpression(val->list);
                c->from = cloneOptExpr(val->from);
                c->to = cloneOptExpr(val->to);
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundDynamicPropertyRef>();
                c->object = cloneBoundExpression(val->object);
                c->property = val->property;
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundPropertyRef>();
                c->property_name = val->property_name;
                c->object = cloneBoundExpression(val->object);
                c->candidates = val->candidates;
                c->result_type = val->result_type;
                c->strong_mode = val->strong_mode;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLabelCast>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundLabelCast>();
                c->object = cloneBoundExpression(val->object);
                c->label_id = val->label_id;
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAllExpr>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundAllExpr>();
                c->variable = val->variable;
                c->loop_column_index = val->loop_column_index;
                c->list_expr = cloneBoundExpression(val->list_expr);
                c->where_pred = cloneOptExpr(val->where_pred);
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAnyExpr>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundAnyExpr>();
                c->variable = val->variable;
                c->loop_column_index = val->loop_column_index;
                c->list_expr = cloneBoundExpression(val->list_expr);
                c->where_pred = cloneOptExpr(val->where_pred);
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundNoneExpr>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundNoneExpr>();
                c->variable = val->variable;
                c->loop_column_index = val->loop_column_index;
                c->list_expr = cloneBoundExpression(val->list_expr);
                c->where_pred = cloneOptExpr(val->where_pred);
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSingleExpr>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundSingleExpr>();
                c->variable = val->variable;
                c->loop_column_index = val->loop_column_index;
                c->list_expr = cloneBoundExpression(val->list_expr);
                c->where_pred = cloneOptExpr(val->where_pred);
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundReduceExpr>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundReduceExpr>();
                c->accumulator = val->accumulator;
                c->accumulator_column_index = val->accumulator_column_index;
                c->accumulator_slot = val->accumulator_slot;
                c->variable = val->variable;
                c->loop_column_index = val->loop_column_index;
                c->loop_slot = val->loop_slot;
                c->index_slot = val->index_slot;
                c->init = cloneBoundExpression(val->init);
                c->list_expr = cloneBoundExpression(val->list_expr);
                c->expr = cloneBoundExpression(val->expr);
                c->result_type = val->result_type;
                return c;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundListComprehension>>) {
                if (!val)
                    return binder::BoundLiteral{};
                auto c = std::make_unique<binder::BoundListComprehension>();
                c->variable = val->variable;
                c->loop_column_index = val->loop_column_index;
                c->loop_type = val->loop_type;
                c->list_expr = cloneBoundExpression(val->list_expr);
                c->where_pred = cloneOptExpr(val->where_pred);
                c->projection = cloneBoundExpression(val->projection);
                c->result_type = val->result_type;
                return c;
            } else {
                // Fallback for any type not explicitly handled above
                if (!val)
                    return binder::BoundLiteral{};
                return std::make_unique<std::decay_t<decltype(*val)>>(*val);
            }
        },
        expr);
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

    // No winner for this property → case (3): more search needed
    if (!winner) {
        moreSearch = true;
        return false;
    }

    // An under-construction winner (Done=false) is not a final answer.
    // Columbia asserts this invariant in search_circle; we degrade gracefully
    // by requesting more search instead of terminating O_GROUP prematurely.
    if (!winner->done() && winner->plan() != INVALID_EXPR_ID) {
        // A non-null plan that is still being costed is not final.
        moreSearch = true;
        return false;
    }

    // Winner exists, check cost vs context upper bound
    const Cost& wCost = winner->cost();
    const Cost& cCost = ctx.getUpperBound();

    if (winner->plan() != INVALID_EXPR_ID) {
        // Non-null plan
        if (wCost <= cCost) {
            // Case (2): satisfying winner exists
            moreSearch = false;
            return true;
        }
        // Case (1): search impossible (winner too expensive for context)
        moreSearch = false;
        return false;
    } else {
        // Null plan — previous search failed
        if (wCost >= cCost) {
            // Case (1): search impossible
            moreSearch = false;
            return false;
        }
        // Case (4): less restrictive context, try again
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
// Group — LogProp methods (CBO Phase 3)
// ============================================================

const LogProp& Group::getLogProp(Memo& memo, const catalog::Catalog* catalog) {
    if (log_prop_valid_)
        return log_prop_;

    if (logical_exprs.empty()) {
        // Physical-only groups occur when an Enricher enforcer is inserted
        // into a group that has no logical expression yet. The enforcer does
        // not change cardinality or schema, so derive from its wrapped child.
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

    // Recursively derive child LogProps and register as parent
    std::vector<LogProp> input_lps;
    input_lps.reserve(expr.child_groups.size());
    for (GroupId child_gid : expr.child_groups) {
        Group& child = memo.getGroup(child_gid);
        input_lps.push_back(child.getLogProp(memo, catalog));
        child.parents_.insert(id);
    }

    LogPropDeriver deriver(catalog);
    log_prop_ = deriver.derive(expr.op, input_lps);
    log_prop_valid_ = true;
    return log_prop_;
}

void Group::invalidateLogProp(Memo& memo) {
    if (!log_prop_valid_ && parents_.empty())
        return;

    log_prop_valid_ = false;
    log_prop_.valid = false;

    // Move parents out before clearing — recursive invalidation may re-add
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
    // Ordered-key dimension: provider must cover the required prefix.
    if (!required.order_keys_.empty()) {
        if (!orderCovers(order_keys_, required.order_keys_))
            return false;
    } else if (required.order_ != SortOrder::any) {
        // Legacy single-key dimension: exact match.
        if (order_ != required.order_ || prop_id_ != required.prop_id_)
            return false;
    }
    // Materialization dimension: provider must satisfy each required variable.
    if (!satisfiesVarRequirements(materializations_, required.materializations_))
        return false;
    return true;
}

std::string Context::dump() const {
    return "Context{prop=" + prop_.dump() + ", ub=" + upper_bound_.dump() + (done_ ? ", done}" : "}");
}

} // namespace optimizer
} // namespace eugraph
