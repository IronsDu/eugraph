#include "query/physical_plan/operator/expand_physical_op.hpp"

#include "common/config/env_vars.hpp"
#include "query/physical_plan/operator/property_value_convert.hpp"

#include "common/types/graph_types.hpp"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <stdexcept>

#include "query/dataset/cell_access.hpp"
#include "query/dataset/row.hpp"
#include <array>

namespace eugraph {
namespace compute {

std::atomic<uint64_t> ExpandPhysicalOp::cache_hit_count_{0};
std::atomic<uint64_t> ExpandPhysicalOp::label_fetch_count_{0};
std::atomic<uint64_t> ExpandPhysicalOp::label_scan_count_{0};
std::atomic<uint64_t> ExpandPhysicalOp::label_scan_memo_hit_count_{0};
std::atomic<uint64_t> ExpandPhysicalOp::label_fetch_lookup_count_{0};
std::atomic<uint64_t> ExpandPhysicalOp::label_fetch_memo_hit_count_{0};
std::atomic<uint64_t> ExpandPhysicalOp::label_fetch_memo_entry_count_{0};
std::atomic<uint64_t> ExpandPhysicalOp::label_fetch_memo_overflow_count_{0};
std::atomic<uint64_t> ExpandPhysicalOp::probe_fallback_count_{0};
std::atomic<uint64_t> ExpandPhysicalOp::output_chunk_count_{0};
std::atomic<uint64_t> ExpandPhysicalOp::output_budget_hit_count_{0};
std::atomic<uint64_t> ExpandPhysicalOp::global_max_output_chunk_rows_{0};
std::atomic<uint64_t> ExpandPhysicalOp::output_budget_legacy_fallback_count_{0};
std::atomic<uint64_t> ExpandPhysicalOp::pushed_dropped_count_{0};
std::atomic<uint64_t> ExpandPhysicalOp::pushed_disabled_count_{0};

uint64_t ExpandPhysicalOp::cacheHitCount() noexcept {
    return cache_hit_count_.load(std::memory_order_relaxed);
}

size_t ExpandPhysicalOp::maxCachedEdgesPerSource() {
    const char* env = std::getenv(config::kEnvCacheMaxEdgesPerSource);
    if (env == nullptr || *env == '\0')
        return kMaxCachedEdgesPerSource;
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(env, &end, 10);
    if (end == env || end == nullptr || *end != '\0' || parsed == 0)
        return kMaxCachedEdgesPerSource;
    return static_cast<size_t>(parsed);
}

void ExpandPhysicalOp::resetCacheHitCount() noexcept {
    cache_hit_count_.store(0, std::memory_order_relaxed);
}

namespace {
/// Conservative accounting estimate for one destination-label memo entry
/// (VertexId + byte result + F14 control bytes/allocator slack). The entry cap
/// is the hard bound; the MemoryReservation keeps the memo inside the
/// statement/global memory budget.
constexpr uint64_t kDstLabelMemoEntryBytes = 64;

size_t envBudget(const char* name, size_t fallback) {
    const char* env = std::getenv(name);
    if (env == nullptr || *env == '\0')
        return fallback;
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(env, &end, 10);
    if (end == env || end == nullptr || *end != '\0' || parsed == 0)
        return fallback;
    return static_cast<size_t>(parsed);
}
} // namespace

size_t ExpandPhysicalOp::maxProbeEdgesPerSource() {
    return envBudget(config::kEnvProbeMaxEdgesPerSource, kMaxProbeEdgesPerSource);
}

size_t ExpandPhysicalOp::maxProbeCachedEdges() {
    return envBudget(config::kEnvProbeMaxCachedEdges, kMaxProbeCachedEdges);
}

size_t ExpandPhysicalOp::maxMemoisedLabelVids() {
    return envBudget(config::kEnvLabelMemoMaxVids, kMaxMemoisedLabelVids);
}

void ExpandPhysicalOp::initDstLabelMemo(bool read_only) {
    if (!read_only || dst_label_ids_.empty())
        return;
    if (std::getenv(config::kEnvExpandDstLabelMemoOff) != nullptr)
        return;
    dst_label_memo_max_entries_ =
        config::envPositiveSize(config::kEnvExpandDstLabelMemoMaxEntries, config::kDefaultExpandDstLabelMemoMaxEntries);
    dst_label_memo_enabled_ = dst_label_memo_max_entries_ != 0;
}

void ExpandPhysicalOp::rememberDstLabelMemo(VertexId vid, uint8_t matched) {
    if (!dst_label_memo_enabled_ || dst_label_memo_growth_stopped_)
        return;
    if (dst_label_memo_.size() >= dst_label_memo_max_entries_) {
        dst_label_memo_growth_stopped_ = true;
        label_fetch_memo_overflow_count_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    if (!dst_label_memo_memory_ready_) {
        dst_label_memo_memory_ = MemoryReservation(memoryTracker(), 0, MemoryClass::Cache);
        dst_label_memo_memory_ready_ = true;
    }
    if (!dst_label_memo_memory_.tryGrow(kDstLabelMemoEntryBytes)) {
        dst_label_memo_growth_stopped_ = true;
        label_fetch_memo_overflow_count_.fetch_add(1, std::memory_order_relaxed);
        return;
    }
    auto [it, inserted] = dst_label_memo_.emplace(vid, matched != 0 ? 1 : 0);
    (void)it;
    if (inserted) {
        label_fetch_memo_entry_count_.fetch_add(1, std::memory_order_relaxed);
    } else {
        // Preserve exact accounting if the same destination is offered twice.
        dst_label_memo_memory_.shrink(kDstLabelMemoEntryBytes);
    }
}

size_t ExpandPhysicalOp::pushedGuardMinRows() {
    return envBudget(config::kEnvExpandPushdownGuardMin, 1024);
}

namespace {
/// Parse an optional byte/row budget where 0 is a meaningful "disabled"
/// value. Negative, malformed, or out-of-range values fall back to the
/// default instead of silently becoming 0 (which would disable the guard).
size_t envBudgetAllowZero(const char* name, size_t fallback, size_t maximum) {
    const char* env = std::getenv(name);
    if (env == nullptr || *env == '\0')
        return fallback;
    if (env[0] == '-')
        return fallback;
    char* end = nullptr;
    errno = 0;
    const unsigned long long parsed = std::strtoull(env, &end, 10);
    if (end == env || end == nullptr || *end != '\0' || errno == ERANGE)
        return fallback;
    if (parsed == 0)
        return 0;
    if (parsed > maximum)
        return fallback;
    return static_cast<size_t>(parsed);
}
} // namespace

size_t ExpandPhysicalOp::outputBudget() {
    constexpr size_t kDefaultOutputBudget = 131'072;
    constexpr size_t kMaxOutputBudget = 1'048'576;
    return envBudgetAllowZero(config::kEnvExpandOutputBudget, kDefaultOutputBudget, kMaxOutputBudget);
}

uint64_t ExpandPhysicalOp::pushedFilterDroppedCount() noexcept {
    return pushed_dropped_count_.load(std::memory_order_relaxed);
}

uint64_t ExpandPhysicalOp::pushedFilterDisabledCount() noexcept {
    return pushed_disabled_count_.load(std::memory_order_relaxed);
}

void ExpandPhysicalOp::resetPushedPredicateCounts() noexcept {
    pushed_dropped_count_.store(0, std::memory_order_relaxed);
    pushed_disabled_count_.store(0, std::memory_order_relaxed);
}

uint64_t ExpandPhysicalOp::labelFetchCount() noexcept {
    return label_fetch_count_.load(std::memory_order_relaxed);
}

uint64_t ExpandPhysicalOp::labelScanCount() noexcept {
    return label_scan_count_.load(std::memory_order_relaxed);
}

uint64_t ExpandPhysicalOp::labelScanMemoHitCount() noexcept {
    return label_scan_memo_hit_count_.load(std::memory_order_relaxed);
}

uint64_t ExpandPhysicalOp::labelFetchLookupCount() noexcept {
    return label_fetch_lookup_count_.load(std::memory_order_relaxed);
}

uint64_t ExpandPhysicalOp::labelFetchMemoHitCount() noexcept {
    return label_fetch_memo_hit_count_.load(std::memory_order_relaxed);
}

uint64_t ExpandPhysicalOp::labelFetchMemoEntryCount() noexcept {
    return label_fetch_memo_entry_count_.load(std::memory_order_relaxed);
}

uint64_t ExpandPhysicalOp::labelFetchMemoOverflowCount() noexcept {
    return label_fetch_memo_overflow_count_.load(std::memory_order_relaxed);
}

void ExpandPhysicalOp::resetLabelFilterCounts() noexcept {
    label_fetch_count_.store(0, std::memory_order_relaxed);
    label_scan_count_.store(0, std::memory_order_relaxed);
    label_scan_memo_hit_count_.store(0, std::memory_order_relaxed);
    label_fetch_lookup_count_.store(0, std::memory_order_relaxed);
    label_fetch_memo_hit_count_.store(0, std::memory_order_relaxed);
    label_fetch_memo_entry_count_.store(0, std::memory_order_relaxed);
    label_fetch_memo_overflow_count_.store(0, std::memory_order_relaxed);
}

uint64_t ExpandPhysicalOp::probeFallbackCount() noexcept {
    return probe_fallback_count_.load(std::memory_order_relaxed);
}

void ExpandPhysicalOp::resetProbeFallbackCount() noexcept {
    probe_fallback_count_.store(0, std::memory_order_relaxed);
}

uint64_t ExpandPhysicalOp::outputChunkCount() noexcept {
    return output_chunk_count_.load(std::memory_order_relaxed);
}

uint64_t ExpandPhysicalOp::outputBudgetHitCount() noexcept {
    return output_budget_hit_count_.load(std::memory_order_relaxed);
}

uint64_t ExpandPhysicalOp::maxOutputChunkRows() noexcept {
    return global_max_output_chunk_rows_.load(std::memory_order_relaxed);
}

uint64_t ExpandPhysicalOp::outputBudgetLegacyFallbackCount() noexcept {
    return output_budget_legacy_fallback_count_.load(std::memory_order_relaxed);
}

void ExpandPhysicalOp::resetOutputBudgetCounts() noexcept {
    output_chunk_count_.store(0, std::memory_order_relaxed);
    output_budget_hit_count_.store(0, std::memory_order_relaxed);
    global_max_output_chunk_rows_.store(0, std::memory_order_relaxed);
    output_budget_legacy_fallback_count_.store(0, std::memory_order_relaxed);
}

namespace {

EdgeId edgeIdFromValue(const Value& val) {
    if (std::holds_alternative<EdgeValuePtr>(val))
        return (*std::get<EdgeValuePtr>(val)).id;
    if (std::holds_alternative<EdgeKey>(val))
        return std::get<EdgeKey>(val).id;
    return INVALID_EDGE_ID;
}

template <typename T> int threeWayCompare(T left, T right) {
    return left < right ? -1 : (left > right ? 1 : 0);
}

/// Three-way compare with a literal, or nullopt when the runtime type is not
/// comparable to it. A type mismatch keeps the row for the upper Filter.
std::optional<int> compareToLiteral(const PropertyValue& value, const PropertyValue& literal) {
    if (const auto* vi = std::get_if<int64_t>(&value)) {
        if (const auto* li = std::get_if<int64_t>(&literal))
            return threeWayCompare(*vi, *li);
        if (const auto* ld = std::get_if<double>(&literal)) {
            if (std::isnan(*ld))
                return std::nullopt;
            return threeWayCompare(static_cast<double>(*vi), *ld);
        }
        return std::nullopt;
    }
    if (const auto* vd = std::get_if<double>(&value)) {
        if (std::isnan(*vd))
            return std::nullopt;
        if (const auto* li = std::get_if<int64_t>(&literal))
            return threeWayCompare(*vd, static_cast<double>(*li));
        if (const auto* ld = std::get_if<double>(&literal)) {
            if (std::isnan(*ld))
                return std::nullopt;
            return threeWayCompare(*vd, *ld);
        }
        return std::nullopt;
    }
    if (const auto* vb = std::get_if<bool>(&value)) {
        if (const auto* lb = std::get_if<bool>(&literal))
            return threeWayCompare(static_cast<int>(*vb), static_cast<int>(*lb));
        return std::nullopt;
    }
    return std::nullopt;
}

bool comparisonHolds(int comparison, optimizer::PredicateCompare op) {
    switch (op) {
    case optimizer::PredicateCompare::EQ:
        return comparison == 0;
    case optimizer::PredicateCompare::LT:
        return comparison < 0;
    case optimizer::PredicateCompare::LTE:
        return comparison <= 0;
    case optimizer::PredicateCompare::GT:
        return comparison > 0;
    case optimizer::PredicateCompare::GTE:
        return comparison >= 0;
    }
    return false;
}

/// True means the row may satisfy the Filter and must be kept. Missing
/// properties compare as null (drop); multiple coalesced values or a runtime
/// type mismatch are kept because only the upper Filter owns the full Cypher
/// semantics for those cases.
bool pushedPredicateKeeps(const std::vector<PropertyValue>& values,
                          const std::vector<optimizer::PushedComparison>& comparisons) {
    if (values.empty())
        return false;
    if (values.size() != 1) {
        return true;
    }
    for (const auto& comparison : comparisons) {
        auto ordering = compareToLiteral(values.front(), comparison.literal);
        if (!ordering)
            return true;
        if (!comparisonHolds(*ordering, comparison.op))
            return false;
    }
    return true;
}

const char* predicateSymbol(optimizer::PredicateCompare op) {
    switch (op) {
    case optimizer::PredicateCompare::EQ:
        return "=";
    case optimizer::PredicateCompare::LT:
        return "<";
    case optimizer::PredicateCompare::LTE:
        return "<=";
    case optimizer::PredicateCompare::GT:
        return ">";
    case optimizer::PredicateCompare::GTE:
        return ">=";
    }
    return "?";
}

std::string literalText(const PropertyValue& literal) {
    if (const auto* value = std::get_if<int64_t>(&literal))
        return std::to_string(*value);
    if (const auto* value = std::get_if<double>(&literal))
        return std::to_string(*value);
    if (const auto* value = std::get_if<bool>(&literal))
        return *value ? "true" : "false";
    return "<value>";
}

} // anonymous namespace

namespace {

constexpr size_t kDefaultExpandInputRows = 128;
/// With a live dynamic Top-N boundary, a huge output chunk delays the
/// boundary update. Cap the effective budget so the producer still emits
/// chunks the TopN can use to tighten its boundary (LIMIT early-stop guard).
constexpr size_t kTopNBoundaryFlushRows = 8'192;

/// Bound how many input rows one Expand call may process at once. This is the
/// main defence against a single wildly expanding hop materialising tens of
/// millions of rows inside one DataChunk; it is tunable for experiments.
size_t expandInputRows() {
    const char* env = std::getenv(config::kEnvExpandInputRows);
    if (env == nullptr || *env == '\0')
        return kDefaultExpandInputRows;
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(env, &end, 10);
    if (end == env || end == nullptr || *end != '\0' || parsed == 0)
        return kDefaultExpandInputRows;
    return static_cast<size_t>(std::min<unsigned long>(parsed, 4096));
}

/// Buffered rows per expansion scan batch. This is deliberately larger than
/// the 128-row staging slice: the input buffer keeps the staging memory bound,
/// while batching amortises per-batch scans/filters (the #354 effect).
constexpr size_t kDefaultExpandBatchRows = 1024;

size_t expandBatchRows() {
    const char* env = std::getenv(config::kEnvExpandBatchRows);
    if (env == nullptr || *env == '\0')
        return kDefaultExpandBatchRows;
    char* end = nullptr;
    const unsigned long parsed = std::strtoul(env, &end, 10);
    if (end == env || end == nullptr || *end != '\0' || parsed == 0)
        return kDefaultExpandBatchRows;
    return static_cast<size_t>(std::min<unsigned long>(parsed, 4096));
}

/// Copy a logical row range into a standalone flat chunk. This deliberately
/// materialises only the bounded input slice; it preserves values and NULLs
/// without depending on the source chunk's selection vector.
DataChunk sliceChunk(const DataChunk& chunk, size_t offset, size_t count) {
    DataChunk out;
    out.count = count;
    out.columns.reserve(chunk.columns.size());
    for (const auto& src : chunk.columns) {
        Column dst = Column::flat(src.type, count);
        for (size_t i = 0; i < count; ++i) {
            if (src.isNull(offset + i))
                dst.setNull(i);
            else
                dst.setValue(i, src.getValue(offset + i));
        }
        out.columns.push_back(std::move(dst));
    }
    out.sel = SelectionVector::identity(count);
    return out;
}

} // namespace

folly::coro::AsyncGenerator<DataChunk> ExpandPhysicalOp::slicedChild() {
    auto gen = child_->executeChunkTraced();
    const size_t batch_rows = expandInputRows();
    while (auto chunk = co_await gen.next()) {
        const size_t rows = chunk->numRows();
        if (rows == 0)
            continue;
        if (rows <= batch_rows) {
            co_yield std::move(*chunk);
            continue;
        }
        for (size_t offset = 0; offset < rows; offset += batch_rows)
            co_yield sliceChunk(*chunk, offset, std::min(batch_rows, rows - offset));
    }
}

std::string ExpandPhysicalOp::toString() const {
    std::string dir;
    switch (direction_) {
    case cypher::RelationshipDirection::LEFT_TO_RIGHT:
        dir = "OUT";
        break;
    case cypher::RelationshipDirection::RIGHT_TO_LEFT:
        dir = "IN";
        break;
    case cypher::RelationshipDirection::UNDIRECTED:
        dir = "ANY";
        break;
    }
    auto s = "Expand(src=" + src_var_ + ", dst=" + dst_var_;
    if (!edge_var_.empty())
        s += ", edge=" + edge_var_;
    if (full_edge_scan_ && !full_scan_labels_.empty() && !all_edge_labels_) {
        std::vector<EdgeLabelId> sorted_labels = full_scan_labels_;
        std::sort(sorted_labels.begin(), sorted_labels.end());
        s += ", labels=[";
        for (size_t i = 0; i < sorted_labels.size(); ++i) {
            if (i > 0)
                s += ",";
            s += std::to_string(sorted_labels[i]);
        }
        s += "]";
    } else if (all_edge_labels_ || !label_filters_.has_value()) {
        // Untyped `[]` (or a type set covering every edge label) is one
        // untyped adjacency scan at runtime; do not print an unstable list of
        // 15 catalog ids in the plan.
        s += ", labels=<any>";
    } else if (label_filters_->empty()) {
        s += ", labels=[]";
    } else {
        std::vector<EdgeLabelId> sorted_labels = *label_filters_;
        std::sort(sorted_labels.begin(), sorted_labels.end());
        s += ", labels=[";
        for (size_t i = 0; i < sorted_labels.size(); ++i) {
            if (i > 0)
                s += ",";
            s += std::to_string(sorted_labels[i]);
        }
        s += "]";
    }
    s += ", direction=" + dir + ")";
    if (dst_bound_)
        s += ", dst=bound";
    if (probe_bound_dst_)
        s += ", probe=set";
    return s;
}

std::string ExpandPhysicalOp::profileDetails() const {
    std::string details = toString();
    if (configured_output_budget_ != 0) {
        details += ", outputBudget=" + std::to_string(configured_output_budget_);
        details += ", effectiveBudget=" + std::to_string(effective_output_budget_);
        details += ", outputChunks=" + std::to_string(output_chunks_);
        details += ", budgetHits=" + std::to_string(output_budget_hits_);
        details += ", maxChunkRows=" + std::to_string(max_output_chunk_rows_);
    }
    if (limit_hint_.has_value())
        details += ", rowLimit=" + std::to_string(*limit_hint_);
    if (!dst_label_ids_.empty()) {
        details += std::string(", dstLabelMemo=") + (dst_label_memo_enabled_ ? "1" : "0");
        if (dst_label_memo_enabled_) {
            details += ", dstLabelMemoLimit=" + std::to_string(dst_label_memo_max_entries_);
            details += ", dstLabelMemoEntries=" + std::to_string(dst_label_memo_.size());
            details += ", dstLabelMemoHits=" + std::to_string(dst_label_memo_hits_);
            details += ", dstLabelMemoOverflow=" + std::string(dst_label_memo_growth_stopped_ ? "1" : "0");
        }
        details += ", labelFetchLookups=" + std::to_string(label_fetch_lookups_);
    }
    if (!topn_boundary_)
        return details;
    details += ", dynamicBoundary=" + topn_boundary_->label();
    details += ", dynamicBoundarySeen=" + std::to_string(topn_boundary_->seenRows());
    details += ", dynamicBoundaryRejected=" + std::to_string(topn_boundary_->rejectedRows());
    details += ", dynamicBoundaryUpdates=" + std::to_string(topn_boundary_->updates());
    details += std::string(", dynamicBoundaryDisabled=") + (topn_boundary_->guardDisabled() ? "1" : "0");
    return details;
}

folly::coro::Task<void> ExpandPhysicalOp::probeBoundDst(const DataChunk& chunk, size_t row_begin, size_t row_end,
                                                        const std::vector<VertexId>& row_src_ids,
                                                        std::vector<EdgeEntryScratch>& edges) {
    if (!label_filters_.has_value() || label_filters_->empty() || dst_col_idx_ < 0)
        co_return;
    // The destination is bound, so the stored edge runs from it to the source
    // when the pattern is `(src)<-[r]-(dst)` (Expand direction IN). Scan the
    // destination in that flipped direction; the edge set is identical to the
    // per-row source seek.
    const Direction scan_dir =
        (direction_ == cypher::RelationshipDirection::LEFT_TO_RIGHT) ? Direction::IN : Direction::OUT;

    std::vector<VertexId> miss_ids;
    std::unordered_set<VertexId> seen;
    for (size_t row = row_begin; row < row_end; ++row) {
        if (row_src_ids[row] == INVALID_VERTEX_ID)
            continue;
        const VertexId dst = columnVertexId(chunk.columns[dst_col_idx_], row);
        if (dst == INVALID_VERTEX_ID)
            continue;
        if (probe_cache_.find(dst) != probe_cache_.end() || probe_overflow_.find(dst) != probe_overflow_.end())
            continue;
        if (seen.insert(dst).second)
            miss_ids.push_back(dst);
    }

    // Freshly materialised adjacency for this chunk. A destination is kept only
    // after its whole adjacency was scanned; incomplete entries never reach the
    // probe set.
    std::unordered_map<VertexId, std::unordered_map<VertexId, std::vector<ProbeEdge>>> fresh;
    bool fresh_valid = false;
    if (!miss_ids.empty() && !probe_cache_disabled_) {
        std::unordered_map<VertexId, size_t> miss_index;
        miss_index.reserve(miss_ids.size() * 2);
        for (size_t i = 0; i < miss_ids.size(); ++i) {
            miss_index.emplace(miss_ids[i], i);
            fresh.emplace(miss_ids[i], std::unordered_map<VertexId, std::vector<ProbeEdge>>{});
        }
        std::vector<size_t> edge_counts(miss_ids.size(), 0);
        bool budget_exceeded = false;
        size_t fresh_total = 0;
        for (EdgeLabelId label : *label_filters_) {
            auto batch_gen = cancellable(store_.scanEdgesBatch(miss_ids, scan_dir, label));
            while (auto batch = co_await batch_gen.next()) {
                for (const auto& be : *batch) {
                    auto index_it = miss_index.find(be.src_id);
                    if (index_it == miss_index.end())
                        continue;
                    const size_t index = index_it->second;
                    if (++edge_counts[index] > maxProbeEdgesPerSource()) {
                        // Too large to materialise: this destination's rows
                        // fall back to exact seeks.
                        probe_overflow_.insert(be.src_id);
                        fresh.erase(be.src_id);
                        continue;
                    }
                    if (probe_cached_edge_count_ + ++fresh_total > maxProbeCachedEdges()) {
                        budget_exceeded = true;
                        break;
                    }
                    fresh[be.src_id][be.entry.neighbor_id].push_back(
                        {be.entry.neighbor_id, be.entry.edge_id, be.entry.edge_label_id});
                }
                if (budget_exceeded)
                    break;
            }
            if (budget_exceeded)
                break;
        }
        if (budget_exceeded) {
            for (VertexId id : miss_ids)
                probe_overflow_.insert(id);
            fresh.clear();
        } else {
            fresh_valid = true;
        }
    }

    const Direction seek_dir =
        (direction_ == cypher::RelationshipDirection::LEFT_TO_RIGHT) ? Direction::OUT : Direction::IN;
    std::vector<ISyncGraphDataStore::ExactEdgeQuery> fallback_queries;
    std::vector<size_t> fallback_rows;
    for (size_t row = row_begin; row < row_end; ++row) {
        const VertexId src_id = row_src_ids[row];
        if (src_id == INVALID_VERTEX_ID)
            continue;
        const VertexId dst = columnVertexId(chunk.columns[dst_col_idx_], row);
        if (dst == INVALID_VERTEX_ID)
            continue;
        const std::unordered_map<VertexId, std::vector<ProbeEdge>>* probe_set = nullptr;
        auto cached = probe_cache_.find(dst);
        if (cached != probe_cache_.end()) {
            probe_set = &cached->second;
        } else {
            auto materialised = fresh.find(dst);
            if (materialised != fresh.end())
                probe_set = &materialised->second;
        }
        if (!probe_set) {
            for (EdgeLabelId label : *label_filters_) {
                fallback_queries.push_back({src_id, seek_dir, label, dst});
                fallback_rows.push_back(row);
                probe_fallback_count_.fetch_add(1, std::memory_order_relaxed);
            }
            continue;
        }
        auto hit = probe_set->find(src_id);
        if (hit == probe_set->end())
            continue;
        for (const auto& entry : hit->second) {
            // The stored edge runs dst -> src for a RIGHT_TO_LEFT pattern and
            // src -> dst for LEFT_TO_RIGHT; EdgeKey must keep that physical
            // orientation (path rendering depends on it).
            edges.push_back({row, dst, entry.edge_id, entry.edge_label_id,
                             direction_ == cypher::RelationshipDirection::LEFT_TO_RIGHT});
        }
    }

    if (!fallback_queries.empty()) {
        auto edge_gen = cancellable(store_.scanEdgesExactBatch(fallback_queries));
        while (auto edge_batch = co_await edge_gen.next()) {
            for (const auto& hit : *edge_batch) {
                if (hit.query_index >= fallback_rows.size())
                    continue;
                const auto& entry = hit.entry;
                edges.push_back({fallback_rows[hit.query_index], entry.neighbor_id, entry.edge_id, entry.edge_label_id,
                                 seek_dir == Direction::OUT});
            }
        }
    }

    if (fresh_valid && !fresh.empty()) {
        size_t fresh_edges = 0;
        for (const auto& [_, neighbours] : fresh)
            for (const auto& [__, list] : neighbours)
                fresh_edges += list.size();
        if (probe_cache_.size() + fresh.size() <= kMaxProbeCachedSources) {
            probe_cached_edge_count_ += fresh_edges;
            for (auto& [id, neighbours] : fresh)
                probe_cache_.emplace(id, std::move(neighbours));
        } else {
            // Keep the current chunk's data (above) but do not retain it; later
            // chunks seek exactly rather than rescanning every time.
            for (const auto& [id, _] : fresh)
                probe_overflow_.insert(id);
        }
    }
}

DataChunk ExpandPhysicalOp::buildOutputChunk(const DataChunk& chunk, const std::vector<VertexId>& row_src_ids,
                                             const EdgeEntryScratch* edges, size_t edge_count) {
    const size_t input_cols = chunk.numColumns();
    DataChunk output;
    output.columns.reserve(output_types_.size());

    // Input columns: DICTIONARY sharing the input buffer / slice buffer. The
    // buffered path deliberately keeps one flat backing store per buffer, so a
    // chunk spanning multiple input slices still shares exactly one buffer.
    for (size_t c = 0; c < input_cols; ++c) {
        const auto& src_col = chunk.columns[c];
        if ((src_col.form == VectorForm::FLAT || src_col.form == VectorForm::DICTIONARY) && src_col.buffer) {
            SelectionVector mapped;
            mapped.is_identity = false;
            mapped.indices.reserve(edge_count);
            for (size_t i = 0; i < edge_count; ++i) {
                const uint32_t physical = static_cast<uint32_t>(edges[i].src_row);
                if (src_col.form == VectorForm::DICTIONARY)
                    mapped.indices.push_back(src_col.dict_sel[physical]);
                else
                    mapped.indices.push_back(physical);
            }
            mapped.count = edge_count;
            output.columns.push_back(Column::dict(src_col.buffer, mapped));
        } else if (src_col.form == VectorForm::CONSTANT) {
            output.columns.push_back(Column::constant(src_col.constant_value));
        } else {
            output.columns.push_back(Column::flat(src_col.type, edge_count));
        }
    }

    // New columns: FLAT (dst vertex, edge).
    for (size_t c = input_cols; c < output_types_.size(); ++c)
        output.columns.push_back(Column::flat(output_types_[c].kind, edge_count));

    // Fill new columns directly into their typed buffers. This used to go
    // through Value + Column::setValue per edge, which dominated Expand on
    // c5/c9/c14 (100k+ rows); the topology columns are fixed-layout.
    const bool append_edge = !edge_bound_ && !edge_var_.empty();
    const bool append_dst = !dst_bound_ && !dst_var_.empty();
    const size_t edge_col_idx = input_cols;
    const size_t dst_col_idx = append_edge ? input_cols + 1 : input_cols;

    VertexRef* dst_data = nullptr;
    EdgeKey* edge_data = nullptr;
    if (append_dst && dst_col_idx < output.columns.size())
        dst_data = output.columns[dst_col_idx].buffer->vertex_ref_data.data();
    if (append_edge && edge_col_idx < output.columns.size())
        edge_data = output.columns[edge_col_idx].buffer->edge_key_data.data();

    for (size_t i = 0; i < edge_count; ++i) {
        const auto& e = edges[i];
        if (append_dst)
            dst_data[i] = VertexRef{e.dst_id};
        if (append_edge) {
            const VertexId sid = row_src_ids[e.src_row];
            // EdgeKey.src_id / dst_id must reflect the physically stored edge
            // direction so path rendering (`<-[:T]-` vs `-[:T]->`) is correct
            // for undirected traversals. For Direction::IN hits during an
            // UNDIRECTED scan, the physical src is the neighbor.
            const VertexId physical_src = e.physical_out ? sid : e.dst_id;
            const VertexId physical_dst = e.physical_out ? e.dst_id : sid;
            edge_data[i] = EdgeKey{e.edge_id, physical_src, physical_dst, e.edge_label_id};
        }
    }
    output.count = edge_count;
    return output;
}

VertexId ExpandPhysicalOp::srcIdAt(const DataChunk& chunk, size_t row) const {
    VertexId src_id = INVALID_VERTEX_ID;
    if (src_col_idx_ >= 0 && static_cast<size_t>(src_col_idx_) < chunk.numColumns()) {
        const Value& val = chunk.columns[src_col_idx_].getValue(row);
        if (std::holds_alternative<VertexValuePtr>(val))
            src_id = (*std::get<VertexValuePtr>(val)).id;
        else if (std::holds_alternative<VertexRef>(val))
            src_id = std::get<VertexRef>(val).id;
        else if (std::holds_alternative<int64_t>(val))
            src_id = static_cast<VertexId>(std::get<int64_t>(val));
    }
    return src_id;
}

void ExpandPhysicalOp::appendSliceToBuffer(const DataChunk& slice, DataChunk& buffer,
                                           std::vector<VertexId>& buffer_src_ids) {
    const size_t rows = slice.numRows();
    if (rows == 0)
        return;
    const size_t cols = slice.numColumns();
    if (buffer.columns.empty()) {
        buffer.columns.reserve(cols);
        for (size_t c = 0; c < cols; ++c)
            buffer.columns.push_back(Column::flat(slice.columns[c].type));
    }
    if (buffer.columns.size() != cols)
        throw std::runtime_error("Expand input buffer: column count changed mid-stream");

    const size_t base = buffer.count;
    const size_t needed = base + rows;
    for (size_t c = 0; c < cols; ++c) {
        Column& dst = buffer.columns[c];
        const Column& src = slice.columns[c];
        if (dst.type != src.type)
            throw std::runtime_error("Expand input buffer: column type changed mid-stream");
        // reserve() grows typed payloads + validity bitmap in one place; the
        // fast path then copies the typed payload without constructing a Value.
        dst.buffer->reserve(needed);
        for (size_t i = 0; i < rows; ++i) {
            const size_t dst_row = base + i;
            if (dst.copyValueFrom(src, i, dst_row))
                continue;
            // DICTIONARY/CONSTANT/ANY-ish sources: preserve the legacy
            // getValue/setValue semantics. Only cheap typed columns reach this
            // path because STRING/ANY input schemas fall back to legacy up
            // front (see executeChunk).
            if (src.isNull(i))
                dst.setNull(dst_row);
            else
                dst.setValue(dst_row, src.getValue(i));
        }
    }
    buffer.count = needed;
    buffer.sel = SelectionVector::identity(needed);
    buffer_src_ids.resize(needed, INVALID_VERTEX_ID);
    for (size_t i = 0; i < rows; ++i)
        buffer_src_ids[base + i] = srcIdAt(slice, i);
}

size_t ExpandPhysicalOp::effectiveOutputBudget() const {
    size_t budget = configured_output_budget_;
    if (budget == 0)
        return 0;
    if (topn_boundary_ && budget > kTopNBoundaryFlushRows)
        budget = kTopNBoundaryFlushRows;
    return budget;
}

folly::coro::AsyncGenerator<DataChunk> ExpandPhysicalOp::executeChunkLegacy() {
    auto child_gen = cancellable(slicedChild());
    std::vector<VertexId> row_src_ids;
    std::vector<EdgeEntryScratch> edges;
    const std::optional<size_t> limit =
        std::getenv(config::kEnvExpandLimitHintOff) == nullptr ? limit_hint_ : std::nullopt;
    size_t emitted = 0;
    while (auto chunk = co_await child_gen.next()) {
        const size_t rows = chunk->numRows();
        if (rows == 0)
            continue;
        row_src_ids.resize(rows);
        for (size_t row = 0; row < rows; ++row)
            row_src_ids[row] = srcIdAt(*chunk, row);
        edges.clear();
        co_await expandInputRange(*chunk, 0, rows, row_src_ids, edges);
        if (edges.empty())
            continue;
        if (!limit.has_value()) {
            co_yield buildOutputChunk(*chunk, row_src_ids, edges.data(), edges.size());
            continue;
        }
        if (emitted >= *limit)
            co_return;
        const size_t take = std::min(edges.size(), *limit - emitted);
        if (take == 0)
            co_return;
        co_yield buildOutputChunk(*chunk, row_src_ids, edges.data(), take);
        emitted += take;
        if (emitted >= *limit)
            co_return;
    }
}

folly::coro::AsyncGenerator<DataChunk> ExpandPhysicalOp::executeChunk() {
    configured_output_budget_ = outputBudget();
    effective_output_budget_ = effectiveOutputBudget();

    if (full_edge_scan_) {
        size_t remaining_rows = limit_hint_.value_or(std::numeric_limits<size_t>::max());
        for (EdgeLabelId lid : full_scan_labels_) {
            if (remaining_rows == 0)
                break;
            std::vector<ISyncGraphDataStore::EdgeTypeIndexEntry> edge_entries;
            auto edge_gen = cancellable(store_.scanEdgesByType(lid, std::nullopt, std::nullopt, edge_entries));
            while (remaining_rows > 0) {
                auto edge_batch = co_await edge_gen.next();
                if (!edge_batch.has_value())
                    break;
                if (!dst_label_ids_.empty()) {
                    // Directed OUT full-edge-scan with a destination label.
                    // Eligibility is decided by optimizer/analysis; this only
                    // executes the already-selected destination-label filter
                    // on the physical destination of each edge.
                    std::vector<EdgeEntryScratch> filtered;
                    filtered.reserve(edge_batch->size());
                    for (size_t i = 0; i < edge_batch->size(); ++i) {
                        const auto& e = (*edge_batch)[i];
                        filtered.push_back({i, e.dst_vertex_id, e.edge_id, lid, true});
                    }
                    co_await filterDstLabels(filtered);
                    if (filtered.empty())
                        continue;
                    const size_t n = std::min(filtered.size(), remaining_rows);
                    DataChunk out;
                    out.count = n;
                    out.addColumn(output_types_[0].kind);
                    out.addColumn(binder::BoundTypeKind::EDGE_KEY);
                    out.addColumn(binder::BoundTypeKind::VERTEX_REF);
                    out.columns[0].reserve(n);
                    out.columns[1].reserve(n);
                    out.columns[2].reserve(n);
                    auto* src_data = out.columns[0].buffer->vertex_ref_data.data();
                    auto* edge_data = out.columns[1].buffer->edge_key_data.data();
                    auto* dst_data = out.columns[2].buffer->vertex_ref_data.data();
                    for (size_t i = 0; i < n; ++i) {
                        const auto& e = (*edge_batch)[filtered[i].src_row];
                        src_data[i] = VertexRef(e.src_vertex_id);
                        edge_data[i] = EdgeKey(e.edge_id, e.src_vertex_id, e.dst_vertex_id, lid);
                        dst_data[i] = VertexRef(e.dst_vertex_id);
                    }
                    remaining_rows = (remaining_rows > n) ? remaining_rows - n : 0;
                    co_yield std::move(out);
                    if (remaining_rows == 0)
                        break;
                    continue;
                }
                const size_t n = std::min(edge_batch->size(), remaining_rows);
                DataChunk out;
                out.count = n;
                out.addColumn(output_types_[0].kind);             // src vertex reference
                out.addColumn(binder::BoundTypeKind::EDGE_KEY);   // edge
                out.addColumn(binder::BoundTypeKind::VERTEX_REF); // dst
                out.columns[0].reserve(n);
                out.columns[1].reserve(n);
                out.columns[2].reserve(n);
                auto* src_data = out.columns[0].buffer->vertex_ref_data.data();
                auto* edge_data = out.columns[1].buffer->edge_key_data.data();
                auto* dst_data = out.columns[2].buffer->vertex_ref_data.data();
                for (size_t i = 0; i < n; ++i) {
                    const auto& e = (*edge_batch)[i];
                    src_data[i] = VertexRef(e.src_vertex_id);
                    edge_data[i] = EdgeKey(e.edge_id, e.src_vertex_id, e.dst_vertex_id, lid);
                    dst_data[i] = VertexRef(e.dst_vertex_id);
                }
                remaining_rows = (remaining_rows > n) ? remaining_rows - n : 0;
                co_yield std::move(out);

                if (remaining_rows == 0)
                    break;

                if (direction_ != cypher::RelationshipDirection::UNDIRECTED)
                    continue;

                // UNDIRECTED semantics: an asymmetric edge matches once from
                // each endpoint. The type index stores the physical direction
                // only, so emit a reversed copy for every non-self edge.
                size_t reverse_count = 0;
                for (size_t i = 0; i < n; ++i) {
                    if ((*edge_batch)[i].src_vertex_id != (*edge_batch)[i].dst_vertex_id)
                        ++reverse_count;
                }
                if (reverse_count == 0) {
                    if (remaining_rows == 0)
                        break;
                    continue;
                }

                DataChunk reverse;
                reverse.count = reverse_count;
                reverse.addColumn(output_types_[0].kind);
                reverse.addColumn(binder::BoundTypeKind::EDGE_KEY);
                reverse.addColumn(binder::BoundTypeKind::VERTEX_REF);
                reverse.columns[0].reserve(reverse_count);
                reverse.columns[1].reserve(reverse_count);
                reverse.columns[2].reserve(reverse_count);
                auto* rsrc_data = reverse.columns[0].buffer->vertex_ref_data.data();
                auto* redge_data = reverse.columns[1].buffer->edge_key_data.data();
                auto* rdst_data = reverse.columns[2].buffer->vertex_ref_data.data();
                size_t w = 0;
                for (size_t i = 0; i < n; ++i) {
                    const auto& e = (*edge_batch)[i];
                    if (e.src_vertex_id == e.dst_vertex_id)
                        continue;
                    rsrc_data[w] = VertexRef(e.dst_vertex_id);
                    // Keep the physically stored edge direction in the key.
                    // The reversed row is expressed by src/dst columns above;
                    // path rendering compares the node sequence with this
                    // physical key to choose `<-[:T]-` vs `-[:T]->`.
                    redge_data[w] = EdgeKey(e.edge_id, e.src_vertex_id, e.dst_vertex_id, lid);
                    rdst_data[w] = VertexRef(e.src_vertex_id);
                    ++w;
                }
                remaining_rows = (remaining_rows > reverse_count) ? remaining_rows - reverse_count : 0;
                co_yield std::move(reverse);
                if (remaining_rows == 0)
                    break;
            }
        }
        co_return;
    }

    const std::optional<size_t> output_limit =
        std::getenv(config::kEnvExpandLimitHintOff) == nullptr ? limit_hint_ : std::nullopt;
    const size_t slice_rows = expandInputRows();
    // A small LIMIT should not expand a whole input slice before yielding its
    // first row. Larger limits keep the normal batch trigger and only shrink
    // the output budget, so batching throughput is unchanged.
    const bool incremental_limit = output_limit.has_value() && *output_limit <= slice_rows;
    if (output_limit.has_value() && effective_output_budget_ > 0)
        effective_output_budget_ = std::min(effective_output_budget_, std::max<size_t>(*output_limit, 1));

    // The buffer copies each input row once, so it only pays off when the
    // per-chunk saving (fewer scans/output chunks) dominates that copy. A
    // STRING passthrough would be deep-copied per row, and very wide rows
    // (8+ pass-through columns, e.g. the allShortestPaths path bindings in
    // c14) spend more on the copy than they save. Keep the pre-#354 slicing
    // path for both. ANY is buffered: its non-string alternatives are handles
    // (vertex/edge/path/list/map/bytes) and its string alternative is bounded
    // by the output-row budget.
    constexpr size_t kMaxBufferedInputColumns = 8;
    bool legacy_input = input_schema_.size() >= kMaxBufferedInputColumns;
    const size_t input_cols = std::min(input_schema_.size(), output_types_.size());
    for (size_t c = 0; !legacy_input && c < input_cols; ++c) {
        if (output_types_[c].kind == binder::BoundTypeKind::STRING) {
            legacy_input = true;
            break;
        }
    }
    if (configured_output_budget_ == 0 || legacy_input) {
        if (configured_output_budget_ != 0)
            output_budget_legacy_fallback_count_.fetch_add(1, std::memory_order_relaxed);
        auto legacy = executeChunkLegacy();
        while (auto chunk = co_await legacy.next())
            co_yield std::move(*chunk);
        co_return;
    }

    const size_t budget = effective_output_budget_;
    const size_t batch_rows =
        incremental_limit ? std::max<size_t>(*output_limit, 1) : std::max(expandBatchRows(), slice_rows);
    const size_t buffer_cap = std::max({budget, batch_rows, slice_rows, size_t{1}});
    auto child_gen = cancellable(slicedChild());
    DataChunk input_buffer;
    std::vector<VertexId> buffer_src_ids;
    std::vector<EdgeEntryScratch> group_edges;
    std::vector<EdgeEntryScratch> pending;
    size_t pending_start = 0;
    size_t unexpanded_begin = 0;
    size_t remaining_limit = output_limit.value_or(std::numeric_limits<size_t>::max());
    const auto limit_reached = [&]() { return output_limit.has_value() && remaining_limit == 0; };

    auto pending_count = [&]() { return pending.size() - pending_start; };
    auto compact_pending = [&]() {
        if (pending_start == 0)
            return;
        if (pending_start == pending.size()) {
            pending.clear();
            pending_start = 0;
            return;
        }
        if (pending_start >= 1024 && pending_start * 2 >= pending.size()) {
            pending.erase(pending.begin(), pending.begin() + static_cast<std::ptrdiff_t>(pending_start));
            pending_start = 0;
        }
    };
    auto emit = [&](size_t count) -> DataChunk {
        if (output_limit.has_value()) {
            count = std::min(count, remaining_limit);
            remaining_limit -= count;
        }
        DataChunk out = buildOutputChunk(input_buffer, buffer_src_ids, pending.data() + pending_start, count);
        pending_start += count;
        ++output_chunks_;
        max_output_chunk_rows_ = std::max(max_output_chunk_rows_, count);
        output_chunk_count_.fetch_add(1, std::memory_order_relaxed);
        uint64_t previous = global_max_output_chunk_rows_.load(std::memory_order_relaxed);
        while (static_cast<uint64_t>(count) > previous &&
               !global_max_output_chunk_rows_.compare_exchange_weak(previous, static_cast<uint64_t>(count))) {}
        return out;
    };

    // Expand [begin, end) of the buffered input and append the filtered edges
    // to `pending`, flushing row-atomic budget chunks. A coroutine generator
    // keeps the co_yield logic in one place: the normal batch path, the
    // buffer-cap path and the child-end path all consume the same block.
    auto expand_and_append = [&](size_t begin, size_t end) -> folly::coro::AsyncGenerator<DataChunk> {
        group_edges.clear();
        co_await expandInputRange(input_buffer, begin, end, buffer_src_ids, group_edges);

        // Prefer row-atomic chunks: a row's edges stay together, and a row
        // larger than the budget becomes one (documented) oversized chunk.
        // If a batch's edges are not row-ordered (rare: one source id repeated
        // across input rows), fall back to exact budget prefixes so memory is
        // still bounded; no row is ever dropped.
        const bool ordered =
            std::is_sorted(group_edges.begin(), group_edges.end(),
                           [](const EdgeEntryScratch& a, const EdgeEntryScratch& b) { return a.src_row < b.src_row; });
        if (ordered) {
            size_t i = 0;
            while (i < group_edges.size()) {
                if (limit_reached())
                    co_return;
                const size_t row = group_edges[i].src_row;
                size_t j = i + 1;
                while (j < group_edges.size() && group_edges[j].src_row == row)
                    ++j;
                const size_t run = j - i;
                if (pending_count() > 0 && pending_count() + run > budget) {
                    co_yield emit(pending_count());
                    compact_pending();
                    if (limit_reached())
                        co_return;
                }
                pending.insert(pending.end(), group_edges.begin() + static_cast<std::ptrdiff_t>(i),
                               group_edges.begin() + static_cast<std::ptrdiff_t>(j));
                i = j;
                if (pending_count() >= budget) {
                    co_yield emit(pending_count());
                    ++output_budget_hits_;
                    output_budget_hit_count_.fetch_add(1, std::memory_order_relaxed);
                    compact_pending();
                    if (limit_reached())
                        co_return;
                }
            }
        } else {
            pending.insert(pending.end(), group_edges.begin(), group_edges.end());
            while (pending_count() >= budget) {
                if (limit_reached())
                    co_return;
                co_yield emit(budget);
                ++output_budget_hits_;
                output_budget_hit_count_.fetch_add(1, std::memory_order_relaxed);
                compact_pending();
                if (limit_reached())
                    co_return;
            }
        }
    };

    auto flush_pending_all = [&]() -> folly::coro::AsyncGenerator<DataChunk> {
        while (pending_count() > 0) {
            if (limit_reached())
                co_return;
            const size_t n = std::min(pending_count(), budget);
            co_yield emit(n);
            compact_pending();
            if (limit_reached())
                co_return;
        }
    };

    auto reset_buffer = [&]() {
        input_buffer = DataChunk{};
        buffer_src_ids.clear();
        unexpanded_begin = 0;
    };

    while (auto slice = co_await child_gen.next()) {
        const size_t rows = slice->numRows();
        if (rows == 0)
            continue;
        if (limit_reached())
            co_return;

        if (input_buffer.count + rows > buffer_cap) {
            if (unexpanded_begin < input_buffer.count) {
                auto chunks = expand_and_append(unexpanded_begin, input_buffer.count);
                while (auto chunk = co_await chunks.next())
                    co_yield std::move(*chunk);
                unexpanded_begin = input_buffer.count;
                if (limit_reached())
                    co_return;
            }
            auto chunks = flush_pending_all();
            while (auto chunk = co_await chunks.next())
                co_yield std::move(*chunk);
            if (limit_reached())
                co_return;
            reset_buffer();
        }

        appendSliceToBuffer(*slice, input_buffer, buffer_src_ids);

        if (incremental_limit) {
            while (unexpanded_begin < input_buffer.count && !limit_reached()) {
                const size_t end = std::min(input_buffer.count, unexpanded_begin + batch_rows);
                auto chunks = expand_and_append(unexpanded_begin, end);
                while (auto chunk = co_await chunks.next())
                    co_yield std::move(*chunk);
                unexpanded_begin = end;
            }
            if (limit_reached())
                co_return;
        } else if (input_buffer.count - unexpanded_begin >= batch_rows || input_buffer.count >= buffer_cap) {
            auto chunks = expand_and_append(unexpanded_begin, input_buffer.count);
            while (auto chunk = co_await chunks.next())
                co_yield std::move(*chunk);
            unexpanded_begin = input_buffer.count;
            if (limit_reached())
                co_return;
        }

        // Every edge referencing the buffer is now pending and will be emitted
        // before the buffer is dropped. Drop it at the cap so one buffer stays
        // bounded; when pending is empty we can reset even below the cap.
        if (input_buffer.count >= buffer_cap || (unexpanded_begin == input_buffer.count && pending_count() == 0)) {
            auto chunks = flush_pending_all();
            while (auto chunk = co_await chunks.next())
                co_yield std::move(*chunk);
            if (limit_reached())
                co_return;
            reset_buffer();
        }
    }

    if (limit_reached())
        co_return;
    if (unexpanded_begin < input_buffer.count) {
        auto chunks = expand_and_append(unexpanded_begin, input_buffer.count);
        while (auto chunk = co_await chunks.next())
            co_yield std::move(*chunk);
        unexpanded_begin = input_buffer.count;
        if (limit_reached())
            co_return;
    }
    auto chunks = flush_pending_all();
    while (auto chunk = co_await chunks.next())
        co_yield std::move(*chunk);
}

folly::coro::Task<void> ExpandPhysicalOp::expandInputRange(const DataChunk& chunk, size_t row_begin, size_t row_end,
                                                           const std::vector<VertexId>& row_src_ids,
                                                           std::vector<EdgeEntryScratch>& edges) {
    const size_t input_rows = row_end - row_begin;
    auto dir = Direction::OUT;
    if (direction_ == cypher::RelationshipDirection::RIGHT_TO_LEFT) {
        dir = Direction::IN;
    } else if (direction_ == cypher::RelationshipDirection::UNDIRECTED) {
        dir = Direction::BOTH;
    }
    // For UNDIRECTED, we split BOTH into OUT then IN scans so each EdgeKey
    // carries the physical src/dst of the stored edge. Scanning both lists
    // in one call (Direction::BOTH) merges entries without per-edge
    // direction info, forcing Expand to guess and producing wrong path
    // rendering (<-[:T]- vs -[:T]->) for undirected traversals.
    bool split_undirected = (dir == Direction::BOTH);

    std::vector<std::optional<EdgeLabelId>> scan_filters;
    bool collapse_label_scans = false;
    std::unordered_set<EdgeLabelId> collapsed_labels;
    if (!label_filters_.has_value()) {
        scan_filters.push_back(std::nullopt);
    } else {
        // Multiple edge-label prefixes cost one search_near per label per
        // source. For an anonymous `[]` (or a multi-label pattern) that is
        // 15x the necessary storage calls: one unprefixed prefix scans the
        // same adjacency range once. Collapse to a single scan and filter the
        // returned entries by the allowed-label set in memory.
        // Keep the per-label form when the destination is bound: the exact
        // {src}{dir}{label}{neighbor} seek below is the only path that filters
        // a same-variable endpoint correctly. Collapsing to an unprefixed scan
        // would bypass it.
        if (label_filters_->size() >= 2 && !dst_bound_) {
            collapse_label_scans = true;
            for (auto lid : *label_filters_)
                collapsed_labels.insert(lid);
            scan_filters.push_back(std::nullopt);
        } else {
            for (auto lid : *label_filters_)
                scan_filters.push_back(lid);
        }
    }
    auto edge_label_allowed = [&](EdgeLabelId lid) {
        return !collapse_label_scans || collapsed_labels.find(lid) != collapsed_labels.end();
    };

    const size_t input_cols = chunk.numColumns();
    edges.clear();

    auto scanOneDirection = [&](VertexId src_id, size_t src_row, Direction scan_dir) -> folly::coro::Task<void> {
        if (dst_bound_ && !edge_bound_ && !scan_filters.empty() &&
            std::all_of(scan_filters.begin(), scan_filters.end(),
                        [](const std::optional<EdgeLabelId>& f) { return f.has_value(); })) {
            // Correlated chain endpoint: the destination is already known,
            // so seek the exact `{src}{dir}{label}{neighbor}` entry instead
            // of scanning every edge of the source and filtering it out.
            const VertexId bound = columnVertexId(chunk.columns[dst_col_idx_], src_row);
            if (bound == INVALID_VERTEX_ID)
                co_return;
            for (const auto& label_filter : scan_filters) {
                auto edge_gen =
                    cancellable(store_.scanEdgesExact(src_id, scan_dir, *label_filter, bound, edge_scratch_));
                while (auto edge_batch = co_await edge_gen.next()) {
                    for (const auto& entry : *edge_batch) {
                        const bool phy_out = (scan_dir == Direction::OUT);
                        edges.push_back({src_row, entry.neighbor_id, entry.edge_id, entry.edge_label_id, phy_out});
                    }
                }
            }
            co_return;
        }
        for (const auto& label_filter : scan_filters) {
            auto edge_gen = cancellable(store_.scanEdges(src_id, scan_dir, label_filter, edge_scratch_));
            while (auto edge_batch = co_await edge_gen.next()) {
                for (const auto& entry : *edge_batch) {
                    if (!edge_label_allowed(entry.edge_label_id))
                        continue;
                    if (edge_bound_) {
                        const Value& eval = chunk.columns[edge_col_idx_].getValue(src_row);
                        if (edgeIdFromValue(eval) != entry.edge_id)
                            continue;
                    }
                    bool phy_out = (scan_dir == Direction::OUT);
                    edges.push_back({src_row, entry.neighbor_id, entry.edge_id, entry.edge_label_id, phy_out});
                }
            }
        }
        co_return;
    };

    bool batched = false;
    bool labels_pre_filtered = false;
    if (dst_bound_ && probe_bound_dst_ && !edge_bound_ && dst_col_idx_ >= 0 && label_filters_.has_value() &&
        !label_filters_->empty() && direction_ != cypher::RelationshipDirection::UNDIRECTED) {
        // The correlated destination is usually one vertex per batch with a
        // modest degree (person's interests / friends), while the source
        // rows are many (posts' tags). Scan the destination once and probe
        // the source ids in memory. Destinations over the edge budget fall
        // back to batch exact seeks inside probeBoundDst.
        co_await probeBoundDst(chunk, row_begin, row_end, row_src_ids, edges);
        batched = true;
    } else if (dst_bound_ && !edge_bound_ && dst_col_idx_ >= 0 && !scan_filters.empty() &&
               std::all_of(scan_filters.begin(), scan_filters.end(),
                           [](const std::optional<EdgeLabelId>& f) { return f.has_value(); })) {
        // Correlated chain endpoint, batched: every row seeks the exact
        // `{src}{dir}{label}{neighbor}` entry, but one edge_index cursor and
        // one IO dispatch serve the whole chunk. The per-row path opens a
        // cursor and dispatches twice per row (~28 us; c10 spent 556 ms on
        // 19.5k rows).
        std::vector<ISyncGraphDataStore::ExactEdgeQuery> queries;
        std::vector<size_t> query_rows;
        queries.reserve(input_rows * scan_filters.size() * (split_undirected ? 2 : 1));
        query_rows.reserve(queries.capacity());
        auto append_queries = [&](Direction scan_dir) {
            for (size_t src_row = row_begin; src_row < row_end; ++src_row) {
                const VertexId src_id = row_src_ids[src_row];
                if (src_id == INVALID_VERTEX_ID)
                    continue;
                const VertexId bound = columnVertexId(chunk.columns[dst_col_idx_], src_row);
                if (bound == INVALID_VERTEX_ID)
                    continue;
                for (const auto& label_filter : scan_filters) {
                    queries.push_back({src_id, scan_dir, *label_filter, bound});
                    query_rows.push_back(src_row);
                }
            }
        };
        size_t out_query_count = 0;
        if (split_undirected) {
            // Same order as the per-row path: every OUT query first, then
            // every IN query; the stable sort below restores per-row order.
            append_queries(Direction::OUT);
            out_query_count = queries.size();
            append_queries(Direction::IN);
        } else {
            append_queries(dir);
        }
        if (!queries.empty()) {
            auto edge_gen = cancellable(store_.scanEdgesExactBatch(queries));
            while (auto edge_batch = co_await edge_gen.next()) {
                for (const auto& hit : *edge_batch) {
                    if (hit.query_index >= query_rows.size())
                        continue;
                    const auto& entry = hit.entry;
                    const bool physical_out =
                        split_undirected ? hit.query_index < out_query_count : dir == Direction::OUT;
                    edges.push_back({query_rows[hit.query_index], entry.neighbor_id, entry.edge_id, entry.edge_label_id,
                                     physical_out});
                }
            }
        }
        if (split_undirected && edges.size() > 1) {
            std::stable_sort(edges.begin(), edges.end(), [](const EdgeEntryScratch& a, const EdgeEntryScratch& b) {
                return a.src_row < b.src_row;
            });
            // A self-loop is listed by both the OUT and IN adjacency; the
            // OUT entry is the canonical one (matches the per-row path).
            std::vector<EdgeEntryScratch> deduped;
            deduped.reserve(edges.size());
            size_t row_begin = 0;
            while (row_begin < edges.size()) {
                const size_t row = edges[row_begin].src_row;
                size_t row_end = row_begin;
                std::unordered_set<EdgeId> out_ids;
                for (; row_end < edges.size() && edges[row_end].src_row == row; ++row_end) {
                    const auto& entry = edges[row_end];
                    if (entry.physical_out) {
                        out_ids.insert(entry.edge_id);
                        deduped.push_back(entry);
                    } else if (out_ids.find(entry.edge_id) == out_ids.end()) {
                        deduped.push_back(entry);
                    }
                }
                row_begin = row_end;
            }
            edges.swap(deduped);
        }
        batched = true;
    } else if (!dst_bound_ && !edge_bound_) {
        std::vector<VertexId> src_ids;
        src_ids.reserve(input_rows);
        folly::F14FastMap<VertexId, std::vector<size_t>> rows_of_src;
        rows_of_src.reserve(input_rows);
        for (size_t src_row = row_begin; src_row < row_end; ++src_row) {
            const VertexId src_id = row_src_ids[src_row];
            if (src_id != INVALID_VERTEX_ID) {
                auto [it, inserted] = rows_of_src.try_emplace(src_id);
                if (inserted)
                    src_ids.push_back(src_id);
                it->second.push_back(src_row);
            }
        }
        if (!src_ids.empty()) {
            // Direct adjacency scan shared by the uncached path and by the
            // cache-overflow fallback. Keeping one implementation avoids
            // divergent row ordering / undirected handling.
            auto scan_without_cache = [&](const std::vector<VertexId>& sources) -> folly::coro::Task<void> {
                for (const auto& label_filter : scan_filters) {
                    // UNDIRECTED scans OUT and IN separately so each EdgeKey
                    // keeps the stored physical direction.  Batched, the two
                    // passes interleave by source only after a stable sort.
                    const std::array<Direction, 2> dirs = split_undirected
                                                              ? std::array<Direction, 2>{Direction::OUT, Direction::IN}
                                                              : std::array<Direction, 2>{dir, dir};
                    const size_t passes = split_undirected ? 2 : 1;
                    for (size_t pass = 0; pass < passes; ++pass) {
                        auto batch_gen = cancellable(store_.scanEdgesBatch(sources, dirs[pass], label_filter));
                        while (auto batch = co_await batch_gen.next()) {
                            for (const auto& be : *batch) {
                                if (!edge_label_allowed(be.entry.edge_label_id))
                                    continue;
                                auto row_it = rows_of_src.find(be.src_id);
                                if (row_it == rows_of_src.end())
                                    continue;
                                const bool phy_out = (dirs[pass] == Direction::OUT);
                                // Undirected OUT+IN dual pass: the same
                                // self-loop appears in both adjacency
                                // lists, so keep only the OUT one.  A
                                // directed IN scan must keep it, otherwise
                                // `(:A)<--()` misses an A->A edge.
                                if (split_undirected && !phy_out && be.entry.neighbor_id == be.src_id)
                                    continue;
                                for (size_t src_row : row_it->second)
                                    edges.push_back({src_row, be.entry.neighbor_id, be.entry.edge_id,
                                                     be.entry.edge_label_id, phy_out});
                            }
                        }
                    }
                }
                if (split_undirected && edges.size() > 1) {
                    std::stable_sort(
                        edges.begin(), edges.end(),
                        [](const EdgeEntryScratch& a, const EdgeEntryScratch& b) { return a.src_row < b.src_row; });
                }
                co_return;
            };

            const bool use_cache = neighbor_cache_enabled_ && !neighbor_cache_disabled_ && !split_undirected;
            if (!use_cache) {
                co_await scan_without_cache(src_ids);
            } else {
                // Correlated (PC) re-execution expands the same anchor once
                // per path relationship. Scan only sources not yet cached
                // and store entries after dst-label filtering, so a hit
                // skips both the edge scan and the label probes. The cache
                // is only enabled for read-only statements, so the snapshot
                // cannot change under it.
                std::vector<VertexId> miss_ids;
                miss_ids.reserve(src_ids.size());
                std::vector<size_t> miss_pos_for_src(src_ids.size(), SIZE_MAX);
                for (size_t si = 0; si < src_ids.size(); ++si) {
                    if (neighbor_cache_.find(src_ids[si]) == neighbor_cache_.end()) {
                        miss_pos_for_src[si] = miss_ids.size();
                        miss_ids.push_back(src_ids[si]);
                    }
                }

                std::vector<std::vector<CachedNeighbor>> fresh(miss_ids.size());

                bool cache_build_overflow = false;
                if (!miss_ids.empty()) {
                    folly::F14FastMap<VertexId, size_t> miss_index;
                    miss_index.reserve(miss_ids.size());
                    for (size_t i = 0; i < miss_ids.size(); ++i)
                        miss_index.emplace(miss_ids[i], i);

                    std::vector<EdgeEntryScratch> miss_edges;
                    std::vector<size_t> miss_edge_counts(miss_ids.size(), 0);
                    const size_t per_source_cache_limit = maxCachedEdgesPerSource();
                    for (const auto& label_filter : scan_filters) {
                        auto batch_gen = cancellable(store_.scanEdgesBatch(miss_ids, dir, label_filter));
                        while (auto batch = co_await batch_gen.next()) {
                            for (const auto& be : *batch) {
                                if (!edge_label_allowed(be.entry.edge_label_id))
                                    continue;
                                auto it = miss_index.find(be.src_id);
                                if (it == miss_index.end())
                                    continue;
                                // Stop building the cache before a supernode
                                // can create a multi-GB fresh vector. The
                                // chunk then falls back to a direct scan;
                                // correctness does not depend on cache hits.
                                const size_t source_index = it->second;
                                if (miss_edges.size() >= kMaxCachedEdges ||
                                    ++miss_edge_counts[source_index] > per_source_cache_limit) {
                                    cache_build_overflow = true;
                                    break;
                                }
                                miss_edges.push_back({source_index, be.entry.neighbor_id, be.entry.edge_id,
                                                      be.entry.edge_label_id, dir == Direction::OUT});
                            }
                            if (cache_build_overflow)
                                break;
                        }
                        if (cache_build_overflow)
                            break;
                    }

                    if (cache_build_overflow) {
                        neighbor_cache_disabled_ = true;
                        miss_edges.clear();
                        fresh.clear();
                        co_await scan_without_cache(src_ids);
                    } else {
                        if (!dst_label_ids_.empty() && !miss_edges.empty())
                            co_await filterDstLabels(miss_edges);

                        for (const auto& e : miss_edges)
                            fresh[e.src_row].push_back({e.dst_id, e.edge_id, e.edge_label_id, e.physical_out});
                    }
                }

                if (!cache_build_overflow) {
                    bool stored_in_cache = false;
                    if (!miss_ids.empty()) {
                        size_t fresh_edges = 0;
                        for (const auto& list : fresh)
                            fresh_edges += list.size();
                        if (neighbor_cache_.size() + fresh.size() > kMaxCachedSources ||
                            cached_edge_count_ + fresh_edges > kMaxCachedEdges) {
                            // Stop adding entries once the bound is reached,
                            // but keep what is already cached for later hits.
                            neighbor_cache_disabled_ = true;
                        } else {
                            stored_in_cache = true;
                            cached_edge_count_ += fresh_edges;
                        }
                    }

                    // Reassemble in the same order as the uncached batched
                    // path: input source order, then per-source scan order,
                    // then rows. Reading misses straight from `fresh` avoids
                    // probing neighbor_cache_ for every uncached source.
                    for (size_t si = 0; si < src_ids.size(); ++si) {
                        const VertexId src_id = src_ids[si];
                        auto row_it = rows_of_src.find(src_id);
                        if (row_it == rows_of_src.end())
                            continue;
                        const std::vector<CachedNeighbor>* cached = nullptr;
                        const size_t mp = miss_pos_for_src[si];
                        if (mp != SIZE_MAX) {
                            cached = &fresh[mp];
                            if (stored_in_cache)
                                cache_hit_count_.fetch_add(1, std::memory_order_relaxed);
                        } else {
                            auto hit = neighbor_cache_.find(src_id);
                            if (hit != neighbor_cache_.end()) {
                                cached = &hit->second;
                                cache_hit_count_.fetch_add(1, std::memory_order_relaxed);
                            }
                        }
                        if (!cached)
                            continue;
                        for (const auto& e : *cached)
                            for (size_t src_row : row_it->second)
                                edges.push_back({src_row, e.dst_id, e.edge_id, e.edge_label_id, e.physical_out});
                    }

                    if (stored_in_cache) {
                        neighbor_cache_.reserve(neighbor_cache_.size() + miss_ids.size());
                        for (size_t u = 0; u < miss_ids.size(); ++u)
                            neighbor_cache_.emplace(miss_ids[u], std::move(fresh[u]));
                    }
                    labels_pre_filtered = true;
                }
            }
        }
        batched = true;
    }

    if (!batched) {
        for (size_t src_row = row_begin; src_row < row_end; ++src_row) {
            // One input row is one adjacency probe plus property loads, so this is
            // where a cancelled query should stop rather than finishing the chunk.
            if (cancelled())
                co_return;
            const VertexId src_id = row_src_ids[src_row];
            if (src_id == INVALID_VERTEX_ID)
                continue;

            if (split_undirected) {
                size_t before_out = edges.size();
                co_await scanOneDirection(src_id, src_row, Direction::OUT);
                size_t before_in = edges.size();
                co_await scanOneDirection(src_id, src_row, Direction::IN);
                // For self-loops the same edge appears in both OUT and IN
                // adjacency. Track edge ids from this row's OUT scan and
                // remove IN edges that duplicate them.
                std::unordered_set<EdgeId> seen;
                for (size_t ei = before_out; ei < before_in; ++ei)
                    seen.insert(edges[ei].edge_id);
                edges.erase(std::remove_if(edges.begin() + static_cast<long>(before_in), edges.end(),
                                           [&seen](const EdgeEntryScratch& e) {
                                               if (seen.count(e.edge_id))
                                                   return true;
                                               seen.insert(e.edge_id);
                                               return false;
                                           }),
                            edges.end());
            } else {
                for (const auto& label_filter : scan_filters) {
                    auto edge_gen = cancellable(store_.scanEdges(src_id, dir, label_filter, edge_scratch_));
                    while (auto edge_batch = co_await edge_gen.next()) {
                        for (const auto& entry : *edge_batch) {
                            if (!edge_label_allowed(entry.edge_label_id))
                                continue;
                            if (dst_bound_) {
                                if (columnVertexId(chunk.columns[dst_col_idx_], src_row) != entry.neighbor_id)
                                    continue;
                            }
                            if (edge_bound_) {
                                const Value& eval = chunk.columns[edge_col_idx_].getValue(src_row);
                                if (edgeIdFromValue(eval) != entry.edge_id)
                                    continue;
                            }
                            bool phy_out = (dir == Direction::OUT);
                            edges.push_back({src_row, entry.neighbor_id, entry.edge_id, entry.edge_label_id, phy_out});
                        }
                    }
                }
            }
        }
    }

    // Apply destination label filters. For large neighbor sets, point
    // label lookups are the bottleneck (one B-tree seek per neighbor).
    // A sequential label-forward scan + membership check is much cheaper
    // for high-degree destinations such as LDBC Message. The neighbour
    // cache stores already-filtered entries, so it skips this pass.
    if (!labels_pre_filtered && !edges.empty() && !dst_label_ids_.empty())
        co_await filterDstLabels(edges);

    // optimizer/analysis may have decided that the destination scalar
    // property predicates are cheaper to evaluate here than after the
    // intermediate rows are built. The upper Filter stays, so this is a
    // redundant pre-filter; the operator only executes the descriptor.
    if (!edges.empty() && pushed_predicate_ && !pushed_filter_disabled_)
        co_await applyPushedPredicate(edges);
    co_return;
}

folly::coro::Task<void> ExpandPhysicalOp::applyPushedPredicate(std::vector<EdgeEntryScratch>& edges) {
    if (!pushed_predicate_ || pushed_filter_disabled_ || edges.empty())
        co_return;
    const optimizer::ExpandPushedPredicate& descriptor = *pushed_predicate_;
    if (descriptor.comparisons.empty() || descriptor.candidates.empty())
        co_return;

    // One destination id per edge row. Phase 1 deliberately does not dedup:
    // the upper PE would read the property once per row anyway, and building a
    // hash set costs more than the batch saves on the common unique-creator /
    // unique-neighbour shapes (LDBC c3/c9).
    std::vector<VertexId> destinations;
    destinations.reserve(edges.size());
    for (const auto& edge : edges)
        destinations.push_back(edge.dst_id);

    // The predicate only needs the coalesced property values; the labels
    // companion of batchGetVertexCoalesceData would build a LabelIdSet per
    // destination (c3/c9: 900k+ sets per query and much more allocator pressure
    // under concurrency). Use the values-only batch instead.
    const auto data = co_await store_.batchGetVertexCoalesceProperties(destinations, descriptor.candidates);

    // Missing statistics keep estimated_selectivity at 0: sample the actual
    // pass ratio and stop paying property reads for the remaining chunks if
    // the predicate is not selective enough to pay for itself.
    const bool guard_active = descriptor.estimated_selectivity <= 0.0;
    constexpr double kGuardMaxPassRatio = 0.8;
    const size_t before = edges.size();
    size_t kept = 0;
    uint64_t sampled = 0;
    uint64_t passed = 0;
    for (size_t i = 0; i < edges.size(); ++i) {
        const bool static_keep = i >= data.size() ? true : pushedPredicateKeeps(data[i], descriptor.comparisons);
        if (guard_active) {
            ++sampled;
            if (static_keep)
                ++passed;
        }
        bool keep = static_keep;
        // P9a: drop rows that cannot enter the upstream Top-N. Only the first
        // key is compared and only when the static pushed predicate used the
        // same single coalesced property value; equal keys are kept.
        if (keep && topn_boundary_ && i < data.size() && data[i].size() == 1) {
            if (topn_boundary_->observe(propertyValueToValue(data[i].front())))
                keep = false;
        }
        if (keep)
            edges[kept++] = edges[i];
    }
    edges.resize(kept);

    const uint64_t dropped = static_cast<uint64_t>(before - kept);
    pushed_dropped_ += dropped;
    if (dropped != 0)
        pushed_dropped_count_.fetch_add(dropped, std::memory_order_relaxed);

    if (guard_active && !pushed_filter_disabled_) {
        pushed_sample_seen_ += sampled;
        pushed_sample_passed_ += passed;
        if (pushed_sample_seen_ >= pushedGuardMinRows() &&
            static_cast<double>(pushed_sample_passed_) / static_cast<double>(pushed_sample_seen_) >
                kGuardMaxPassRatio) {
            pushed_filter_disabled_ = true;
            pushed_disabled_count_.fetch_add(1, std::memory_order_relaxed);
        }
    }
    co_return;
}

folly::coro::Task<void> ExpandPhysicalOp::filterDstLabels(std::vector<EdgeEntryScratch>& list) {
    if (list.empty() || dst_label_ids_.empty())
        co_return;

    // The fetch path costs one label lookup per **distinct destination**; the
    // label-scan path costs one pass over every vertex of the label. The
    // crossover therefore depends on the number of distinct destinations, not
    // on the number of edges: a source with many edges to few destinations
    // (e.g. friend -> 80k messages -> 22k posts) must not be charged the full
    // label scan. Optimizer/analysis prices that crossover from label
    // cardinality and forwards it as a fetch budget; this operator only
    // enforces the runtime distinct-destination count against it.
    std::vector<VertexId> label_neighbors;
    label_neighbors.reserve(list.size());
    // One map serves both the fetch path's lookup and the scan path's
    // membership test. The fetch path no longer needs a LabelIdSet per vertex,
    // so the old separate seen-set + label-map pair disappears.
    folly::F14FastMap<VertexId, size_t> label_neighbors_index;
    label_neighbors_index.reserve(list.size());
    for (const auto& e : list) {
        auto [it, inserted] = label_neighbors_index.emplace(e.dst_id, static_cast<size_t>(label_neighbors.size()));
        if (inserted)
            label_neighbors.push_back(e.dst_id);
    }

    const bool prefer_fetch = label_neighbors.size() <= dst_label_fetch_budget_;
    if (prefer_fetch) {
        label_fetch_count_.fetch_add(1, std::memory_order_relaxed);
        std::vector<uint8_t> label_matches;
        if (dst_label_memo_enabled_) {
            // The memo value is the final conjunction for this operator's
            // fixed label set, so a hit answers the whole destination check.
            // Only destinations missing from the memo reach storage; the
            // storage result is cached as-is (including negative answers).
            label_matches.assign(label_neighbors.size(), 0);
            std::vector<VertexId> missing;
            std::vector<size_t> missing_indices;
            missing.reserve(label_neighbors.size());
            missing_indices.reserve(label_neighbors.size());
            for (size_t i = 0; i < label_neighbors.size(); ++i) {
                auto memo = dst_label_memo_.find(label_neighbors[i]);
                if (memo != dst_label_memo_.end()) {
                    label_matches[i] = memo->second;
                    ++dst_label_memo_hits_;
                    label_fetch_memo_hit_count_.fetch_add(1, std::memory_order_relaxed);
                } else {
                    missing.push_back(label_neighbors[i]);
                    missing_indices.push_back(i);
                }
            }
            if (!missing.empty()) {
                label_fetch_lookups_ += missing.size();
                label_fetch_lookup_count_.fetch_add(missing.size(), std::memory_order_relaxed);
                auto fetched = co_await store_.matchVertexLabelsBatch(missing, dst_label_ids_);
                const bool aligned = fetched.size() == missing.size();
                for (size_t i = 0; i < missing.size(); ++i) {
                    const uint8_t matched = i < fetched.size() && fetched[i] != 0 ? 1 : 0;
                    label_matches[missing_indices[i]] = matched;
                    // A short result keeps the old per-row drop behaviour and
                    // is not memoised, so a later chunk never reuses a
                    // truncated answer.
                    if (aligned)
                        rememberDstLabelMemo(missing[i], matched);
                }
            }
        } else {
            label_fetch_lookups_ += label_neighbors.size();
            label_fetch_lookup_count_.fetch_add(label_neighbors.size(), std::memory_order_relaxed);
            label_matches = co_await store_.matchVertexLabelsBatch(label_neighbors, dst_label_ids_);
        }
        list.erase(std::remove_if(list.begin(), list.end(),
                                  [&](const EdgeEntryScratch& e) {
                                      auto it = label_neighbors_index.find(e.dst_id);
                                      if (it == label_neighbors_index.end() || it->second >= label_matches.size())
                                          return true;
                                      return label_matches[it->second] == 0;
                                  }),
                   list.end());
        co_return;
    }

    const auto& neighbor_set = label_neighbors_index;

    std::vector<VertexId> label_batch;
    // Resolve every required label to a membership set. In a read-only
    // statement a label small enough for the memo is scanned once per operator
    // and probed from then on; an Expand normally runs the filter once per
    // input chunk, so the same full scan used to repeat for every chunk
    // (c11/SF1: 17 x 1,575 Company rows). Write plans may change labels while
    // the operator runs, so they skip the memo and keep the per-chunk scan.
    // Labels above the budget also keep the old per-chunk scan restricted to
    // this chunk's neighbours, so a huge label never materialises in memory.
    std::vector<const std::unordered_set<VertexId>*> member_sets;
    member_sets.reserve(dst_label_ids_.size());
    std::vector<std::unique_ptr<std::unordered_set<VertexId>>> local_sets;
    for (LabelId need : dst_label_ids_) {
        if (label_scan_memo_enabled_) {
            auto memo = label_scan_memo_.find(need);
            if (memo != label_scan_memo_.end()) {
                label_scan_memo_hit_count_.fetch_add(1, std::memory_order_relaxed);
                member_sets.push_back(&memo->second);
                continue;
            }
        }
        label_scan_count_.fetch_add(1, std::memory_order_relaxed);
        const size_t memo_budget = maxMemoisedLabelVids();
        const bool memoise = label_scan_memo_enabled_ && label_scan_memo_vids_ < memo_budget;
        std::unordered_set<VertexId> fresh;
        auto label_gen = cancellable(store_.scanVerticesByLabel(need, label_batch));
        while (auto batch = co_await label_gen.next()) {
            for (VertexId vid : *batch) {
                if (memoise)
                    fresh.insert(vid);
                else if (neighbor_set.find(vid) != neighbor_set.end())
                    fresh.insert(vid);
            }
        }
        if (memoise && label_scan_memo_vids_ + fresh.size() <= memo_budget) {
            label_scan_memo_vids_ += fresh.size();
            member_sets.push_back(&label_scan_memo_.emplace(need, std::move(fresh)).first->second);
        } else {
            local_sets.push_back(std::make_unique<std::unordered_set<VertexId>>(std::move(fresh)));
            member_sets.push_back(local_sets.back().get());
        }
    }

    list.erase(std::remove_if(list.begin(), list.end(),
                              [&](const EdgeEntryScratch& e) {
                                  for (const auto* members : member_sets)
                                      if (members->find(e.dst_id) == members->end())
                                          return true;
                                  return false;
                              }),
               list.end());
}

} // namespace compute
} // namespace eugraph

namespace eugraph {
namespace compute {

void ExpandPhysicalOp::explain(ExplainNode& node, const ExplainContext& ctx) const {
    node.operator_name = "Expand";
    node.details.push_back("src=" + explainVariableName(src_var_));
    node.details.push_back("dst=" + explainVariableName(dst_var_));
    if (!edge_var_.empty())
        node.details.push_back("edge=" + explainVariableName(edge_var_));
    if (full_edge_scan_ && !full_scan_labels_.empty() && !all_edge_labels_) {
        node.details.push_back("labels=[" + explainEdgeLabelList(full_scan_labels_, ctx) + "]");
    } else if (all_edge_labels_ || !label_filters_.has_value()) {
        node.details.push_back("labels=<any>");
    } else {
        node.details.push_back("labels=[" + explainEdgeLabelList(*label_filters_, ctx) + "]");
    }
    const char* dir = direction_ == cypher::RelationshipDirection::LEFT_TO_RIGHT
                          ? "OUT"
                          : (direction_ == cypher::RelationshipDirection::RIGHT_TO_LEFT ? "IN" : "ANY");
    node.details.push_back(std::string("direction=") + dir);
    if (!dst_label_ids_.empty())
        node.details.push_back("dstLabels=[" + explainLabelList(dst_label_ids_, ctx) + "]");
    if (dst_bound_)
        node.details.push_back("dst=bound");
    if (probe_bound_dst_)
        node.details.push_back("probe=set");
    if (pushed_predicate_) {
        std::string predicate =
            pushed_predicate_->property_name.empty() ? "<property>" : pushed_predicate_->property_name;
        for (size_t i = 0; i < pushed_predicate_->comparisons.size(); ++i) {
            const auto& comparison = pushed_predicate_->comparisons[i];
            if (i != 0)
                predicate += " AND ";
            predicate += " ";
            predicate += predicateSymbol(comparison.op);
            predicate += " ";
            predicate += literalText(comparison.literal);
        }
        node.details.push_back("pushedPredicate=" + predicate);
        node.details.push_back("pushedFilterDropped=" + std::to_string(pushed_dropped_));
        node.details.push_back(std::string("pushedFilterDisabled=") + (pushed_filter_disabled_ ? "1" : "0"));
    }
    if (topn_boundary_)
        node.details.push_back("dynamicBoundary=" + topn_boundary_->label());
}

} // namespace compute
} // namespace eugraph
