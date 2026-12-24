#include "query/optimizer/analysis/expand_strategy.hpp"

#include "common/config/env_vars.hpp"
#include "query/catalog/catalog.hpp"
#include "query/optimizer/analysis/expand_predicate_pushdown.hpp"
#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_apply_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_fork_op.hpp"

#include <cstdlib>

namespace eugraph {
namespace optimizer {

namespace {

/// A destination label set is only worth deferring when every label is broad:
/// below this size the forward label scan is cheaper than reading labels in
/// the PE prefix scan (c5 Person/Forum regression at ~64K). This is a cost
/// decision, not a structural one; P2/P3 will replace it with the plan-level
/// materialization cost model.
constexpr uint64_t kDeferDstLabelMinVertices = 65536;
/// One forward label scan costs ~0.11 us/vertex; one per-neighbour label
/// fetch ~1.3 us (measured on SF1). One fetched neighbour is therefore worth
/// about 12 scanned vertices.
constexpr uint64_t kFetchVsScanCostRatio = 12;

/// Bottom-up walk. Returns whether the subtree contains an Expand (the
/// "chained Expand" signal for the parent) and records the strategy per node.
bool walk(const binder::BoundLogicalOperator& op, bool read_only, const catalog::Catalog* catalog,
          bool inside_correlated_subplan, ExpandStrategy& out) {
    // Pattern-comprehension sub-plans are re-executed per outer row; the right
    // side is the correlated one (mirrors the lowering's sub-plan scoping).
    if (const auto* apply = std::get_if<std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>(&op);
        apply && *apply) {
        const bool left_has = walk((*apply)->left, read_only, catalog, inside_correlated_subplan, out);
        const bool right_has = walk((*apply)->right, read_only, catalog, /*inside_correlated_subplan=*/true, out);
        return left_has || right_has;
    }

    // A shared-prefix fork is one outer pipeline with correlated sub-plans:
    // only `left` keeps the current scope; the anchor and every branch are
    // re-executed per outer row exactly like a comprehension's right side.
    if (const auto* fork = std::get_if<std::unique_ptr<binder::BoundPatternComprehensionForkOp>>(&op); fork && *fork) {
        bool any = walk((*fork)->left, read_only, catalog, inside_correlated_subplan, out);
        any = walk((*fork)->anchor, read_only, catalog, /*inside_correlated_subplan=*/true, out) || any;
        for (const auto& branch : (*fork)->branches)
            any = walk(branch, read_only, catalog, /*inside_correlated_subplan=*/true, out) || any;
        return any;
    }

    bool child_has_expand = false;
    forEachLogicalChild(op, [&](const binder::BoundLogicalOperator& child) {
        child_has_expand = walk(child, read_only, catalog, inside_correlated_subplan, out) || child_has_expand;
    });

    const auto* expand = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(&op);
    if (expand != nullptr && *expand) {
        // Chained (an Expand below this one) or re-executed per outer row.
        if (read_only && (child_has_expand || inside_correlated_subplan))
            out.neighbor_cache.insert(expand->get());

        // Destination-label cardinality is a planning estimate: price the
        // label-scan alternative here instead of in lowering/operator code.
        uint64_t dst_label_scan_rows = 0;
        if (catalog != nullptr) {
            for (LabelId need : (*expand)->dst_label_ids)
                dst_label_scan_rows += catalog->getVertexCount(need);
        }
        out.dst_label_fetch_budget[expand->get()] =
            dst_label_scan_rows > 0 ? dst_label_scan_rows / kFetchVsScanCostRatio : kUnknownDstLabelFetchBudget;

        // Deferral is only valid for read-only statements (a write must not
        // move a label check past data changes) and only pays off when every
        // destination label is broad.
        if (read_only && !(*expand)->dst_label_ids.empty()) {
            bool broad = true;
            for (LabelId need : (*expand)->dst_label_ids) {
                if (catalog == nullptr || catalog->getVertexCount(need) < kDeferDstLabelMinVertices) {
                    broad = false;
                    break;
                }
            }
            if (broad)
                out.defer_dst_label_filter.insert(expand->get());
        }

        // Full-edge-scan access path. Eligibility is a logical shape fact:
        // a bare AllNodeScan source (named or anonymous), fresh endpoints, and
        // a childless edge-type scan. A destination label is enforced by the
        // same per-neighbour label filter as the normal Expand path, but only
        // for a directed OUT traversal where the pattern destination stays the
        // physical destination; an undirected scan emits reversed copies, so
        // keeping its destination-label constraint out of this generic path
        // avoids giving the two directions different label rules.
        // Lowering instantiates a childless Expand; it does not re-check or
        // derive the shape.
        const auto* child_scan = std::get_if<binder::BoundScanOp>(&(*expand)->child);
        const bool anon_src = (*expand)->src_variable.empty() || (*expand)->src_variable.starts_with("__anon_");
        const bool extend_edge_scan = std::getenv(config::kEnvExpandEdgeScanExtOff) == nullptr;
        const bool directed_typed =
            (*expand)->direction == cypher::RelationshipDirection::LEFT_TO_RIGHT && !(*expand)->edge_label_ids.empty();
        const bool undirected = (*expand)->direction == cypher::RelationshipDirection::UNDIRECTED;
        const bool dst_label_supported = (*expand)->dst_label_ids.empty() || directed_typed;
        const bool old_eligibility = anon_src && (*expand)->dst_label_ids.empty();
        const bool extension_ok = extend_edge_scan ? dst_label_supported : old_eligibility;
        const bool endpoint_rebound = child_scan != nullptr && (child_scan->variable == (*expand)->dst_variable ||
                                                                child_scan->variable == (*expand)->edge_variable);
        const bool full_edge_scan_shape = (undirected || directed_typed) && extension_ok && child_scan != nullptr &&
                                          !(*expand)->edge_variable.empty() && !(*expand)->dst_variable.empty() &&
                                          !endpoint_rebound;
        if (full_edge_scan_shape) {
            if (!(*expand)->edge_label_ids.empty()) {
                out.full_edge_scan_labels[expand->get()] = (*expand)->edge_label_ids;
            } else if (catalog != nullptr) {
                std::vector<EdgeLabelId> labels;
                labels.reserve(catalog->allEdgeLabels().size());
                for (const auto& [lid, def] : catalog->allEdgeLabels()) {
                    (void)def;
                    labels.push_back(lid);
                }
                out.full_edge_scan_labels[expand->get()] = std::move(labels);
            }
        }
        return true;
    }
    return child_has_expand;
}

} // namespace

ExpandStrategy analyzeExpandStrategy(const binder::BoundLogicalOperator& root, bool read_only,
                                     const catalog::Catalog* catalog) {
    ExpandStrategy strategy;
    walk(root, read_only, catalog, /*inside_correlated_subplan=*/false, strategy);
    strategy.pushed_predicates = analyzeExpandPredicatePushdown(root, read_only, catalog);
    // The full-edge-scan path emits topology columns straight from an edge
    // scan and never builds the per-edge scratch the predicate pre-filter
    // consumes. Keep the two strategies disjoint; a dst without labels is not
    // part of Phase 1's scalar-property shape anyway.
    for (const auto& [expand, labels] : strategy.full_edge_scan_labels) {
        (void)labels;
        strategy.pushed_predicates.erase(expand);
        strategy.defer_dst_label_filter.erase(expand);
        strategy.neighbor_cache.erase(expand);
    }
    return strategy;
}

} // namespace optimizer
} // namespace eugraph
