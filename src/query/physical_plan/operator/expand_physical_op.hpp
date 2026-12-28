#pragma once

#include "common/types/graph_types.hpp"
#include "query/dataset/data_chunk.hpp"
#include "query/optimizer/analysis/expand_pushed_predicate.hpp"
#include "query/parser/ast.hpp"
#include "query/physical_plan/memory/memory_tracker.hpp"
#include "query/physical_plan/operator/topn_boundary_state.hpp"
#include "query/physical_plan/physical_operator_base.hpp"
#include "query/planner/bound_type.hpp"
#include "storage/data/i_async_graph_data_store.hpp"

#include <folly/container/F14Map.h>
#include <folly/coro/AsyncGenerator.h>

#include <atomic>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace eugraph {
namespace compute {

class ExpandPhysicalOp : public PhysicalOperator {
public:
    ExpandPhysicalOp(std::string src_var, std::string dst_var, std::string edge_var,
                     std::optional<std::vector<EdgeLabelId>> label_filters, cypher::RelationshipDirection direction,
                     IAsyncGraphDataStore& store, Schema input_schema, std::vector<binder::BoundType> output_types,
                     std::unique_ptr<PhysicalOperator> child,
                     std::unordered_map<LabelId, std::vector<uint16_t>> dst_label_prop_ids,
                     std::vector<uint16_t> edge_prop_ids, std::vector<LabelId> dst_label_ids, bool dst_bound,
                     bool edge_bound, int dst_col_idx, int edge_col_idx, std::vector<EdgeLabelId> full_scan_labels,
                     bool full_edge_scan, bool neighbor_cache, bool all_edge_labels, bool probe_bound_dst,
                     uint64_t dst_label_fetch_budget, bool read_only)
        : src_var_(std::move(src_var)), dst_var_(std::move(dst_var)), edge_var_(std::move(edge_var)),
          label_filters_(std::move(label_filters)), direction_(direction), store_(store),
          input_schema_(std::move(input_schema)), output_types_(std::move(output_types)), child_(std::move(child)),
          dst_label_prop_ids_(std::move(dst_label_prop_ids)), edge_prop_ids_(std::move(edge_prop_ids)),
          dst_label_ids_(std::move(dst_label_ids)), dst_bound_(dst_bound), edge_bound_(edge_bound),
          dst_col_idx_(dst_col_idx), edge_col_idx_(edge_col_idx), full_scan_labels_(std::move(full_scan_labels)),
          full_edge_scan_(full_edge_scan), all_edge_labels_(all_edge_labels), neighbor_cache_enabled_(neighbor_cache),
          probe_bound_dst_(probe_bound_dst), dst_label_fetch_budget_(dst_label_fetch_budget) {
        for (size_t i = 0; i < input_schema_.size(); ++i) {
            if (input_schema_[i] == src_var_) {
                src_col_idx_ = static_cast<int>(i);
                break;
            }
        }
        if (dst_bound_ && dst_col_idx_ < 0) {
            for (size_t i = 0; i < input_schema_.size(); ++i) {
                if (input_schema_[i] == dst_var_) {
                    dst_col_idx_ = static_cast<int>(i);
                    break;
                }
            }
        }
        if (edge_bound_ && edge_col_idx_ < 0) {
            for (size_t i = 0; i < input_schema_.size(); ++i) {
                if (input_schema_[i] == edge_var_) {
                    edge_col_idx_ = static_cast<int>(i);
                    break;
                }
            }
        }
        label_scan_memo_enabled_ = read_only;
        initDstLabelMemo(read_only);
    }

    folly::coro::AsyncGenerator<DataChunk> executeChunk() override;
    std::string toString() const override;
    std::string profileDetails() const override;

    /// optimizer/analysis decided that this Expand may pre-filter its
    /// destination rows by a scalar-property comparison. The operator only
    /// executes the descriptor: batch-read the coalesce candidates and drop
    /// rows that provably fail. The upper Filter is kept, so keeping a row on
    /// any uncertainty is always safe.
    void setPushedPredicate(optimizer::ExpandPushedPredicate predicate) {
        pushed_predicate_ = std::move(predicate);
    }

    /// P9a: dynamic Top-N boundary published by an upstream TopN. Only attached
    /// together with a pushed predicate on the same destination property, so
    /// the property read already happens here.
    void setTopNBoundary(std::shared_ptr<TopNBoundaryState> state) {
        topn_boundary_ = std::move(state);
    }

    /// Diagnostics: rows dropped by pushed destination-property predicates and
    /// operators whose runtime guard disabled the pre-filter. Tests use these
    /// to prove the path is live and that the fallback is reachable.
    static uint64_t pushedFilterDroppedCount() noexcept;
    static uint64_t pushedFilterDisabledCount() noexcept;
    static void resetPushedPredicateCounts() noexcept;

    /// Split child chunks into bounded input batches before expanding. A single
    /// input chunk can otherwise turn into millions of output rows, which both
    /// defeats LIMIT (a chunk is materialised before it is consumed) and can
    /// exhaust memory on unbounded multi-hop walks.
    folly::coro::AsyncGenerator<DataChunk> slicedChild();

    /// Configure an allowed-destination filter. Instead of scanning every
    /// edge neighbour, Expand probes edges for the destination vertex ids

    /// The planner moved this Expand's destination-label check into the PE
    /// directly above it; drop the local filter (the PE performs it).
    void clearDstLabelFilter() {
        dst_label_ids_.clear();
    }
    /// Per-source cache admission ceiling. Defaults to
    /// kMaxCachedEdgesPerSource; EUGRAPH_CACHE_MAX_EDGES_PER_SOURCE allows
    /// tests to exercise the overflow fallback with a small graph.
    static size_t maxCachedEdgesPerSource();

    /// Diagnostics: neighbour-cache hits across all Expand instances. Tests
    /// use this to prove the correlated-reuse path is actually taken.
    static uint64_t cacheHitCount() noexcept;
    static void resetCacheHitCount() noexcept;

    /// Probe budgets. Both default to the constants below and are overridable
    /// per process so tests can force the exact-seek fallback on a small graph.
    static size_t maxProbeEdgesPerSource();
    static size_t maxProbeCachedEdges();

    /// Diagnostics: how many times the destination-label filter took the
    /// per-neighbour fetch path vs the forward label scan. Tests assert the
    /// cost model picks the intended path and that both answer identically.
    static uint64_t labelFetchCount() noexcept;
    static uint64_t labelScanCount() noexcept;
    /// Chunks whose destination-label test was answered from the per-operator
    /// label memo instead of re-scanning the label. Proves the memo is live.
    static uint64_t labelScanMemoHitCount() noexcept;
    /// Diagnostics for the fetch path's cross-chunk destination-label memo:
    /// destinations actually sent to storage, destinations answered from the
    /// memo, admitted entries, and operators whose memo stopped growing at its
    /// entry/memory budget.
    static uint64_t labelFetchLookupCount() noexcept;
    static uint64_t labelFetchMemoHitCount() noexcept;
    static uint64_t labelFetchMemoEntryCount() noexcept;
    static uint64_t labelFetchMemoOverflowCount() noexcept;
    static void resetLabelFilterCounts() noexcept;

    /// Diagnostics: rows that could not be answered from the destination probe
    /// and were sent to the batch exact-seek fallback. Tests use this to prove
    /// the budget-overflow path is exercised.
    static uint64_t probeFallbackCount() noexcept;
    static void resetProbeFallbackCount() noexcept;

    /// Output-row budget (EUGRAPH_EXPAND_OUTPUT_BUDGET). 0 disables the budget
    /// and restores the legacy one-chunk-per-128-row-slice behaviour.
    static size_t outputBudget();

    /// Diagnostics for the output budget. Chunks are counted only on the
    /// budgeted path (budget > 0 and bufferable input columns); legacy runs
    /// leave them at zero so an A/B test can prove which path ran.
    static uint64_t outputChunkCount() noexcept;
    static uint64_t outputBudgetHitCount() noexcept;
    static uint64_t maxOutputChunkRows() noexcept;
    /// Queries whose input schema contains STRING columns, or has 8+ pass-
    /// through columns, fall back to the legacy slicing path because buffering
    /// such rows would cost more than the chunk amortisation saves.
    static uint64_t outputBudgetLegacyFallbackCount() noexcept;
    static void resetOutputBudgetCounts() noexcept;

    void setLimitHint(size_t limit) override {
        limit_hint_ = limit_hint_.has_value() ? std::min(*limit_hint_, limit) : limit;
    }
    std::vector<const PhysicalOperator*> children() const override {
        return {child_.get()};
    }

    void explain(ExplainNode& node, const ExplainContext& ctx) const override;

private:
    /// One accumulated edge for the current chunk (source row + adjacency).
    struct EdgeEntryScratch {
        size_t src_row;
        VertexId dst_id;
        EdgeId edge_id;
        EdgeLabelId edge_label_id;
        /// For UNDIRECTED split: true when the edge was found via the OUT
        /// adjacency list (physical src = liker, dst = neighbor); false when
        /// found via IN (physical src = neighbor, dst = liker).
        bool physical_out = true;
    };

    /// Apply dst_label_ids_ to `list` in place. Shared by the normal path and
    /// the neighbour-cache path (which fills the cache with filtered entries).
    folly::coro::Task<void> filterDstLabels(std::vector<EdgeEntryScratch>& list);

    /// Configure the fetch-path destination-label memo. Only a read-only
    /// statement may memoise label membership: its execution holds one read
    /// snapshot, so a destination's labels cannot change under the memo.
    void initDstLabelMemo(bool read_only);

    /// Admit one destination membership result if the operator's entry/memory
    /// budget allows it. Once the budget is reached the memo stops growing and
    /// later destinations keep using the normal per-chunk fetch.
    void rememberDstLabelMemo(VertexId vid, uint8_t matched);

    /// Evaluate the optimizer-provided destination-property descriptor on the
    /// current edge list. Reads the coalesce candidates in one batch, drops
    /// only provably-false rows (null/absent), and keeps multi-valued or
    /// type-mismatched rows for the upper Filter. The runtime guard disables
    /// the pre-filter for later chunks when the predicate is not selective.
    folly::coro::Task<void> applyPushedPredicate(std::vector<EdgeEntryScratch>& edges);
    static size_t pushedGuardMinRows();

    /// Bounded-destination probe: materialise the bound destination's adjacency
    /// once per batch (cached by destination id) and look up each row's source.
    /// Rows are processed in `[row_begin, row_end)`; `row_src_ids[row]` is the
    /// source id of that absolute row. Appends one edge per matching adjacency
    /// entry so multiplicity and EdgeKey orientation match the recursive
    /// destination-bound seek. Destinations whose degree exceeds
    /// kMaxProbeEdgesPerSource are left out and seeked exactly instead.
    folly::coro::Task<void> probeBoundDst(const DataChunk& chunk, size_t row_begin, size_t row_end,
                                          const std::vector<VertexId>& row_src_ids,
                                          std::vector<EdgeEntryScratch>& edges);

    /// Expand rows [row_begin, row_end) of `chunk` into `edges`. This is the
    /// single implementation shared by the legacy slice-at-a-time path and the
    /// budgeted buffered path; it never touches output chunk boundaries.
    folly::coro::Task<void> expandInputRange(const DataChunk& chunk, size_t row_begin, size_t row_end,
                                             const std::vector<VertexId>& row_src_ids,
                                             std::vector<EdgeEntryScratch>& edges);

    /// Materialise `edge_count` accumulated edges (all resolved against
    /// `chunk`/`row_src_ids`) as one output DataChunk.
    DataChunk buildOutputChunk(const DataChunk& chunk, const std::vector<VertexId>& row_src_ids,
                               const EdgeEntryScratch* edges, size_t edge_count);

    /// Resolve the source vertex id of one input row. Shared by the buffered
    /// and legacy paths so both interpret VertexValuePtr/VertexRef/int64 alike.
    VertexId srcIdAt(const DataChunk& chunk, size_t row) const;

    /// Append `slice`'s rows to a flat input buffer. The buffer keeps the
    /// DICTIONARY sharing of the old path: one flat backing store per buffered
    /// input chunk, so an output chunk that spans slices still shares a single
    /// column buffer. `buffer_src_ids` grows in lockstep for EdgeKey rendering.
    void appendSliceToBuffer(const DataChunk& slice, DataChunk& buffer, std::vector<VertexId>& buffer_src_ids);

    /// Budget 0, a STRING input column, or an 8+-column input schema: run the
    /// pre-#354 one-slice-per-output-chunk path. Kept separate so the budgeted
    /// path can be verified against a legacy alternative in the same binary.
    folly::coro::AsyncGenerator<DataChunk> executeChunkLegacy();

    /// Configured budget, lowered to kTopNBoundaryFlushRows when a dynamic
    /// Top-N boundary is attached so the boundary still receives frequent
    /// updates (LIMIT early-stop protection).
    size_t effectiveOutputBudget() const;
    struct ProbeEdge {
        VertexId neighbor_id;
        EdgeId edge_id;
        EdgeLabelId edge_label_id;
    };
    static constexpr size_t kMaxProbeEdgesPerSource = 16'384;
    static constexpr size_t kMaxProbeCachedEdges = 262'144;
    static constexpr size_t kMaxProbeCachedSources = 65'536;
    bool probe_bound_dst_ = false;
    bool probe_cache_disabled_ = false;
    size_t probe_cached_edge_count_ = 0;
    /// destination id → (neighbour id → matching edges). The inner map makes a
    /// row lookup O(1) even for a destination with thousands of neighbours.
    std::unordered_map<VertexId, std::unordered_map<VertexId, std::vector<ProbeEdge>>> probe_cache_;
    /// Destinations above the per-source edge budget; their rows seek exactly.
    std::unordered_set<VertexId> probe_overflow_;

    std::string src_var_;
    std::string dst_var_;
    std::string edge_var_;
    std::optional<std::vector<EdgeLabelId>> label_filters_;
    cypher::RelationshipDirection direction_;
    IAsyncGraphDataStore& store_;
    Schema input_schema_;
    std::vector<binder::BoundType> output_types_;
    int src_col_idx_ = -1;
    std::unique_ptr<PhysicalOperator> child_;
    std::unordered_map<LabelId, std::vector<uint16_t>> dst_label_prop_ids_;
    std::vector<uint16_t> edge_prop_ids_;
    std::vector<LabelId> dst_label_ids_;
    /// Maximum distinct destinations for which the per-neighbour label fetch
    /// is cheaper than one forward label scan. Priced by optimizer/analysis;
    /// this operator only enforces the runtime count against it.
    uint64_t dst_label_fetch_budget_ = 0;
    bool dst_bound_ = false;
    bool edge_bound_ = false;
    int dst_col_idx_ = -1;
    int edge_col_idx_ = -1;
    std::vector<EdgeLabelId> full_scan_labels_;
    bool full_edge_scan_ = false;
    /// The bound pattern had no relationship type and the planner expanded it
    /// to every catalog edge label. Execution collapses these prefixes into one
    /// untyped adjacency scan; toString renders the equivalent `<any>` instead
    /// of dumping the whole label set.
    bool all_edge_labels_ = false;

    std::vector<ISyncGraphDataStore::EdgeIndexEntry> edge_scratch_;
    std::optional<size_t> limit_hint_;

    /// Per-execution budget diagnostics surfaced by PROFILE.
    size_t configured_output_budget_ = 0;
    size_t effective_output_budget_ = 0;
    uint64_t output_chunks_ = 0;
    uint64_t output_budget_hits_ = 0;
    size_t max_output_chunk_rows_ = 0;

    /// Destination scalar-property pre-filter decided by optimizer/analysis.
    /// Null means the baseline path; the operator never derives eligibility.
    std::optional<optimizer::ExpandPushedPredicate> pushed_predicate_;
    std::shared_ptr<TopNBoundaryState> topn_boundary_;
    bool pushed_filter_disabled_ = false;
    uint64_t pushed_sample_seen_ = 0;
    uint64_t pushed_sample_passed_ = 0;
    uint64_t pushed_dropped_ = 0;
    static std::atomic<uint64_t> pushed_dropped_count_;
    static std::atomic<uint64_t> pushed_disabled_count_;

    /// Bounded per-operator neighbour cache for correlated (PC) re-execution.
    /// Enabled only for read-only statements and only by the planner when this
    /// Expand sits inside a PatternComprehensionApply sub-plan: the same anchor
    /// person is expanded once per path relationship, so retries repeat the
    /// same edge scans and destination-label lookups. Entries are stored
    /// *after* dst_label_ids_ filtering, in original scan order.
    struct CachedNeighbor {
        VertexId dst_id;
        EdgeId edge_id;
        EdgeLabelId edge_label_id;
        bool physical_out;
    };
    static constexpr size_t kMaxCachedEdges = 1'000'000;
    static constexpr size_t kMaxCachedSources = 65536;
    /// A single supernode must not make the cache build a multi-megabyte
    /// vector before the global cap can reject it. Sources above this degree
    /// are not cached at all; the current chunk falls back to a direct scan.
    static constexpr size_t kMaxCachedEdgesPerSource = 16'384;
    bool neighbor_cache_enabled_ = false;
    bool neighbor_cache_disabled_ = false;
    size_t cached_edge_count_ = 0;
    std::unordered_map<VertexId, std::vector<CachedNeighbor>> neighbor_cache_;

    /// Destination-label membership memo for the forward-scan path of
    /// filterDstLabels. An Expand filters its input chunk by chunk; the scan
    /// path used to re-scan the whole label for every chunk (c11/SF1: 17 x
    /// 1,575 Company rows to keep 4,580 edges). The full vid set is stable only
    /// in a read-only statement, so only then is it scanned once and probed
    /// afterwards. Write statements may change labels while the operator runs,
    /// so they keep the per-chunk scan without caching. Only labels within the
    /// budget are memoised; larger labels keep the per-chunk scan.
    std::unordered_map<LabelId, std::unordered_set<VertexId>> label_scan_memo_;
    size_t label_scan_memo_vids_ = 0;
    /// Statement-level fact: only read-only statements may reuse a label's full
    /// vid set across chunks. Write plans skip the scan memo entirely.
    bool label_scan_memo_enabled_ = false;
    static constexpr size_t kMaxMemoisedLabelVids = 65'536;

    /// Bounded per-operator destination-label membership memo for the fetch
    /// path. The value is the final conjunction for this operator's fixed
    /// dst_label_ids_, not a query result; it lives only for this operator
    /// instance (thus only for the current query). It is enabled only for
    /// read-only statements so label membership is stable for the whole
    /// execution. Entries are charged to the query/global MemoryTracker.
    bool dst_label_memo_enabled_ = false;
    bool dst_label_memo_growth_stopped_ = false;
    bool dst_label_memo_memory_ready_ = false;
    size_t dst_label_memo_max_entries_ = 0;
    folly::F14FastMap<VertexId, uint8_t> dst_label_memo_;
    MemoryReservation dst_label_memo_memory_;
    uint64_t dst_label_memo_hits_ = 0;
    uint64_t label_fetch_lookups_ = 0;
    /// Memo budget, overridable per process so tests can force the uncached
    /// branch (that label then keeps the pre-memo per-chunk scan).
    static size_t maxMemoisedLabelVids();
    static std::atomic<uint64_t> cache_hit_count_;
    static std::atomic<uint64_t> label_fetch_count_;
    static std::atomic<uint64_t> label_scan_count_;
    static std::atomic<uint64_t> label_scan_memo_hit_count_;
    static std::atomic<uint64_t> label_fetch_lookup_count_;
    static std::atomic<uint64_t> label_fetch_memo_hit_count_;
    static std::atomic<uint64_t> label_fetch_memo_entry_count_;
    static std::atomic<uint64_t> label_fetch_memo_overflow_count_;
    static std::atomic<uint64_t> probe_fallback_count_;
    static std::atomic<uint64_t> output_chunk_count_;
    static std::atomic<uint64_t> output_budget_hit_count_;
    static std::atomic<uint64_t> global_max_output_chunk_rows_;
    static std::atomic<uint64_t> output_budget_legacy_fallback_count_;
};

} // namespace compute
} // namespace eugraph
