#pragma once

#include <cstddef>
#include <cstdlib>

namespace eugraph::config {

/// Runtime environment variables read by the server/query engine.
///
/// Names live here so operational knobs are discoverable in one place; the
/// canonical user-facing reference is
/// docs/reference/environment-variables.md.
inline constexpr const char* kEnvNumaBind = "EUGRAPH_NUMA_BIND";
inline constexpr const char* kEnvOpTrace = "EUGRAPH_OP_TRACE";
inline constexpr const char* kEnvIoTrace = "EUGRAPH_IO_TRACE";
inline constexpr const char* kEnvPlanDebug = "EUGRAPH_PLAN_DEBUG";
inline constexpr const char* kEnvPredDebug = "EUGRAPH_PRED_DEBUG";
inline constexpr const char* kEnvDplDebug = "EUGRAPH_DPL_DEBUG";
inline constexpr const char* kEnvOptimizerForceRbo = "EUGRAPH_OPTIMIZER_FORCE_RBO";
inline constexpr const char* kEnvDisableProbeRules = "EUGRAPH_DISABLE_PROBE_RULES";
/// Kill switch for the order-driven probe-join candidate (c9/a4 shape).
inline constexpr const char* kEnvOrderedProbeOff = "EUGRAPH_ORDERED_PROBE_OFF";
/// A/B diagnostic: disable the bound-destination Expand -> HashJoin candidate.
inline constexpr const char* kEnvBoundDstJoinOff = "EUGRAPH_BOUND_DST_JOIN_OFF";
/// Kill switch for the logical decorrelation of
/// Aggregate(..., count(post)) over OPTIONAL MATCH (a correlated LeftJoin).
inline constexpr const char* kEnvDecorrelateCountLeftJoinOff = "EUGRAPH_DECORRELATE_COUNT_LEFT_JOIN_OFF";
/// A/B diagnostic: disable the shared-prefix pattern-comprehension fork
/// candidate so the same binary can serve both plans in an interleaved run.
inline constexpr const char* kEnvSharedPrefixOff = "EUGRAPH_SHARED_PREFIX_OFF";
/// A/B diagnostic: disable the shared-anchor Expand chain reorder candidate.
inline constexpr const char* kEnvSharedAnchorExpandOff = "EUGRAPH_SHARED_ANCHOR_EXPAND_OFF";
/// A/B diagnostic: disable the fixed-chain destination-anchor candidate so the
/// same binary can serve both plans in an interleaved run.
inline constexpr const char* kEnvFixedChainAnchorOff = "EUGRAPH_FIXED_CHAIN_ANCHOR_OFF";
/// A/B diagnostic: disable the index-anchored VLE OR split candidate
/// (SplitVarlenOrByIndex) so the same binary serves both plans interleaved.
inline constexpr const char* kEnvVleOrSplitOff = "EUGRAPH_VLE_OR_SPLIT_OFF";
/// A/B diagnostic: disable the Top-N runtime boundary pushdown into the
/// producer (P9a). `1` = no descriptor is produced; the plan is byte-identical
/// to the pre-P9a plan. Design: docs/query/engine/operators/order-topn.md.
inline constexpr const char* kEnvTopNBoundaryOff = "EUGRAPH_TOPN_BOUNDARY_OFF";
/// A/B diagnostic: disable the destination-first VLE direction candidates
/// (GenerateVarLenDestinationAnchor / GenerateVarLenDestinationProbe) so the
/// same binary serves both plans interleaved. Design:
/// docs/query/engine/operators/vle.md.
inline constexpr const char* kEnvVleReverseOff = "EUGRAPH_VLE_REVERSE_OFF";
/// A/B diagnostic: disable the VLE length-only PathTopology optimization so
/// the same binary can compare full PathValue materialization against the
/// topology-only path. Results must be identical.
inline constexpr const char* kEnvVlePathTopologyOff = "EUGRAPH_VLE_PATH_TOPOLOGY_OFF";
/// A/B diagnostic: disable pushing path-node property predicates from a
/// top-level Filter (ALL over nodes(path)) into VarLenExpand.
inline constexpr const char* kEnvVlePathNodeFilterOff = "EUGRAPH_VLE_PATH_NODE_FILTER_OFF";
/// A/B diagnostic: disable pruning of a provably tautological path-node
/// pattern quantifier (`ALL(p IN nodes(path)/nodes(path)[1..-1] WHERE
/// EXISTS((p)-[:R]-()))`) above a VarLenExpand.
inline constexpr const char* kEnvVlePathPatternQuantifierOff = "EUGRAPH_VLE_PATH_PATTERN_QUANTIFIER_OFF";
/// A/B diagnostic: disable the VLE unique-endpoint pruning descriptor produced
/// for duplicate-insensitive DISTINCT aggregates. Results must be identical.
inline constexpr const char* kEnvVleEndpointPruneOff = "EUGRAPH_VLE_ENDPOINT_PRUNE_OFF";
/// A/B diagnostic: disable read-only batched adjacency prefetch for VLE root
/// source rows. Results must be identical.
inline constexpr const char* kEnvVleRootPrefetchOff = "EUGRAPH_VLE_ROOT_PREFETCH_OFF";
/// Source-row window per VLE root-adjacency prefetch batch.
inline constexpr const char* kEnvVleRootPrefetchRows = "EUGRAPH_VLE_ROOT_PREFETCH_ROWS";
inline constexpr std::size_t kDefaultVleRootPrefetchRows = 256;
/// A/B diagnostic: disable the normalization that removes a redundant DISTINCT
/// from count(DISTINCT endpoint) when an endpoint-pruned VLE and a grouped
/// unique key already prove the counted values unique per group.
inline constexpr const char* kEnvVleGroupedDistinctOff = "EUGRAPH_VLE_GROUPED_DISTINCT_OFF";
/// Diagnostic: log the shared-prefix rule's candidate/bail reasons.
inline constexpr const char* kEnvSharedPrefixDebug = "EUGRAPH_SHARED_PREFIX_DEBUG";
/// A/B diagnostic: disable the post-CBO endpoint-id hoisting
/// (`startNode(r).id` / `endNode(r).id` computed once per r).
inline constexpr const char* kEnvEndpointHoistOff = "EUGRAPH_ENDPOINT_HOIST_OFF";
/// A/B diagnostic: disable the explicit Project(EndpointRef) +
/// ProjectionExtract path for `startNode(r).p` / `endNode(r).p`; falls back to
/// the old prefetch path. Results must be identical.
inline constexpr const char* kEnvEndpointRefOff = "EUGRAPH_ENDPOINT_REF_OFF";
/// Coverage gate for the explicit-property-load migration. When set, any
/// expression that still needs the prefetch fallback throws instead of
/// silently reading through it. Used by tests/CI before deleting prefetch.
inline constexpr const char* kEnvPrefetchEnforce = "EUGRAPH_PREFETCH_ENFORCE";
/// Per-batch row budget for the shared-prefix fork's anchor spool. Exceeding it
/// fails the query fast instead of silently materialising an unbounded batch.
inline constexpr const char* kEnvForkSpoolMaxRows = "EUGRAPH_FORK_SPOOL_MAX_ROWS";
/// Per-candidate CBO cost trace (local cost, input cards, winner registration).
inline constexpr const char* kEnvCboTrace = "EUGRAPH_CBO_TRACE";
inline constexpr const char* kEnvLeftJoinBatch = "EUGRAPH_LJ_BATCH";
inline constexpr const char* kEnvSemiJoinBatch = "EUGRAPH_SJ_BATCH";
/// A/B diagnostic: disable the per-statement read-only EXISTS probe memo.
inline constexpr const char* kEnvSemiJoinProbeMemoOff = "EUGRAPH_SJ_PROBE_MEMO_OFF";
/// Per-operator cap for the EXISTS probe memo; 0/invalid falls back to the default.
inline constexpr const char* kEnvSemiJoinProbeMemoMaxEntries = "EUGRAPH_SJ_PROBE_MEMO_MAX_ENTRIES";
inline constexpr std::size_t kDefaultSemiJoinProbeMemoMaxEntries = 65536;
inline constexpr const char* kEnvCacheMaxEdgesPerSource = "EUGRAPH_CACHE_MAX_EDGES_PER_SOURCE";
inline constexpr const char* kEnvProbeMaxEdgesPerSource = "EUGRAPH_PROBE_MAX_EDGES_PER_SOURCE";
inline constexpr const char* kEnvProbeMaxCachedEdges = "EUGRAPH_PROBE_MAX_CACHED_EDGES";
inline constexpr const char* kEnvExpandInputRows = "EUGRAPH_EXPAND_INPUT_ROWS";
/// Per-Expand output-row budget. 0 disables the budget and restores the
/// pre-#354 behaviour (one output chunk per 128-row input slice). Design:
/// docs/query/engine/operators/expand.md.
inline constexpr const char* kEnvExpandOutputBudget = "EUGRAPH_EXPAND_OUTPUT_BUDGET";
/// How many buffered input rows one Expand scan batch processes. The input
/// slice cap (EUGRAPH_EXPAND_INPUT_ROWS) still bounds staging; this knob
/// amortises per-batch scan/filter work up to 4096 rows.
inline constexpr const char* kEnvExpandBatchRows = "EUGRAPH_EXPAND_BATCH_ROWS";
/// A/B diagnostic kill switch for the broadened full-edge-scan eligibility
/// (named sources and directed destination-label filters). When set, only the
/// pre-existing anonymous-source/no-destination-label shape is eligible.
inline constexpr const char* kEnvExpandEdgeScanExtOff = "EUGRAPH_EXPAND_EDGE_SCAN_EXT_OFF";
/// A/B diagnostic kill switch for ordinary Expand consuming an ancestor
/// LIMIT's row bound. The full-edge-scan path keeps its existing limit
/// handling; any non-empty value disables the new ordinary-path early stop.
inline constexpr const char* kEnvExpandLimitHintOff = "EUGRAPH_EXPAND_LIMIT_HINT_OFF";
/// A/B diagnostic kill switch for destination-property predicate pushdown into
/// Expand. `1`/`true` disables it; the default (unset) is enabled.
inline constexpr const char* kEnvExpandPredicatePushdownOff = "EUGRAPH_EXPAND_PREDICATE_PUSHDOWN_OFF";
/// A/B diagnostic kill switch for absorbing positive label predicates
/// (`v:Label`) into the source LabelScan / Expand destination label filter.
/// Unset keeps the candidate; any non-empty value disables it.
inline constexpr const char* kEnvLabelPredicatePushdownOff = "EUGRAPH_LABEL_PREDICATE_PUSHDOWN_OFF";
/// Runtime guard for pushed Expand predicates without selectivity statistics:
/// after this many rows have been sampled, a pass ratio above the threshold
/// disables the pre-filter for the remaining chunks.
inline constexpr const char* kEnvExpandPushdownGuardMin = "EUGRAPH_EXPAND_PUSHDOWN_GUARD_MIN";
/// Storage dispatch mode override for A/B runs: pool | inline | same.
inline constexpr const char* kEnvIoMode = "EUGRAPH_IO_MODE";
inline constexpr const char* kEnvLabelMemoMaxVids = "EUGRAPH_LABEL_MEMO_MAX_VIDS";
/// A/B diagnostic: disable the per-operator read-only destination-label
/// membership memo on the Expand fetch path. Any non-empty value restores the
/// pre-memo per-chunk fetch; results must be identical.
inline constexpr const char* kEnvExpandDstLabelMemoOff = "EUGRAPH_EXPAND_DST_LABEL_MEMO_OFF";
/// Per-Expand cap for the destination-label membership memo entries; each
/// entry is charged 64 bytes to the query/global memory tracker. 0/invalid
/// falls back to the default.
inline constexpr const char* kEnvExpandDstLabelMemoMaxEntries = "EUGRAPH_EXPAND_DST_LABEL_MEMO_MAX_ENTRIES";
inline constexpr std::size_t kDefaultExpandDstLabelMemoMaxEntries = 1'048'576;
/// A/B diagnostic: disable per-chunk / read-only query-lifetime deduplication
/// and zero-copy passthrough in ProjectionExtractPhysicalOp
/// (LoadVertexPropCoalesce / ConstructVertex). Any non-empty value restores
/// the legacy un-deduplicated path; results must be identical.
inline constexpr const char* kEnvPeCoalesceDedupOff = "EUGRAPH_PE_COALESCE_DEDUP_OFF";
/// A/B diagnostic: destination-label membership access path. `summary` keeps
/// the old vertex_summary lookup; the default probes the per-label forward
/// tables. Results must be identical.
inline constexpr const char* kEnvLabelMembershipPath = "EUGRAPH_LABEL_MEMBERSHIP_PATH";
/// A/B diagnostic: disable the label-aware/unique-index CBO statistics fixes
/// (default on). Used only to compare old and new plan estimates with the same
/// binary; it is not a query switch.
inline constexpr const char* kEnvCboStatsFixOff = "EUGRAPH_CBO_STATS_FIX_OFF";
/// A/B diagnostic: disable the second-round estimate fixes (NDV/label-aware
/// aggregate and distinct estimates, probe-join join-key selectivity and
/// multi-key equality join selectivity). Default on; the older CBO_STATS_FIX
/// switch remains the baseline for the earlier label-aware fixes.
inline constexpr const char* kEnvCboV2Off = "EUGRAPH_CBO_V2_OFF";
/// CorrelatedVertexProbe (pattern-comprehension anchor) cache/fallback knobs.
/// The defaults keep the 64K cache and the left-batch overflow fallback; the
/// legacy switch restores per-left-row right re-execution for A/B runs.
inline constexpr const char* kEnvCvpCacheMaxRows = "EUGRAPH_CVP_CACHE_MAX_ROWS";
inline constexpr const char* kEnvCvpMaxBufferedMatches = "EUGRAPH_CVP_MAX_BUFFERED_MATCHES";
inline constexpr const char* kEnvCvpLegacyFallback = "EUGRAPH_CVP_LEGACY_FALLBACK";
inline constexpr std::size_t kDefaultCvpCacheMaxRows = 65536;

/// Parse a positive decimal environment value; invalid/zero/empty falls back.
inline std::size_t envPositiveSize(const char* name, std::size_t fallback) {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0')
        return fallback;
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(value, &end, 10);
    if (end == value || end == nullptr || *end != '\0' || parsed == 0)
        return fallback;
    return static_cast<std::size_t>(parsed);
}

inline std::size_t cvpCacheMaxRows() {
    return envPositiveSize(kEnvCvpCacheMaxRows, kDefaultCvpCacheMaxRows);
}
inline constexpr const char* kEnvIndexBackfillBatch = "EUGRAPH_INDEX_BACKFILL_BATCH";
/// 构建 SCAN 前等待旧 schema pin 的上限（ms）；0/未设置 = 无限等待。
inline constexpr const char* kEnvIndexPinWaitTimeoutMs = "EUGRAPH_INDEX_PIN_WAIT_TIMEOUT_MS";
/// 通用 HashJoin 构建侧行数上限；0 表示由 planner 关闭 HashJoin（保守回退）。
inline constexpr const char* kEnvHashJoinMaxBuildRows = "EUGRAPH_HASH_JOIN_MAX_BUILD_ROWS";
/// A/B diagnostic: when set, disable the F14 HashJoin index and use the
/// legacy node-based std::unordered_map backend instead. Unset uses F14.
inline constexpr const char* kEnvHashJoinFlatOff = "EUGRAPH_HASH_JOIN_FLAT_OFF";
/// Server-level memory/spill configuration overrides (read at startup by
/// server_config.cpp; see docs/reference/environment-variables.md).
inline constexpr const char* kEnvQueryMemoryBytes = "EUGRAPH_QUERY_MEMORY_BYTES";
inline constexpr const char* kEnvGlobalQueryMemoryBytes = "EUGRAPH_GLOBAL_QUERY_MEMORY_BYTES";
inline constexpr const char* kEnvSpillDir = "EUGRAPH_SPILL_DIR";
inline constexpr const char* kEnvSpillMaxBytes = "EUGRAPH_SPILL_MAX_BYTES";
inline constexpr const char* kEnvSpillOff = "EUGRAPH_SPILL_OFF";
inline constexpr const char* kEnvPathCountCacheMaxEntries = "EUGRAPH_PATH_COUNT_CACHE_MAX_ENTRIES";
/// Default per-PathCount bounded cache entries for degree and destination-label
/// membership. Kept in one place so the optimizer's cache-fit eligibility and
/// the physical operator's default agree.
inline constexpr std::size_t kDefaultPathCountCacheEntries = 1U << 20U;
/// A/B diagnostic: disable fusing a destination-label-filtered final hop into
/// PathCount. The pre-existing unlabeled PathCount fusion is unaffected.
inline constexpr const char* kEnvPathCountLabeledOff = "EUGRAPH_PATH_COUNT_LABELED_OFF";
/// A/B diagnostic: disable typed entity storage for count/collect aggregate
/// arguments, forcing the generic Value columns and distinct sets.
inline constexpr const char* kEnvAggregateEntityTypedOff = "EUGRAPH_AGGREGATE_ENTITY_TYPED_OFF";

} // namespace eugraph::config
