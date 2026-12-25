#pragma once

#include "query/optimizer/analysis/expand_pushed_predicate.hpp"
#include "query/planner/bound_logical_plan.hpp"

#include <cstdint>
#include <unordered_map>
#include <unordered_set>

namespace eugraph {
namespace catalog {
class Catalog;
} // namespace catalog

namespace optimizer {

/// Per-Expand execution strategy decided from the *logical* plan and the
/// planning statistics, so lowering only forwards it (same contract as
/// `build_left` / `batch_shortest_path`).
///
/// `neighbor_cache`: chained Expands revisit the same intermediate vertices
/// across chunks, and Expands inside a pattern-comprehension sub-plan are
/// re-executed per outer row, so caching their filtered adjacency pays off.
/// A first-hop Expand over unique sources only pays cache bookkeeping.
///
/// `defer_dst_label_filter`: every destination label is broad enough that
/// reading its labels in the downstream PE prefix scan is cheaper than a full
/// label scan. Lowering still checks that a PE sits directly above the Expand
/// and can attach `required_labels` (P2 will make that boundary a plan
/// property); it must not re-run the cardinality gate.
///
/// `dst_label_fetch_budget`: maximum number of distinct destinations for
/// which one per-neighbour label fetch is cheaper than one forward label scan.
/// Derived here from label cardinality and the fetch/scan cost ratio; the
/// operator only enforces the runtime budget because the distinct destination
/// count is a runtime fact.
struct ExpandStrategy {
    std::unordered_set<const binder::BoundExpandOp*> neighbor_cache;
    std::unordered_set<const binder::BoundExpandOp*> defer_dst_label_filter;
    std::unordered_map<const binder::BoundExpandOp*, uint64_t> dst_label_fetch_budget;
    /// Full-edge-scan access path: a bare AllNodeScan child feeding a
    /// direct Expand can be served by one edge-type scan, whether the source
    /// binding is named or anonymous. A directed OUT Expand may also carry a
    /// destination-label constraint; the operator applies the same label
    /// filter as the normal path. The value is the edge-label set to scan
    /// (catalog-expanded when the pattern named none). Lowering applies it only
    /// if its structural preconditions hold (single output column, unbound
    /// endpoints).
    std::unordered_map<const binder::BoundExpandOp*, std::vector<EdgeLabelId>> full_edge_scan_labels;
    /// Destination scalar-property comparisons that the Expand may evaluate
    /// redundantly before handing rows upward. The Filter and its property
    /// demand are kept (Phase 1), so dropping a row here is only an early
    /// version of the same decision the Filter makes. Lowering forwards the
    /// descriptor; it must not parse the Filter or re-run eligibility.
    ExpandPushedPredicateMap pushed_predicates;
};

/// Budget used when the destination label cardinality is unknown: the
/// historical neighbour cap. Synthesized Expands (e.g. IndexJoin reverse
/// chains) do not exist in the logical plan the analysis ran on, so lowering
/// passes this explicit budget for them.
constexpr uint64_t kUnknownDstLabelFetchBudget = 65535;

/// `read_only` is the statement property (a write plan must not memoize an
/// adjacency snapshot or defer a label check past a write). `catalog` supplies
/// label cardinalities; nullptr means every cardinality is unknown. Read-only
/// analysis; no plan mutation.
ExpandStrategy analyzeExpandStrategy(const binder::BoundLogicalOperator& root, bool read_only,
                                     const catalog::Catalog* catalog = nullptr);

} // namespace optimizer
} // namespace eugraph
