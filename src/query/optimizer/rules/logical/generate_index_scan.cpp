#include "query/optimizer/rules/logical/generate_index_scan.hpp"
#include "query/catalog/catalog.hpp"
#include "query/optimizer/logical_model/operator_clone.hpp"
#include "query/planner/bound_logical_plan.hpp"

#include "query/optimizer/analysis/index_condition.hpp"
#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/bound_expression/bound_unary_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"

#include <functional>
#include <optional>
#include <string>
#include <unordered_set>
#include <vector>

namespace eugraph {
namespace optimizer {

namespace {

struct IndexScanChoice {
    uint32_t index_id = 0;
    std::vector<uint16_t> prop_ids;
    std::vector<PropertyValue> eq;
    std::optional<PropertyValue> lower;
    std::optional<PropertyValue> upper;
    bool lower_inclusive = false;
    bool upper_inclusive = false;
    bool prefix = false;
};

std::optional<IndexScanChoice> chooseIndexScan(const LabelDef& label, const std::vector<IndexableCondition>& conds,
                                               const std::unordered_set<std::string>& anon_props) {
    for (const auto& idx : label.indexes) {
        if (idx.index_id == 0 || idx.state != IndexState::PUBLIC || !indexEncodingSupported(idx) ||
            idx.accessors.empty())
            continue;
        IndexScanChoice out;
        out.index_id = idx.index_id;
        out.prop_ids = idx.prop_ids;
        std::vector<bool> used(conds.size(), false);
        size_t match_count = 0;
        bool prefix = false;
        /// True when the constrained accessor prefix ends at a range on the
        /// first non-equality component; later components cannot constrain the
        /// scan and only contribute provided order.
        bool range_terminated = false;
        bool ok = true;

        auto first_unused = [&](const std::string& property) -> int {
            for (size_t c = 0; c < conds.size(); ++c)
                if (!used[c] && conds[c].property_name == property)
                    return static_cast<int>(c);
            return -1;
        };
        auto consume_property = [&](const std::string& property, IndexRange& range, bool& has_eq, bool& has_prefix) {
            for (size_t c = 0; c < conds.size(); ++c) {
                if (used[c] || conds[c].property_name != property)
                    continue;
                const auto& cc = conds[c];
                used[c] = true;
                if (cc.op == cypher::BinaryOperator::EQ) {
                    has_eq = true;
                    range.lower.reset();
                    range.upper.reset();
                } else if (cc.op == cypher::BinaryOperator::STARTS_WITH &&
                           std::holds_alternative<std::string>(cc.value)) {
                    has_prefix = true;
                } else if (cc.op == cypher::BinaryOperator::GT || cc.op == cypher::BinaryOperator::GTE) {
                    mergeIndexLower(range, cc.value, cc.op == cypher::BinaryOperator::GTE);
                } else if (cc.op == cypher::BinaryOperator::LT || cc.op == cypher::BinaryOperator::LTE) {
                    mergeIndexUpper(range, cc.value, cc.op == cypher::BinaryOperator::LTE);
                } else {
                    ok = false;
                    return;
                }
            }
        };

        for (size_t i = 0; i < idx.accessors.size(); ++i) {
            const auto& acc = idx.accessors[i];
            const int ci = first_unused(acc.property_name);
            if (ci < 0)
                break;
            const auto& cond = conds[static_cast<size_t>(ci)];
            if (acc.is_strong) {
                if (cond.is_strong) {
                    if (cond.label_id != acc.source_label_id) {
                        ok = false;
                        break;
                    }
                } else if (cond.declared_label_count != 1 || cond.label_id != acc.source_label_id ||
                           anon_props.contains(acc.property_name)) {
                    ok = false;
                    break;
                }
            } else if (cond.is_strong) {
                ok = false;
                break;
            }

            if (i + 1 < idx.accessors.size()) {
                // Non-last component: equality (or a prefix that ends the usable
                // accessor path) can constrain the next component. A range on
                // the *first* non-equality component is also usable: later
                // components cannot narrow the scan, they only provide order
                // (e.g. `(creationDate DESC, id ASC)` with `creationDate < X`).
                if (cond.op == cypher::BinaryOperator::EQ) {
                    out.eq.push_back(cond.value);
                    used[static_cast<size_t>(ci)] = true;
                    ++match_count;
                } else if (cond.op == cypher::BinaryOperator::STARTS_WITH &&
                           std::holds_alternative<std::string>(cond.value)) {
                    out.eq.push_back(cond.value);
                    used[static_cast<size_t>(ci)] = true;
                    ++match_count;
                    prefix = true;
                    break;
                } else if (!prefix &&
                           (cond.op == cypher::BinaryOperator::GT || cond.op == cypher::BinaryOperator::GTE ||
                            cond.op == cypher::BinaryOperator::LT || cond.op == cypher::BinaryOperator::LTE)) {
                    IndexRange range;
                    bool has_eq = false;
                    bool has_prefix = false;
                    consume_property(acc.property_name, range, has_eq, has_prefix);
                    if (!ok || has_eq || has_prefix || (!range.lower && !range.upper)) {
                        ok = false;
                        break;
                    }
                    if (range.lower) {
                        out.lower = range.lower->value;
                        out.lower_inclusive = range.lower->inclusive;
                    }
                    if (range.upper) {
                        out.upper = range.upper->value;
                        out.upper_inclusive = range.upper->inclusive;
                    }
                    ++match_count;
                    range_terminated = true;
                    break;
                } else {
                    ok = false;
                    break;
                }
            } else {
                // Last component: merge every predicate on this property into
                // one bound set (multiple ranges must not overwrite each other).
                IndexRange range;
                bool has_eq = false;
                bool has_prefix = false;
                for (size_t c = 0; c < conds.size(); ++c) {
                    if (used[c] || conds[c].property_name != acc.property_name)
                        continue;
                    const auto& cc = conds[c];
                    used[c] = true;
                    if (cc.op == cypher::BinaryOperator::EQ) {
                        out.eq.push_back(cc.value);
                        has_eq = true;
                    } else if (cc.op == cypher::BinaryOperator::STARTS_WITH &&
                               std::holds_alternative<std::string>(cc.value)) {
                        out.eq.push_back(cc.value);
                        has_prefix = true;
                    } else if (cc.op == cypher::BinaryOperator::GT || cc.op == cypher::BinaryOperator::GTE) {
                        mergeIndexLower(range, cc.value, cc.op == cypher::BinaryOperator::GTE);
                    } else if (cc.op == cypher::BinaryOperator::LT || cc.op == cypher::BinaryOperator::LTE) {
                        mergeIndexUpper(range, cc.value, cc.op == cypher::BinaryOperator::LTE);
                    } else {
                        ok = false;
                        break;
                    }
                }
                if (!ok)
                    break;
                if (has_eq && has_prefix) {
                    // One scan cannot express both; keep the Filter.
                    ok = false;
                    break;
                }
                if (has_prefix && (range.lower || range.upper)) {
                    ok = false;
                    break;
                }
                if (has_eq) {
                    ++match_count;
                } else if (has_prefix) {
                    prefix = true;
                    ++match_count;
                } else if (range.lower || range.upper) {
                    if (range.lower) {
                        out.lower = range.lower->value;
                        out.lower_inclusive = range.lower->inclusive;
                    }
                    if (range.upper) {
                        out.upper = range.upper->value;
                        out.upper_inclusive = range.upper->inclusive;
                    }
                    ++match_count;
                } else {
                    ok = false;
                    break;
                }
                break;
            }
        }
        if (!ok || match_count == 0)
            continue;
        const bool all_consumed = std::all_of(used.begin(), used.end(), [](bool b) { return b; });
        if (prefix) {
            // A prefix scan stops at the prefixed component. The Filter may be
            // dropped only when every predicate was consumed by this index and
            // no later component is constrained.
            if (!all_consumed)
                continue;
        } else if (range_terminated) {
            // Range on the first non-equality component: the remaining
            // accessors are unconstrained (they only provide order). The
            // Filter may be dropped only when every predicate was consumed.
            if (!all_consumed)
                continue;
        } else if (match_count != idx.accessors.size() || !all_consumed) {
            continue;
        }
        out.prefix = prefix;
        return out;
    }
    return std::nullopt;
}

void applyIndexAccessPaths(binder::BoundLogicalOperator& op, const catalog::Catalog& catalog,
                           const binder::SlotSemanticMap* semantics) {
    auto* filter_ptr = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&op);
    if (filter_ptr && *filter_ptr) {
        auto* scan = std::get_if<binder::BoundLabelScanOp>(&(*filter_ptr)->child);
        // `prop IS NOT NULL` over a single-property index: a full index scan
        // returns exactly the indexed (non-null) rows in key order. This is
        // both an access path and the ordered provider for
        // `ORDER BY prop LIMIT` without a range predicate.
        if (scan != nullptr && scan->label_ids.size() == 1 && !scan->index_scan_values && semantics) {
            const auto* unary = std::get_if<std::unique_ptr<binder::BoundUnaryOp>>(&(*filter_ptr)->predicate);
            if (unary && *unary && (*unary)->op == cypher::UnaryOperator::IS_NOT_NULL) {
                const auto* prop = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&(*unary)->operand);
                const auto label_it = catalog.allLabels().find(scan->label_ids[0]);
                if (prop && *prop && (*prop)->candidates.size() == 1 && label_it != catalog.allLabels().end()) {
                    const auto& candidate = (*prop)->candidates[0];
                    for (const auto& index : label_it->second.indexes) {
                        if (index.index_id == 0 || index.state != IndexState::PUBLIC ||
                            !indexEncodingSupported(index) || index.accessors.size() != 1)
                            continue;
                        if (index.accessors[0].property_name != (*prop)->property_name)
                            continue;
                        scan->index_scan = true;
                        scan->index_prefix = false;
                        scan->index_id = index.index_id;
                        scan->index_prop_ids = {candidate.prop_id};
                        scan->index_eq_values.clear();
                        scan->index_lower.reset();
                        scan->index_upper.reset();
                        scan->index_lower_inclusive = false;
                        scan->index_upper_inclusive = false;
                        auto child = std::move((*filter_ptr)->child);
                        op = std::move(child);
                        return;
                    }
                }
            }
        }
        if (scan && scan->label_ids.size() == 1 && !scan->index_scan_values && semantics) {
            auto label_it = catalog.allLabels().find(scan->label_ids[0]);
            if (label_it != catalog.allLabels().end()) {
                std::unordered_set<std::string> anon_props;
                for (const auto& [lid, ld] : catalog.allLabels())
                    if (ld.name == "__anon__") {
                        for (const auto& pd : ld.properties)
                            anon_props.insert(pd.name);
                        break;
                    }
                auto resolver = [&](const binder::BoundColumnRef& ref) -> std::optional<ResolvedProperty> {
                    auto it = semantics->find(ref.slot_id);
                    if (it == semantics->end() || it->second.kind != binder::SlotSemanticKind::Property)
                        return std::nullopt;
                    ResolvedProperty out;
                    out.name = it->second.property_name;
                    out.label_id =
                        it->second.property_labels.empty() ? INVALID_LABEL_ID : it->second.property_labels.front();
                    out.prop_id = it->second.property_ids.empty() ? 0 : it->second.property_ids.front();
                    out.is_strong = it->second.strong;
                    out.declared_label_count = static_cast<int>(it->second.property_labels.size());
                    return out;
                };
                std::vector<const binder::BoundExpression*> conjs;
                std::function<void(const binder::BoundExpression&)> collect = [&](const binder::BoundExpression& e) {
                    auto* b = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&e);
                    if (b && *b && (*b)->op == cypher::BinaryOperator::AND) {
                        collect((*b)->left);
                        collect((*b)->right);
                    } else {
                        conjs.push_back(&e);
                    }
                };
                collect((*filter_ptr)->predicate);
                std::vector<IndexableCondition> conds;
                bool all = true;
                for (const auto* e : conjs) {
                    auto* b = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(e);
                    if (!b || !*b) {
                        all = false;
                        break;
                    }
                    auto c = extractNormalizedIndexableCondition(**b, INVALID_LABEL_ID, resolver);
                    if (!c) {
                        all = false;
                        break;
                    }
                    conds.push_back(std::move(*c));
                }
                if (all) {
                    auto choice = chooseIndexScan(label_it->second, conds, anon_props);
                    if (choice) {
                        scan->index_scan = true;
                        scan->index_prefix = choice->prefix;
                        scan->index_id = choice->index_id;
                        scan->index_prop_ids = std::move(choice->prop_ids);
                        scan->index_eq_values = std::move(choice->eq);
                        scan->index_lower = std::move(choice->lower);
                        scan->index_upper = std::move(choice->upper);
                        scan->index_lower_inclusive = choice->lower_inclusive;
                        scan->index_upper_inclusive = choice->upper_inclusive;
                        auto child = std::move((*filter_ptr)->child);
                        op = std::move(child);
                        return;
                    }
                }
            }
        }
    }
    optimizer::forEachLogicalChild(
        op, [&](binder::BoundLogicalOperator& child) { applyIndexAccessPaths(child, catalog, semantics); });
}

} // namespace

PatternNode GenerateIndexScanRule::pattern() const {
    return {OptNodeType::Filter, {{}}};
}

std::vector<std::unique_ptr<GroupExpr>> GenerateIndexScanRule::substitute(GroupExpr& expr, Memo& memo) const {
    auto* fp = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&expr.op);
    if (!fp || !*fp || expr.child_groups.empty() || memo.getCatalog() == nullptr)
        return {};
    Group& child = memo.getGroup(expr.child_groups[0]);
    if (child.logical_exprs.size() != 1)
        return {};
    const auto* scan = std::get_if<binder::BoundLabelScanOp>(&memo.getExpr(child.logical_exprs[0]).op);
    if (!scan || scan->label_ids.size() != 1 || scan->index_scan || scan->index_scan_values)
        return {};

    binder::BoundFilterOp temp;
    temp.predicate = cloneBoundExpression((*fp)->predicate);
    temp.uniqueness_scope = (*fp)->uniqueness_scope;
    temp.child = *scan;
    binder::BoundLogicalOperator temp_op = std::make_unique<binder::BoundFilterOp>(std::move(temp));
    applyIndexAccessPaths(temp_op, *memo.getCatalog(), memo.getSlotSemantics());
    auto* chosen = std::get_if<binder::BoundLabelScanOp>(&temp_op);
    if (!chosen || !chosen->index_scan)
        return {};

    std::vector<std::unique_ptr<GroupExpr>> result;
    result.push_back(
        std::make_unique<GroupExpr>(INVALID_EXPR_ID, expr.group_id, std::move(*chosen), std::vector<GroupId>{}));
    return result;
}

} // namespace optimizer
} // namespace eugraph
