#pragma once

#include "common/config/env_vars.hpp"
#include "common/types/constants.hpp"
#include "common/types/graph_types.hpp"
#include "storage/data/i_async_graph_data_store.hpp"
#include "storage/data/i_sync_graph_data_store.hpp"
#include "storage/index/index_maintenance.hpp"
#include "storage/index/index_runtime_factory.hpp"
#include "storage/io_scheduler.hpp"
#include "storage/kv/index_key_codec.hpp"
#include "storage/kv/value_codec.hpp"
#include "storage/session/graph_session.hpp"
#include "storage/storage_op_metrics.hpp"

#include <folly/coro/AsyncGenerator.h>
#include <folly/coro/Task.h>

#include <algorithm>
#include <cstdlib>
#include <memory>
#include <optional>
#include <source_location>
#include <span>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace eugraph {

/// Async wrapper around ISyncGraphDataStore.
/// All storage calls are dispatched to the IO thread pool via IoScheduler.
class AsyncGraphDataStore : public IAsyncGraphDataStore {
public:
    /// 构造即绑定语句会话 ✓（三个引用；每个语句构造一个，很轻量）
    /// DDL 由 sync store 在方法内部创建短生命周期 WtSession ✓。
    AsyncGraphDataStore(ISyncGraphDataStore& store, IoScheduler& io, GraphSession& session)
        : store_(store), io_(io), session_(session) {}

    /// Spill/file IO can reuse the statement's IO scheduler without routing
    /// through storage transaction state.
    IoScheduler& ioScheduler() noexcept {
        return io_;
    }

    /// 为某条语句构造一个轻量、绑定该会话的实例（返回值，不堆分配）✓
    [[nodiscard]] AsyncGraphDataStore for_session(GraphSession& session) const {
        AsyncGraphDataStore store(store_, io_, session);
        store_.attachStatsSink(session);
        store.profile_counters_ = profile_counters_;
        store.profile_state_ = profile_state_;
        store.registry_ = registry_; // 语句级实例共享同一张注册表（每图一份）
        return store;
    }

    /// 每图索引运行时注册表（GraphInstance 在打开图时注入；null ⇒ 老行为）。
    void setIndexRegistry(IndexRuntimeRegistry* registry) {
        registry_ = registry;
    }
    IndexRuntimeRegistry* indexRegistry() const override {
        return registry_;
    }
    GraphSession* graphSession() override {
        return &session_;
    }

    void setProfileCounters(std::shared_ptr<StorageOpCounters> counters) {
        profile_counters_ = std::move(counters);
    }

    /// Per-statement slot the traced operator installs its counters into; see
    /// StorageProfileState. The facade reads it per dispatch, on the statement's
    /// execute thread, so no synchronization is needed (#310).
    /// Borrow the statement's state (owned by its QueryContext). The facade and
    /// the context share the statement's lifetime, and operators keep the
    /// context alive, so a plain pointer is enough here.
    void setProfileState(StorageProfileState* state) {
        profile_state_ = state;
    }

    StorageOpCounters* currentStorageCounters() const override {
        return profile_state_ && profile_state_->current ? profile_state_->current.get() : nullptr;
    }

    // ==================== Session transaction control ====================
    // The statement session is bound to this facade, but begin/commit/rollback
    // are still WT calls on that session. Dispatch them to the Storage IO pool
    // so a commit (which may fsync) never blocks a compute thread (Bolt) or the
    // Thrift network/stream-loop thread. The session is used serially: the
    // caller awaits the dispatch before touching the session again.

    // Session control always runs on the storage IO pool, never on the query
    // slots: a commit can fsync, and that must not block the compute pool even
    // when data calls run inline / on the same executor.
    folly::coro::Task<bool> beginSession(bool write) {
        co_return co_await dispatchOnIoPool(
            [this, write] { return write ? session_.begin_write() : session_.begin_read(); });
    }

    folly::coro::Task<TxnOutcome> commitSession() {
        co_return co_await dispatchOnIoPool([this] { return session_.commit(); });
    }

    folly::coro::Task<void> rollbackSession() {
        co_await dispatchVoidOnIoPool([this] { session_.rollback(); });
    }

    /// 本实例（一条语句）发起过的 io_.dispatch 次数。每次从一个 executor
    /// 投递到 Storage IO 池都是一次跨池调度；用于按查询统计线程切换开销。
    [[nodiscard]] uint64_t ioDispatches() const noexcept {
        return io_stats_.dispatches;
    }

    /// 本条语句在 IO 线程上执行的 WT cursor seek 次数（search / search_near）。
    [[nodiscard]] uint64_t wtSearchCount() const noexcept {
        return io_stats_.seeks->wt_search.load(std::memory_order_relaxed);
    }
    [[nodiscard]] uint64_t wtSearchNearCount() const noexcept {
        return io_stats_.seeks->wt_search_near.load(std::memory_order_relaxed);
    }

    /// 按存储方法聚合的 dispatch 明细（top 5），用于定位是哪类调用在放大。
    [[nodiscard]] std::string ioDispatchSummary() const {
        std::unordered_map<std::string, uint64_t> merged;
        for (const auto& [line, count] : io_stats_.by_line) {
            auto name = io_stats_.line_names.find(line);
            merged[name != io_stats_.line_names.end() ? name->second : std::to_string(line)] += count;
        }
        std::vector<std::pair<std::string, uint64_t>> rows(merged.begin(), merged.end());
        std::sort(rows.begin(), rows.end(), [](const auto& a, const auto& b) {
            return a.second != b.second ? a.second > b.second : a.first < b.first;
        });
        std::string out;
        for (size_t i = 0; i < rows.size() && i < 5; ++i) {
            if (!out.empty())
                out += ", ";
            out += rows[i].first + "=" + std::to_string(rows[i].second);
        }
        return out;
    }

    // ==================== DDL ====================

    folly::coro::Task<bool> createLabel(LabelId label_id) override {
        auto ok = co_await dispatch([this, label_id]() { return store_.createLabel(label_id); });
        co_return ok;
    }

    folly::coro::Task<bool> createEdgeLabel(EdgeLabelId edge_label_id) override {
        auto ok = co_await dispatch([this, edge_label_id]() { return store_.createEdgeLabel(edge_label_id); });
        co_return ok;
    }

    // ==================== Vertex Properties ====================

    folly::coro::Task<std::optional<Properties>> getVertexProperties(VertexId vid, LabelId label_id) override {
        auto result =
            co_await dispatch([this, vid, label_id]() { return store_.getVertexProperties(session_, vid, label_id); });
        co_return std::move(result);
    }

    folly::coro::Task<std::optional<Properties>> getVertexProperties(VertexId vid, LabelId label_id,
                                                                     const std::vector<uint16_t>& projection) override {
        auto proj = projection; // copy to avoid dangling reference in IO-dispatched lambda
        auto result = co_await dispatch([this, vid, label_id, proj = std::move(proj)]() -> std::optional<Properties> {
            Properties props;
            bool found_any = false;
            uint16_t max_id = 0;
            for (auto pid : proj) {
                if (pid > max_id)
                    max_id = pid;
            }
            props.resize(max_id + 1);
            for (auto pid : proj) {
                auto val = store_.getVertexProperty(session_, vid, label_id, pid);
                if (val) {
                    props[pid] = std::move(*val);
                    found_any = true;
                }
            }
            if (!found_any)
                return std::nullopt;
            return props;
        });
        co_return std::move(result);
    }

    folly::coro::Task<LabelIdSet> getVertexLabels(VertexId vid) override {
        auto result = co_await dispatch([this, vid]() { return store_.getVertexLabels(session_, vid); });
        co_return result;
    }

    folly::coro::Task<std::vector<LabelIdSet>> getVertexLabelsBatch(const std::vector<VertexId>& vids) override {
        auto ids = vids;
        auto result =
            co_await dispatch([this, ids = std::move(ids)]() { return store_.getVertexLabelsBatch(session_, ids); });
        co_return std::move(result);
    }

    folly::coro::Task<std::vector<uint8_t>>
    matchVertexLabelsBatch(const std::vector<VertexId>& vids, const std::vector<LabelId>& required_labels) override {
        auto ids = vids;
        auto required = required_labels;
        auto result = co_await dispatch([this, ids = std::move(ids), required = std::move(required)]() {
            return store_.matchVertexLabelsBatch(session_, ids, required);
        });
        co_return std::move(result);
    }

    folly::coro::Task<std::vector<ISyncGraphDataStore::VertexDataBatchEntry>>
    batchGetVertexData(const std::vector<VertexId>& vids) override {
        auto ids = vids;
        auto result =
            co_await dispatch([this, ids = std::move(ids)]() { return store_.getVertexDataBatch(session_, ids); });
        co_return std::move(result);
    }

    folly::coro::Task<std::vector<std::optional<Properties>>>
    batchGetVertexProperties(const std::vector<VertexId>& vids, LabelId label_id,
                             const std::vector<uint16_t>& projection) override {
        auto ids = vids;
        auto proj = projection;
        auto result = co_await dispatch([this, label_id, ids = std::move(ids), proj = std::move(proj)]() {
            if (proj.empty())
                return store_.getVertexPropertiesBatch(session_, label_id, ids);
            // One cursor covers the whole batch instead of one open/close per (row, property):
            // cursor open/close measured at 51.6% of a point lookup
            // (docs/storage/session-cursor-pool-design.md, POC-1).
            return store_.getVertexPropertiesBatchProjected(session_, label_id, ids, proj);
        });
        co_return std::move(result);
    }

    folly::coro::Task<std::vector<std::vector<PropertyValue>>>
    batchGetVertexCoalesceProperties(const std::vector<VertexId>& vids,
                                     const std::vector<std::pair<LabelId, uint16_t>>& candidates) override {
        auto ids = vids;
        auto cands = candidates;
        auto result = co_await dispatch([this, ids = std::move(ids), cands = std::move(cands)]() {
            return store_.getVertexCoalescePropertiesBatch(session_, ids, cands);
        });
        co_return std::move(result);
    }

    folly::coro::Task<std::vector<ISyncGraphDataStore::CoalescedVertexData>>
    batchGetVertexCoalesceData(const std::vector<VertexId>& vids,
                               const std::vector<std::pair<LabelId, uint16_t>>& candidates) override {
        auto ids = vids;
        auto cands = candidates;
        auto result = co_await dispatch([this, ids = std::move(ids), cands = std::move(cands)]() {
            return store_.getVertexCoalesceDataBatch(session_, ids, cands);
        });
        co_return std::move(result);
    }

    // ==================== Edge Properties ====================

    folly::coro::Task<std::optional<Properties>> getEdgeProperties(EdgeLabelId label_id, EdgeId eid) override {
        auto result =
            co_await dispatch([this, label_id, eid]() { return store_.getEdgeProperties(session_, label_id, eid); });
        co_return std::move(result);
    }

    folly::coro::Task<std::optional<Properties>> getEdgeProperties(EdgeLabelId label_id, EdgeId eid,
                                                                   const std::vector<uint16_t>& projection) override {
        auto proj = projection;
        auto result = co_await dispatch([this, label_id, eid, proj = std::move(proj)]() -> std::optional<Properties> {
            Properties props;
            bool found_any = false;
            uint16_t max_id = 0;
            for (auto pid : proj) {
                if (pid > max_id)
                    max_id = pid;
            }
            props.resize(max_id + 1);
            for (auto pid : proj) {
                auto val = store_.getEdgeProperty(session_, label_id, eid, pid);
                if (val) {
                    props[pid] = std::move(*val);
                    found_any = true;
                }
            }
            if (!found_any)
                return std::nullopt;
            return props;
        });
        co_return std::move(result);
    }

    folly::coro::Task<std::vector<std::optional<PropertyValue>>>
    getEdgePropertyBatch(EdgeLabelId label_id, const std::vector<EdgeId>& edge_ids, uint16_t prop_id) override {
        auto ids = edge_ids;
        auto result = co_await dispatch([this, label_id, ids = std::move(ids), prop_id]() {
            return store_.getEdgePropertyBatch(session_, label_id, ids, prop_id);
        });
        co_return std::move(result);
    }

    // ==================== Vertex Scan ====================

    folly::coro::AsyncGenerator<std::span<const VertexId>> scanVerticesByLabel(LabelId label_id,
                                                                               std::vector<VertexId>& out) override {
        return scanCursorStream<VertexId>(
            out, [this, label_id]() { return store_.createVertexScanCursor(session_, label_id); },
            [](ISyncGraphDataStore::IVertexScanCursor& cursor, std::vector<VertexId>& batch) {
                constexpr size_t BATCH = 1024;
                batch.reserve(BATCH);
                for (size_t i = 0; i < BATCH && cursor.valid(); ++i) {
                    batch.push_back(cursor.vertexId());
                    cursor.next();
                }
            });
    }

    folly::coro::AsyncGenerator<std::span<const VertexId>> scanAllVertices(std::vector<VertexId>& out) override {
        // 与 scanVerticesByLabel 同样的游标式流：vid 升序、每点一次，内存只有一个批。
        return scanCursorStream<VertexId>(
            out, [this]() { return store_.createAllVertexScanCursor(session_); },
            [](ISyncGraphDataStore::IVertexScanCursor& cursor, std::vector<VertexId>& batch) {
                constexpr size_t BATCH = 1024;
                batch.reserve(BATCH);
                for (size_t i = 0; i < BATCH && cursor.valid(); ++i) {
                    batch.push_back(cursor.vertexId());
                    cursor.next();
                }
            });
    }

    // ==================== Edge Scan ====================

    folly::coro::AsyncGenerator<std::span<const ISyncGraphDataStore::EdgeIndexEntry>>
    scanEdges(VertexId vid, Direction direction, std::optional<EdgeLabelId> label_filter,
              std::vector<ISyncGraphDataStore::EdgeIndexEntry>& out) override {
        return scanCursorStream<ISyncGraphDataStore::EdgeIndexEntry>(
            out,
            [this, vid, direction, label_filter]() {
                return store_.createEdgeScanCursor(session_, vid, direction, label_filter);
            },
            [](ISyncGraphDataStore::IEdgeScanCursor& cursor, std::vector<ISyncGraphDataStore::EdgeIndexEntry>& batch) {
                constexpr size_t BATCH = 4096;
                // Most vertices have very few edges; do not reserve 65k entries per source.
                batch.reserve(64);
                for (size_t i = 0; i < BATCH && cursor.valid(); ++i) {
                    batch.push_back(cursor.entry());
                    cursor.next();
                }
            });
    }

    folly::coro::AsyncGenerator<std::vector<BatchedEdge>>
    scanEdgesBatch(const std::vector<VertexId>& src_ids, Direction direction,
                   std::optional<EdgeLabelId> label_filter) override {
        // One sync cursor per chunk: createEdgeScanCursor per source was the
        // dominant fixed cost on LDBC c5 (98k cursors).
        constexpr size_t kChunkVids = 4096;
        auto vids = src_ids;
        auto dir = direction;
        auto filter = label_filter;
        size_t offset = 0;
        while (offset < vids.size()) {
            const size_t n = std::min(kChunkVids, vids.size() - offset);
            std::vector<VertexId> chunk(vids.begin() + static_cast<std::ptrdiff_t>(offset),
                                        vids.begin() + static_cast<std::ptrdiff_t>(offset + n));
            std::vector<BatchedEdge> batch;
            // Cap the upfront allocation; batches with high-degree sources grow on demand.
            batch.reserve(std::min<size_t>(n, 256));
            co_await dispatchVoid([this, &chunk, dir, filter, &batch]() {
                store_.scanEdgesBatch(session_, chunk, dir, filter,
                                      [&batch](VertexId vid, const ISyncGraphDataStore::EdgeIndexEntry& entry) {
                                          batch.push_back(BatchedEdge{vid, entry});
                                          return true;
                                      });
                recordWtScanRows(batch.size());
            });
            offset += n;
            if (!batch.empty())
                co_yield std::move(batch);
        }
    }

    folly::coro::AsyncGenerator<std::span<const ISyncGraphDataStore::EdgeIndexEntry>>
    scanEdgesExact(VertexId vid, Direction direction, EdgeLabelId label_id, VertexId neighbor_id,
                   std::vector<ISyncGraphDataStore::EdgeIndexEntry>& out) override {
        auto entries = co_await dispatch([this, vid, direction, label_id, neighbor_id]() {
            std::vector<ISyncGraphDataStore::EdgeIndexEntry> result;
            store_.scanEdgesExact(session_, vid, direction, label_id, neighbor_id,
                                  [&result](const ISyncGraphDataStore::EdgeIndexEntry& entry) {
                                      result.push_back(entry);
                                      return true;
                                  });
            recordWtScanRows(result.size());
            return result;
        });
        out = std::move(entries);
        co_yield std::span<const ISyncGraphDataStore::EdgeIndexEntry>(out);
    }

    folly::coro::AsyncGenerator<std::vector<BatchedExactEdge>>
    scanEdgesExactBatch(const std::vector<ISyncGraphDataStore::ExactEdgeQuery>& queries) override {
        // A per-row seek costs one IO dispatch each; keep the dispatches
        // proportional to the batch, not to the rows.
        constexpr size_t kChunkQueries = 4096;
        auto all_queries = queries;
        size_t offset = 0;
        while (offset < all_queries.size()) {
            const size_t n = std::min(kChunkQueries, all_queries.size() - offset);
            std::vector<ISyncGraphDataStore::ExactEdgeQuery> chunk(
                all_queries.begin() + static_cast<std::ptrdiff_t>(offset),
                all_queries.begin() + static_cast<std::ptrdiff_t>(offset + n));
            std::vector<BatchedExactEdge> batch;
            batch.reserve(n);
            co_await dispatchVoid([this, &chunk, &batch]() {
                store_.scanEdgesExactBatch(
                    session_, chunk, [&batch](size_t query_index, const ISyncGraphDataStore::EdgeIndexEntry& entry) {
                        batch.push_back(BatchedExactEdge{query_index, entry});
                        return true;
                    });
                recordWtScanRows(batch.size());
            });
            offset += n;
            if (!batch.empty())
                co_yield std::move(batch);
        }
    }

    // ==================== Edge Type Scan ====================

    folly::coro::AsyncGenerator<std::span<const ISyncGraphDataStore::EdgeTypeIndexEntry>>
    scanEdgesByType(EdgeLabelId label_id, std::optional<VertexId> src_filter, std::optional<VertexId> dst_filter,
                    std::vector<ISyncGraphDataStore::EdgeTypeIndexEntry>& out) override {
        return scanCursorStream<ISyncGraphDataStore::EdgeTypeIndexEntry>(
            out,
            [this, label_id, src_filter, dst_filter]() {
                return store_.createEdgeTypeScanCursor(session_, label_id, src_filter, dst_filter);
            },
            [](ISyncGraphDataStore::IEdgeTypeScanCursor& cursor,
               std::vector<ISyncGraphDataStore::EdgeTypeIndexEntry>& batch) {
                constexpr size_t BATCH = 1024;
                batch.reserve(BATCH);
                for (size_t i = 0; i < BATCH && cursor.valid(); ++i) {
                    batch.push_back(cursor.entry());
                    cursor.next();
                }
            });
    }

    // ==================== Vertex Property Write ====================

    folly::coro::Task<bool> putVertexProperty(VertexId vid, LabelId label_id, uint16_t prop_id,
                                              const PropertyValue& value) override {
        auto val = value;
        auto ok = co_await dispatch([this, vid, label_id, prop_id, val = std::move(val)]() {
            return store_.putVertexProperty(session_, vid, label_id, prop_id, val);
        });
        co_return ok;
    }

    folly::coro::Task<bool> putVertexProperties(VertexId vid, LabelId label_id, const Properties& props) override {
        auto p = props;
        auto ok = co_await dispatch([this, vid, label_id, p = std::move(p)]() {
            return store_.putVertexProperties(session_, vid, label_id, p);
        });
        co_return ok;
    }

    folly::coro::Task<bool> deleteVertexProperty(VertexId vid, LabelId label_id, uint16_t prop_id) override {
        auto ok = co_await dispatch(
            [this, vid, label_id, prop_id]() { return store_.deleteVertexProperty(session_, vid, label_id, prop_id); });
        co_return ok;
    }

    // ==================== Vertex Label Write ====================

    folly::coro::Task<bool> addVertexLabel(VertexId vid, LabelId label_id) override {
        auto ok = co_await dispatch([this, vid, label_id]() { return store_.addVertexLabel(session_, vid, label_id); });
        co_return ok;
    }

    folly::coro::Task<bool> removeVertexLabel(VertexId vid, LabelId label_id) override {
        auto ok =
            co_await dispatch([this, vid, label_id]() { return store_.removeVertexLabel(session_, vid, label_id); });
        co_return ok;
    }

    // ==================== Write Operations ====================

    folly::coro::Task<bool> insertVertex(VertexId vid,
                                         std::span<const std::pair<LabelId, Properties>> label_props) override {
        auto result = co_await dispatch(
            [this, vid, label_props]() -> bool { return store_.insertVertex(session_, vid, label_props); });
        co_return result;
    }

    folly::coro::Task<bool> insertEdge(EdgeId eid, VertexId src_id, VertexId dst_id, EdgeLabelId label_id,
                                       const Properties& props) override {
        auto p = props;
        auto result = co_await dispatch([this, eid, src_id, dst_id, label_id, p = std::move(p)]() -> bool {
            return store_.insertEdge(session_, eid, src_id, dst_id, label_id, p);
        });
        co_return result;
    }

    // ==================== Index Operations ====================

    folly::coro::Task<bool> createIndex(const std::string& table_name) override {
        auto name = table_name;
        auto ok = co_await dispatch([this, name = std::move(name)]() { return store_.createIndex(name); });
        co_return ok;
    }

    folly::coro::Task<bool> dropIndex(const std::string& table_name) override {
        auto name = table_name;
        auto ok = co_await dispatch([this, name = std::move(name)]() { return store_.dropIndex(name); });
        co_return ok;
    }

    folly::coro::Task<bool> insertIndexEntry(const std::string& table, const PropertyValue& value, uint64_t entity_id,
                                             bool ascending = true) override {
        auto t = table;
        auto val = value;
        auto ok = co_await dispatch([this, t = std::move(t), val = std::move(val), entity_id, ascending]() {
            return store_.insertIndexEntry(session_, t, val, entity_id, ascending);
        });
        co_return ok;
    }

    folly::coro::Task<bool> insertIndexEntry(const std::string& table, const std::vector<PropertyValue>& values,
                                             uint64_t entity_id,
                                             const IndexAccessorDirections& directions = {}) override {
        auto t = table;
        auto vals = values;
        auto dirs = directions;
        auto ok =
            co_await dispatch([this, t = std::move(t), vals = std::move(vals), entity_id, dirs = std::move(dirs)]() {
                return store_.insertIndexEntry(session_, t, vals, entity_id, dirs);
            });
        co_return ok;
    }

    folly::coro::Task<bool> insertIndexEntry(const std::string& table, const PropertyValue& value, uint64_t entity_id,
                                             std::string payload, bool ascending = true) override {
        auto t = table;
        auto val = value;
        auto ok = co_await dispatch(
            [this, t = std::move(t), val = std::move(val), entity_id, payload = std::move(payload), ascending]() {
                return store_.insertIndexEntry(session_, t, val, entity_id, payload, ascending);
            });
        co_return ok;
    }

    folly::coro::Task<bool> insertIndexEntry(const std::string& table, const std::vector<PropertyValue>& values,
                                             uint64_t entity_id, std::string payload,
                                             const IndexAccessorDirections& directions = {}) override {
        auto t = table;
        auto vals = values;
        auto dirs = directions;
        auto ok = co_await dispatch([this, t = std::move(t), vals = std::move(vals), entity_id,
                                     payload = std::move(payload), dirs = std::move(dirs)]() {
            return store_.insertIndexEntry(session_, t, vals, entity_id, payload, dirs);
        });
        co_return ok;
    }

    folly::coro::Task<bool> deleteIndexEntry(const std::string& table, const PropertyValue& value, uint64_t entity_id,
                                             bool ascending = true) override {
        auto t = table;
        auto val = value;
        auto ok = co_await dispatch([this, t = std::move(t), val = std::move(val), entity_id, ascending]() {
            return store_.deleteIndexEntry(session_, t, val, entity_id, ascending);
        });
        co_return ok;
    }

    folly::coro::Task<bool> deleteIndexEntry(const std::string& table, const std::vector<PropertyValue>& values,
                                             uint64_t entity_id,
                                             const IndexAccessorDirections& directions = {}) override {
        auto t = table;
        auto vals = values;
        auto dirs = directions;
        auto ok =
            co_await dispatch([this, t = std::move(t), vals = std::move(vals), entity_id, dirs = std::move(dirs)]() {
                return store_.deleteIndexEntry(session_, t, vals, entity_id, dirs);
            });
        co_return ok;
    }

    folly::coro::Task<UniqueIndexInsertResult>
    insertUniqueIndexEntry(const std::string& table, const std::vector<PropertyValue>& values, uint64_t entity_id,
                           std::string_view payload = {}, const IndexAccessorDirections& directions = {}) override {
        auto t = table;
        auto vals = values;
        auto bytes = std::string(payload);
        auto dirs = directions;
        auto result = co_await dispatch([this, t = std::move(t), vals = std::move(vals), entity_id,
                                         bytes = std::move(bytes), dirs = std::move(dirs)]() {
            return store_.insertUniqueIndexEntry(session_, t, vals, entity_id, bytes, dirs);
        });
        co_return result;
    }

    folly::coro::Task<bool> deleteUniqueIndexEntry(const std::string& table, const std::vector<PropertyValue>& values,
                                                   uint64_t entity_id,
                                                   const IndexAccessorDirections& directions = {}) override {
        auto t = table;
        auto vals = values;
        auto dirs = directions;
        auto ok =
            co_await dispatch([this, t = std::move(t), vals = std::move(vals), entity_id, dirs = std::move(dirs)]() {
                return store_.deleteUniqueIndexEntry(session_, t, vals, entity_id, dirs);
            });
        co_return ok;
    }

    folly::coro::Task<bool> putDeltaEntry(const std::string& delta_table, const std::vector<PropertyValue>& values,
                                          uint64_t entity_id, bool is_delete, std::string_view payload = {},
                                          const IndexAccessorDirections& directions = {}) override {
        auto table = delta_table;
        auto vals = values;
        auto bytes = std::string(payload);
        auto dirs = directions;
        auto ok = co_await dispatch([this, table = std::move(table), vals = std::move(vals), entity_id, is_delete,
                                     bytes = std::move(bytes), dirs = std::move(dirs)]() {
            return store_.putDeltaEntry(session_, table, vals, entity_id, is_delete, bytes, dirs);
        });
        co_return ok;
    }

    folly::coro::Task<IndexDeltaReplayResult> replayDeltaBatch(const std::string& index_table,
                                                               const std::string& delta_table, size_t max_rows,
                                                               std::string_view start_after = {},
                                                               bool unique = false) override {
        auto index = index_table;
        auto delta = delta_table;
        auto start = std::string(start_after);
        auto result = co_await dispatch(
            [this, index = std::move(index), delta = std::move(delta), max_rows, start = std::move(start), unique]() {
                IndexDeltaReplayResult out;
                out.applied = store_.replayDeltaBatch(session_, index, delta, max_rows, start, out.last_key, unique);
                return out;
            });
        co_return result;
    }

    folly::coro::Task<std::optional<bool>> indexHasDuplicateKeys(const std::string& table) override {
        auto name = table;
        co_return co_await dispatch(
            [this, name = std::move(name)]() { return store_.indexHasDuplicateKeys(session_, name); });
    }

    folly::coro::Task<bool> checkUniqueConstraint(const std::string& table, const PropertyValue& value,
                                                  bool ascending = true) override {
        auto t = table;
        auto val = value;
        auto ok = co_await dispatch([this, t = std::move(t), val = std::move(val), ascending]() {
            return store_.checkUniqueConstraint(session_, t, val, ascending);
        });
        co_return ok;
    }

    folly::coro::Task<bool> checkUniqueConstraint(const std::string& table, const std::vector<PropertyValue>& values,
                                                  const IndexAccessorDirections& directions = {}) override {
        auto t = table;
        auto vals = values;
        auto dirs = directions;
        auto ok = co_await dispatch([this, t = std::move(t), vals = std::move(vals), dirs = std::move(dirs)]() {
            return store_.checkUniqueConstraint(session_, t, vals, dirs);
        });
        co_return ok;
    }

    // ==================== Index Scan ====================

    folly::coro::AsyncGenerator<std::span<const VertexId>> scanVerticesByIndex(LabelId label_id, uint16_t prop_id,
                                                                               const PropertyValue& value,
                                                                               std::vector<VertexId>& out,
                                                                               bool ascending = true) override {
        std::string table = vidxTable(label_id, prop_id);
        const bool unique = tableIsUnique(table);
        auto val = value;
        return scanIndexCursor<VertexId>(
            out,
            [this, table, val, ascending, unique]() {
                return store_.createIndexEqualityCursor(session_, table, val, ascending, unique);
            },
            [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
    }

    folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndexComposite(LabelId label_id, const std::vector<uint16_t>& prop_ids,
                                 const std::vector<PropertyValue>& values, std::vector<VertexId>& out,
                                 const IndexAccessorDirections& directions = {}) override {
        std::string table = vidxCompositeTable(label_id, prop_ids);
        const bool unique = tableIsUnique(table);
        auto vals = values;
        auto dirs = directions;
        return scanIndexCursor<VertexId>(
            out,
            [this, table, vals, dirs = std::move(dirs), unique]() {
                return store_.createIndexEqualityCursor(session_, table, vals, dirs, unique);
            },
            [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
    }

    folly::coro::AsyncGenerator<std::span<const VertexId>> scanVerticesByIndexPrefix(LabelId label_id, uint16_t prop_id,
                                                                                     const PropertyValue& prefix,
                                                                                     std::vector<VertexId>& out,
                                                                                     bool ascending = true) override {
        std::string table = vidxTable(label_id, prop_id);
        const bool unique = tableIsUnique(table);
        auto encoded = IndexKeyCodec::encodePrefix(prefix, ascending);
        return scanIndexCursor<VertexId>(
            out,
            [this, table, encoded = std::move(encoded), unique]() {
                return store_.createIndexPrefixCursor(session_, table, encoded, unique);
            },
            [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
    }

    folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndexRange(LabelId label_id, uint16_t prop_id, const std::optional<PropertyValue>& start,
                             const std::optional<PropertyValue>& end, std::vector<VertexId>& out,
                             bool start_inclusive = false, bool end_inclusive = false, bool ascending = true) override {
        std::string table = vidxTable(label_id, prop_id);
        const bool unique = tableIsUnique(table);
        auto s = start;
        auto e = end;
        return scanIndexCursor<VertexId>(
            out,
            [this, table, s, e, start_inclusive, end_inclusive, ascending, unique]() {
                return store_.createIndexRangeCursor(session_, table, s, e, start_inclusive, end_inclusive, ascending,
                                                     unique);
            },
            [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
    }

    folly::coro::AsyncGenerator<std::span<const VertexId>> scanVerticesByIndexRangeComposite(
        LabelId label_id, const std::vector<uint16_t>& prop_ids, const std::optional<std::vector<PropertyValue>>& start,
        const std::optional<std::vector<PropertyValue>>& end, std::vector<VertexId>& out, bool start_inclusive = false,
        bool end_inclusive = false, const IndexAccessorDirections& directions = {}) override {
        std::string table = vidxCompositeTable(label_id, prop_ids);
        const bool unique = tableIsUnique(table);
        auto s = start;
        auto e = end;
        auto dirs = directions;
        return scanIndexCursor<VertexId>(
            out,
            [this, table, s, e, start_inclusive, end_inclusive, dirs = std::move(dirs), unique]() {
                return store_.createIndexRangeCursor(session_, table, s, e, start_inclusive, end_inclusive, dirs,
                                                     unique);
            },
            [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
    }

    folly::coro::AsyncGenerator<std::span<const VertexId>> scanVerticesByIndexCompositePrefix(
        LabelId label_id, const std::vector<uint16_t>& prop_ids, const std::vector<PropertyValue>& values,
        size_t prefix_col, std::vector<VertexId>& out, const IndexAccessorDirections& directions = {}) override {
        std::string table = vidxCompositeTable(label_id, prop_ids);
        const bool unique = tableIsUnique(table);
        auto encoded = IndexKeyCodec::encodePrefix(values, prefix_col, directions);
        return scanIndexCursor<VertexId>(
            out,
            [this, table, encoded = std::move(encoded), unique]() {
                return store_.createIndexPrefixCursor(session_, table, encoded, unique);
            },
            [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
    }

    folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndexId(uint32_t index_id, const std::vector<PropertyValue>& values, std::vector<VertexId>& out,
                          const IndexAccessorDirections& directions = {}) override {
        std::string table = vidxTableById(index_id);
        const bool unique = indexIsUnique(index_id);
        auto vals = values;
        auto dirs = directions;
        return scanIndexCursor<VertexId>(
            out,
            [this, table, vals, dirs = std::move(dirs), unique]() {
                return store_.createIndexEqualityCursor(session_, table, vals, dirs, unique);
            },
            [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
    }

    folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndexIdPrefix(uint32_t index_id, const std::vector<PropertyValue>& values, size_t prefix_col,
                                std::vector<VertexId>& out, const IndexAccessorDirections& directions = {}) override {
        std::string table = vidxTableById(index_id);
        const bool unique = indexIsUnique(index_id);
        auto encoded = IndexKeyCodec::encodePrefix(values, prefix_col, directions);
        return scanIndexCursor<VertexId>(
            out,
            [this, table, encoded = std::move(encoded), unique]() {
                return store_.createIndexPrefixCursor(session_, table, encoded, unique);
            },
            [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
    }

    folly::coro::Task<std::optional<VertexId>>
    lookupVertexByPrimaryKey(uint32_t index_id, const std::vector<PropertyValue>& values) override {
        std::string table = vidxTableById(index_id);
        const bool unique = indexIsUnique(index_id);
        auto vals = values;
        // 唯一/PK 索引 key（索引值）本身唯一，value 里存 entity_id；直接返回其 owner。
        // 唯一/PK 索引固定 ASC。
        auto best = co_await dispatch([this, &table, &vals, unique]() -> std::optional<VertexId> {
            auto cursor = store_.createIndexEqualityCursor(session_, table, vals, {}, unique);
            if (!cursor || !cursor->valid())
                return std::nullopt;
            return static_cast<VertexId>(cursor->entityId());
        });
        co_return best;
    }

    folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndexIdRange(uint32_t index_id, const std::optional<std::vector<PropertyValue>>& start,
                               const std::optional<std::vector<PropertyValue>>& end, std::vector<VertexId>& out,
                               bool start_inclusive = false, bool end_inclusive = false,
                               const IndexAccessorDirections& directions = {}, bool reverse = false) override {
        std::string table = vidxTableById(index_id);
        const bool unique = indexIsUnique(index_id);
        auto s = start;
        auto e = end;
        auto dirs = directions;
        return scanIndexCursor<VertexId>(
            out,
            [this, table, s, e, start_inclusive, end_inclusive, dirs = std::move(dirs), unique, reverse]() {
                return store_.createIndexRangeCursor(session_, table, s, e, start_inclusive, end_inclusive, dirs,
                                                     unique, reverse);
            },
            [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
    }

    // ==================== Edge Index Scan ====================

    folly::coro::AsyncGenerator<std::span<const EdgeIndexScanEntry>>
    scanEdgesByIndex(EdgeLabelId label_id, uint16_t prop_id, const PropertyValue& value,
                     std::vector<EdgeIndexScanEntry>& out, bool ascending = true) override {
        std::string table = eidxTable(label_id, prop_id);
        const bool unique = tableIsUnique(table);
        auto val = value;
        return scanIndexCursor<EdgeIndexScanEntry>(
            out,
            [this, table, val, ascending, unique]() {
                return store_.createIndexEqualityCursor(session_, table, val, ascending, unique);
            },
            [](const ISyncGraphDataStore::IIndexScanCursor& c) {
                EdgeIndexScanEntry entry;
                entry.edge_id = c.entityId();
                ValueCodec::decodeEdgeAdjacency(c.value(), entry.src_id, entry.dst_id, entry.label_id);
                return entry;
            });
    }

    folly::coro::AsyncGenerator<std::span<const EdgeIndexScanEntry>>
    scanEdgesByIndexComposite(EdgeLabelId label_id, const std::vector<uint16_t>& prop_ids,
                              const std::vector<PropertyValue>& values, std::vector<EdgeIndexScanEntry>& out,
                              const IndexAccessorDirections& directions = {}) override {
        std::string table = eidxCompositeTable(label_id, prop_ids);
        const bool unique = tableIsUnique(table);
        auto vals = values;
        auto dirs = directions;
        return scanIndexCursor<EdgeIndexScanEntry>(
            out,
            [this, table, vals, dirs = std::move(dirs), unique]() {
                return store_.createIndexEqualityCursor(session_, table, vals, dirs, unique);
            },
            [](const ISyncGraphDataStore::IIndexScanCursor& c) {
                EdgeIndexScanEntry entry;
                entry.edge_id = c.entityId();
                ValueCodec::decodeEdgeAdjacency(c.value(), entry.src_id, entry.dst_id, entry.label_id);
                return entry;
            });
    }

    folly::coro::AsyncGenerator<std::span<const EdgeIndexScanEntry>>
    scanEdgesByIndexRange(EdgeLabelId label_id, uint16_t prop_id, const std::optional<PropertyValue>& start,
                          const std::optional<PropertyValue>& end, std::vector<EdgeIndexScanEntry>& out,
                          bool ascending = true) override {
        std::string table = eidxTable(label_id, prop_id);
        const bool unique = tableIsUnique(table);
        auto s = start;
        auto e = end;
        return scanIndexCursor<EdgeIndexScanEntry>(
            out,
            [this, table, s, e, ascending, unique]() {
                return store_.createIndexRangeCursor(session_, table, s, e, false, false, ascending, unique);
            },
            [](const ISyncGraphDataStore::IIndexScanCursor& c) {
                EdgeIndexScanEntry entry;
                entry.edge_id = c.entityId();
                ValueCodec::decodeEdgeAdjacency(c.value(), entry.src_id, entry.dst_id, entry.label_id);
                return entry;
            });
    }

    folly::coro::AsyncGenerator<std::span<const EdgeIndexScanEntry>> scanEdgesByIndexRangeComposite(
        EdgeLabelId label_id, const std::vector<uint16_t>& prop_ids,
        const std::optional<std::vector<PropertyValue>>& start, const std::optional<std::vector<PropertyValue>>& end,
        std::vector<EdgeIndexScanEntry>& out, const IndexAccessorDirections& directions = {}) override {
        std::string table = eidxCompositeTable(label_id, prop_ids);
        const bool unique = tableIsUnique(table);
        auto s = start;
        auto e = end;
        auto dirs = directions;
        return scanIndexCursor<EdgeIndexScanEntry>(
            out,
            [this, table, s, e, dirs = std::move(dirs), unique]() {
                return store_.createIndexRangeCursor(session_, table, s, e, false, false, dirs, unique);
            },
            [](const ISyncGraphDataStore::IIndexScanCursor& c) {
                EdgeIndexScanEntry entry;
                entry.edge_id = c.entityId();
                ValueCodec::decodeEdgeAdjacency(c.value(), entry.src_id, entry.dst_id, entry.label_id);
                return entry;
            });
    }

    // ==================== Delete Operations ====================

    folly::coro::Task<bool> deleteVertex(VertexId vid) override {
        auto ok = co_await dispatch([this, vid]() { return store_.deleteVertex(session_, vid); });
        co_return ok;
    }

    folly::coro::Task<bool> deleteEdge(EdgeId eid, EdgeLabelId label_id, VertexId src_id, VertexId dst_id) override {
        auto ok = co_await dispatch([this, eid, label_id, src_id, dst_id]() {
            return store_.deleteEdge(session_, eid, label_id, src_id, dst_id);
        });
        co_return ok;
    }

    folly::coro::Task<bool> deleteEdgeProperty(EdgeId eid, EdgeLabelId label_id, uint16_t prop_id) override {
        auto ok = co_await dispatch(
            [this, eid, label_id, prop_id]() { return store_.deleteEdgeProperty(session_, label_id, eid, prop_id); });
        co_return ok;
    }

    folly::coro::Task<bool> putEdgeProperty(EdgeId eid, EdgeLabelId label_id, uint16_t prop_id,
                                            const PropertyValue& value) override {
        auto val = value;
        auto ok = co_await dispatch([this, eid, label_id, prop_id, val = std::move(val)]() {
            return store_.putEdgeProperty(session_, label_id, eid, prop_id, val);
        });
        co_return ok;
    }

    // ==================== Batch Write ====================

    folly::coro::Task<void> batchInsertVertices(std::vector<BatchVertexEntry> entries,
                                                const std::unordered_map<LabelId, LabelDef>& label_defs) override {
        co_await dispatchVoid([this, entries = std::move(entries), &label_defs]() {
            GraphSession& session = session_;
            for (const auto& e : entries) {
                store_.insertVertex(
                    session, e.vid,
                    std::span<const std::pair<LabelId, Properties>>{e.label_props.data(), e.label_props.size()});
                // 顶点数据与索引条目同事务，避免「顶点已提交、索引没跟上」
                auto index_entries = collectVertexIndexEntriesFromLabelProps(label_defs, e.label_props, e.vid);
                insertVertexIndexEntries(store_, session, index_entries);
                if (session.transaction_failed())
                    break;
            }
        });
    }

    folly::coro::Task<void>
    batchInsertEdges(EdgeLabelId edge_label_id, std::vector<BatchEdgeEntry> entries,
                     const std::unordered_map<EdgeLabelId, EdgeLabelDef>& edge_label_defs) override {
        co_await dispatchVoid([this, edge_label_id, entries = std::move(entries), &edge_label_defs]() {
            GraphSession& session = session_;
            for (const auto& e : entries) {
                store_.insertEdge(session, e.eid, e.src_id, e.dst_id, edge_label_id, e.props);
                auto index_entries =
                    collectEdgeIndexEntries(edge_label_defs, edge_label_id, e.eid, e.src_id, e.dst_id, e.props);
                insertEdgeIndexEntries(store_, session, index_entries);
                if (session.transaction_failed())
                    break;
            }
        });
    }

private:
    IndexRuntimeRegistry* effectiveIndexRegistry() const {
        return registry_ != nullptr ? registry_ : store_.indexRegistry();
    }

    bool indexIsUnique(uint32_t index_id) const {
        if (auto* registry = effectiveIndexRegistry()) {
            if (auto runtime = registry->find(index_id))
                return runtime->unique();
        }
        const auto& pin = session_.schemaPin();
        if (pin.valid && pin.schema) {
            if (auto index = pin.schema->findIndexById(index_id))
                return index->unique;
        }
        return false;
    }

    bool tableIsUnique(const std::string& table) const {
        if (auto* registry = effectiveIndexRegistry()) {
            if (auto unique = registry->tableUnique(table))
                return *unique;
        }
        const auto& pin = session_.schemaPin();
        if (!pin.valid || !pin.schema)
            return false;
        for (const auto& [lid, label] : pin.schema->labels) {
            for (const auto& index : label.indexes) {
                if (indexTableName(index, lid, false) == table)
                    return index.unique;
            }
        }
        for (const auto& [elid, label] : pin.schema->edge_labels) {
            for (const auto& index : label.indexes) {
                if (indexTableName(index, elid, true) == table)
                    return index.unique;
            }
        }
        return false;
    }

    /// 游标式扫描的统一驱动：第一次 dispatch 同时**创建 cursor 并填充首批**，
    /// 后续每批再 dispatch；扫描结果填进调用方传入的 `out`，batch 之间复用
    /// 同一 vector（不每批构造临时 vector），yield 的 span 只在本次 batch 内有效。
    template <typename Entry, typename MakeCursor, typename Fetch>
    folly::coro::AsyncGenerator<std::span<const Entry>> scanCursorStream(std::vector<Entry>& out,
                                                                         MakeCursor make_cursor, Fetch fetch) {
        auto cursor = co_await dispatch([&]() {
            auto created = make_cursor();
            out.clear();
            if (created) {
                fetch(*created, out);
                if (!out.empty())
                    recordWtScanRows(out.size());
            }
            return created;
        });
        if (!cursor || out.empty())
            co_return;
        co_yield std::span<const Entry>(out);
        if (!cursor->valid())
            co_return;

        while (true) {
            const bool has_more = co_await dispatch([&]() {
                out.clear();
                fetch(*cursor, out);
                if (!out.empty())
                    recordWtScanRows(out.size());
                return !out.empty();
            });
            if (!has_more)
                co_return;
            co_yield std::span<const Entry>(out);
            if (!cursor->valid())
                co_return;
        }
    }

    /// 索引扫描的统一流式驱动：cursor 在 IO 线程创建并填充首批，
    /// 每批只拉 BATCH 条 ⇒ 内存 O(batch) ✓。
    template <typename Entry, typename MakeCursor, typename Convert>
    folly::coro::AsyncGenerator<std::span<const Entry>> scanIndexCursor(std::vector<Entry>& out, MakeCursor make_cursor,
                                                                        Convert convert) {
        return scanCursorStream<Entry>(out, std::move(make_cursor),
                                       [convert = std::move(convert)](auto& cursor, std::vector<Entry>& batch) {
                                           constexpr size_t BATCH = 1024;
                                           batch.reserve(BATCH);
                                           for (size_t i = 0; i < BATCH && cursor.valid(); ++i) {
                                               batch.push_back(convert(cursor));
                                               cursor.next();
                                           }
                                       });
    }

    struct IoStats {
        uint64_t dispatches = 0;
        std::shared_ptr<StorageOpCounters> seeks = std::make_shared<StorageOpCounters>();
        std::unordered_map<uint32_t, uint64_t> by_line;
        std::unordered_map<uint32_t, std::string> line_names;
    };

    static bool ioTraceEnabled() {
        static const bool enabled = std::getenv(config::kEnvIoTrace) != nullptr;
        return enabled;
    }

    static std::string shortFunctionName(const std::source_location& loc) {
        std::string_view fn = loc.function_name();
        constexpr std::string_view prefix = "eugraph::AsyncGraphDataStore::";
        if (auto pos = fn.find(prefix); pos != std::string_view::npos)
            fn = fn.substr(pos + prefix.size());
        if (auto pos = fn.find('('); pos != std::string_view::npos)
            fn = fn.substr(0, pos);
        if (auto pos = fn.rfind(' '); pos != std::string_view::npos)
            fn = fn.substr(pos + 1);
        return std::string(fn);
    }

    void recordDispatch(const std::source_location& loc) {
        ++io_stats_.dispatches;
        auto& count = io_stats_.by_line[loc.line()];
        if (count == 0)
            io_stats_.line_names[loc.line()] = shortFunctionName(loc);
        ++count;
    }

    template <typename F>
    folly::coro::Task<std::invoke_result_t<F>> dispatch(F func,
                                                        std::source_location loc = std::source_location::current()) {
        return dispatchImpl(std::move(func), /*force_io_pool=*/false, loc);
    }

    /// Session control (BEGIN/COMMIT/ROLLBACK) must stay on the storage IO pool
    /// even when data calls run inline or on the compute pool: a commit may
    /// fsync and must not occupy a query slot.
    template <typename F>
    folly::coro::Task<std::invoke_result_t<F>>
    dispatchOnIoPool(F func, std::source_location loc = std::source_location::current()) {
        return dispatchImpl(std::move(func), /*force_io_pool=*/true, loc);
    }

    template <typename F>
    folly::coro::Task<std::invoke_result_t<F>> dispatchImpl(F func, bool force_io_pool, std::source_location loc) {
        const bool trace = ioTraceEnabled();
        if (trace)
            recordDispatch(loc);
        // Which counter object this call is charged to: the counters the
        // traced operator installed for this statement segment, else the
        // statement-level counters. Statement-scoped shared_ptr, never TLS: the
        // old thread-local carried another statement's (possibly destroyed)
        // counters across thread migrations -- the PROFILE + concurrency crash
        // (#310). Capturing the shared_ptr also keeps the object alive until the
        // queued IO lambda finishes, even if the query is cancelled meanwhile.
        std::shared_ptr<StorageOpCounters> counters =
            (profile_state_ && profile_state_->current) ? profile_state_->current : profile_counters_;
        if (counters) {
            recordIoDispatch(counters.get());
            auto wrapped = [func = std::move(func),
                            counters = std::move(counters)]() mutable -> std::invoke_result_t<F> {
                StorageOpMetricsScope scope(counters);
                return func();
            };
            return force_io_pool ? io_.dispatchOnIoPool(std::move(wrapped)) : io_.dispatch(std::move(wrapped));
        }
        if (!trace)
            return force_io_pool ? io_.dispatchOnIoPool(std::move(func)) : io_.dispatch(std::move(func));

        auto statement_counters = io_stats_.seeks;
        auto wrapped = [func = std::move(func),
                        statement_counters = std::move(statement_counters)]() mutable -> std::invoke_result_t<F> {
            StorageOpMetricsScope scope(statement_counters.get());
            return func();
        };
        return force_io_pool ? io_.dispatchOnIoPool(std::move(wrapped)) : io_.dispatch(std::move(wrapped));
    }

    template <typename F>
    folly::coro::Task<void> dispatchVoid(F func, std::source_location loc = std::source_location::current()) {
        return dispatchVoidImpl(std::move(func), /*force_io_pool=*/false, loc);
    }

    template <typename F>
    folly::coro::Task<void> dispatchVoidOnIoPool(F func, std::source_location loc = std::source_location::current()) {
        return dispatchVoidImpl(std::move(func), /*force_io_pool=*/true, loc);
    }

    template <typename F>
    folly::coro::Task<void> dispatchVoidImpl(F func, bool force_io_pool, std::source_location loc) {
        const bool trace = ioTraceEnabled();
        if (trace)
            recordDispatch(loc);
        // Same rule as dispatch(): statement-scoped counters, never TLS (#310).
        std::shared_ptr<StorageOpCounters> counters =
            (profile_state_ && profile_state_->current) ? profile_state_->current : profile_counters_;
        if (counters) {
            recordIoDispatch(counters.get());
            auto wrapped = [func = std::move(func), counters = std::move(counters)]() mutable {
                StorageOpMetricsScope scope(counters);
                func();
            };
            return force_io_pool ? io_.dispatchVoidOnIoPool(std::move(wrapped)) : io_.dispatchVoid(std::move(wrapped));
        }
        if (!trace)
            return force_io_pool ? io_.dispatchVoidOnIoPool(std::move(func)) : io_.dispatchVoid(std::move(func));

        auto statement_counters = io_stats_.seeks;
        auto wrapped = [func = std::move(func), statement_counters = std::move(statement_counters)]() mutable {
            StorageOpMetricsScope scope(statement_counters.get());
            func();
        };
        return force_io_pool ? io_.dispatchVoidOnIoPool(std::move(wrapped)) : io_.dispatchVoid(std::move(wrapped));
    }

    ISyncGraphDataStore& store_;
    IoScheduler& io_;
    GraphSession& session_;
    IoStats io_stats_;
    std::shared_ptr<StorageOpCounters> profile_counters_;
    /// Per-statement "current operator counters" slot (owned by QueryContext;
    /// the facade only borrows it for the statement's lifetime).
    StorageProfileState* profile_state_ = nullptr;
    IndexRuntimeRegistry* registry_ = nullptr;
};

} // namespace eugraph
