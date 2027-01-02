#pragma once

#include "common/types/graph_types.hpp"
#include "storage/data/i_async_graph_data_store.hpp"
#include "storage/data/i_sync_graph_data_store.hpp"
#include "storage/session/session_types.hpp"
#include "storage/storage_op_metrics.hpp"

#include <folly/coro/AsyncGenerator.h>
#include <folly/coro/Task.h>

#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace eugraph {

class GraphSession;
class IndexRuntimeRegistry;
class IoScheduler;

/// Async wrapper around ISyncGraphDataStore.
/// All storage calls are dispatched to the IO thread pool via IoScheduler.
class AsyncGraphDataStore : public IAsyncGraphDataStore {
public:
    /// 构造即绑定语句会话 ✓（三个引用；每个语句构造一个，很轻量）
    /// DDL 由 sync store 在方法内部创建短生命周期 WtSession ✓。
    AsyncGraphDataStore(ISyncGraphDataStore& store, IoScheduler& io, GraphSession& session);
    AsyncGraphDataStore(const AsyncGraphDataStore&) = default;
    AsyncGraphDataStore(AsyncGraphDataStore&&) = default;
    ~AsyncGraphDataStore() override;

    /// Spill/file IO can reuse the statement's IO scheduler without routing
    /// through storage transaction state.
    IoScheduler& ioScheduler() noexcept {
        return io_;
    }

    /// 为某条语句构造一个轻量、绑定该会话的实例（返回值，不堆分配）✓
    [[nodiscard]] AsyncGraphDataStore for_session(GraphSession& session) const;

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
    // Session control always runs on the storage IO pool, never on the query
    // slots: a commit can fsync, and that must not block the compute pool even
    // when data calls run inline / on the same executor.
    folly::coro::Task<bool> beginSession(bool write);
    folly::coro::Task<TxnOutcome> commitSession();
    folly::coro::Task<void> rollbackSession();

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
    [[nodiscard]] std::string ioDispatchSummary() const;

    // ==================== DDL ====================

    folly::coro::Task<bool> createLabel(LabelId label_id) override;
    folly::coro::Task<bool> createEdgeLabel(EdgeLabelId edge_label_id) override;

    // ==================== Vertex Properties ====================

    folly::coro::Task<std::optional<Properties>> getVertexProperties(VertexId vid, LabelId label_id) override;
    folly::coro::Task<std::optional<Properties>> getVertexProperties(VertexId vid, LabelId label_id,
                                                                     const std::vector<uint16_t>& projection) override;
    folly::coro::Task<LabelIdSet> getVertexLabels(VertexId vid) override;
    folly::coro::Task<std::vector<LabelIdSet>> getVertexLabelsBatch(const std::vector<VertexId>& vids) override;
    folly::coro::Task<std::vector<uint8_t>>
    matchVertexLabelsBatch(const std::vector<VertexId>& vids, const std::vector<LabelId>& required_labels) override;
    folly::coro::Task<std::vector<ISyncGraphDataStore::VertexDataBatchEntry>>
    batchGetVertexData(const std::vector<VertexId>& vids) override;
    folly::coro::Task<std::vector<std::optional<Properties>>>
    batchGetVertexProperties(const std::vector<VertexId>& vids, LabelId label_id,
                             const std::vector<uint16_t>& projection) override;
    folly::coro::Task<std::vector<std::vector<PropertyValue>>>
    batchGetVertexCoalesceProperties(const std::vector<VertexId>& vids,
                                     const std::vector<std::pair<LabelId, uint16_t>>& candidates) override;
    folly::coro::Task<std::vector<ISyncGraphDataStore::CoalescedVertexData>>
    batchGetVertexCoalesceData(const std::vector<VertexId>& vids,
                               const std::vector<std::pair<LabelId, uint16_t>>& candidates) override;

    // ==================== Edge Properties ====================

    folly::coro::Task<std::optional<Properties>> getEdgeProperties(EdgeLabelId label_id, EdgeId eid) override;
    folly::coro::Task<std::optional<Properties>> getEdgeProperties(EdgeLabelId label_id, EdgeId eid,
                                                                   const std::vector<uint16_t>& projection) override;
    folly::coro::Task<std::vector<std::optional<PropertyValue>>>
    getEdgePropertyBatch(EdgeLabelId label_id, const std::vector<EdgeId>& edge_ids, uint16_t prop_id) override;

    // ==================== Vertex Scan ====================

    folly::coro::AsyncGenerator<std::span<const VertexId>> scanVerticesByLabel(LabelId label_id,
                                                                               std::vector<VertexId>& out) override;
    folly::coro::AsyncGenerator<std::span<const VertexId>> scanAllVertices(std::vector<VertexId>& out) override;

    // ==================== Edge Scan ====================

    folly::coro::AsyncGenerator<std::span<const ISyncGraphDataStore::EdgeIndexEntry>>
    scanEdges(VertexId vid, Direction direction, std::optional<EdgeLabelId> label_filter,
              std::vector<ISyncGraphDataStore::EdgeIndexEntry>& out) override;
    folly::coro::AsyncGenerator<std::vector<BatchedEdge>>
    scanEdgesBatch(const std::vector<VertexId>& src_ids, Direction direction,
                   std::optional<EdgeLabelId> label_filter) override;
    folly::coro::AsyncGenerator<std::span<const ISyncGraphDataStore::EdgeIndexEntry>>
    scanEdgesExact(VertexId vid, Direction direction, EdgeLabelId label_id, VertexId neighbor_id,
                   std::vector<ISyncGraphDataStore::EdgeIndexEntry>& out) override;
    folly::coro::AsyncGenerator<std::vector<BatchedExactEdge>>
    scanEdgesExactBatch(const std::vector<ISyncGraphDataStore::ExactEdgeQuery>& queries) override;

    // ==================== Edge Type Scan ====================

    folly::coro::AsyncGenerator<std::span<const ISyncGraphDataStore::EdgeTypeIndexEntry>>
    scanEdgesByType(EdgeLabelId label_id, std::optional<VertexId> src_filter, std::optional<VertexId> dst_filter,
                    std::vector<ISyncGraphDataStore::EdgeTypeIndexEntry>& out) override;

    // ==================== Vertex Property Write ====================

    folly::coro::Task<bool> putVertexProperty(VertexId vid, LabelId label_id, uint16_t prop_id,
                                              const PropertyValue& value) override;
    folly::coro::Task<bool> putVertexProperties(VertexId vid, LabelId label_id, const Properties& props) override;
    folly::coro::Task<bool> deleteVertexProperty(VertexId vid, LabelId label_id, uint16_t prop_id) override;

    // ==================== Vertex Label Write ====================

    folly::coro::Task<bool> addVertexLabel(VertexId vid, LabelId label_id) override;
    folly::coro::Task<bool> removeVertexLabel(VertexId vid, LabelId label_id) override;

    // ==================== Write Operations ====================

    folly::coro::Task<bool> insertVertex(VertexId vid,
                                         std::span<const std::pair<LabelId, Properties>> label_props) override;
    folly::coro::Task<bool> insertEdge(EdgeId eid, VertexId src_id, VertexId dst_id, EdgeLabelId label_id,
                                       const Properties& props) override;

    // ==================== Index Operations ====================

    folly::coro::Task<bool> createIndex(const std::string& table_name) override;
    folly::coro::Task<bool> dropIndex(const std::string& table_name) override;
    folly::coro::Task<bool> insertIndexEntry(const std::string& table, const PropertyValue& value, uint64_t entity_id,
                                             bool ascending = true) override;
    folly::coro::Task<bool> insertIndexEntry(const std::string& table, const std::vector<PropertyValue>& values,
                                             uint64_t entity_id,
                                             const IndexAccessorDirections& directions = {}) override;
    folly::coro::Task<bool> insertIndexEntry(const std::string& table, const PropertyValue& value, uint64_t entity_id,
                                             std::string payload, bool ascending = true) override;
    folly::coro::Task<bool> insertIndexEntry(const std::string& table, const std::vector<PropertyValue>& values,
                                             uint64_t entity_id, std::string payload,
                                             const IndexAccessorDirections& directions = {}) override;
    folly::coro::Task<bool> deleteIndexEntry(const std::string& table, const PropertyValue& value, uint64_t entity_id,
                                             bool ascending = true) override;
    folly::coro::Task<bool> deleteIndexEntry(const std::string& table, const std::vector<PropertyValue>& values,
                                             uint64_t entity_id,
                                             const IndexAccessorDirections& directions = {}) override;
    folly::coro::Task<UniqueIndexInsertResult>
    insertUniqueIndexEntry(const std::string& table, const std::vector<PropertyValue>& values, uint64_t entity_id,
                           std::string_view payload = {}, const IndexAccessorDirections& directions = {}) override;
    folly::coro::Task<bool> deleteUniqueIndexEntry(const std::string& table, const std::vector<PropertyValue>& values,
                                                   uint64_t entity_id,
                                                   const IndexAccessorDirections& directions = {}) override;
    folly::coro::Task<bool> putDeltaEntry(const std::string& delta_table, const std::vector<PropertyValue>& values,
                                          uint64_t entity_id, bool is_delete, std::string_view payload = {},
                                          const IndexAccessorDirections& directions = {}) override;
    folly::coro::Task<IndexDeltaReplayResult> replayDeltaBatch(const std::string& index_table,
                                                               const std::string& delta_table, size_t max_rows,
                                                               std::string_view start_after = {},
                                                               bool unique = false) override;
    folly::coro::Task<std::optional<bool>> indexHasDuplicateKeys(const std::string& table) override;
    folly::coro::Task<bool> checkUniqueConstraint(const std::string& table, const PropertyValue& value,
                                                  bool ascending = true) override;
    folly::coro::Task<bool> checkUniqueConstraint(const std::string& table, const std::vector<PropertyValue>& values,
                                                  const IndexAccessorDirections& directions = {}) override;

    // ==================== Index Scan ====================

    folly::coro::AsyncGenerator<std::span<const VertexId>> scanVerticesByIndex(LabelId label_id, uint16_t prop_id,
                                                                               const PropertyValue& value,
                                                                               std::vector<VertexId>& out,
                                                                               bool ascending = true) override;
    folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndexComposite(LabelId label_id, const std::vector<uint16_t>& prop_ids,
                                 const std::vector<PropertyValue>& values, std::vector<VertexId>& out,
                                 const IndexAccessorDirections& directions = {}) override;
    folly::coro::AsyncGenerator<std::span<const VertexId>> scanVerticesByIndexPrefix(LabelId label_id, uint16_t prop_id,
                                                                                     const PropertyValue& prefix,
                                                                                     std::vector<VertexId>& out,
                                                                                     bool ascending = true) override;
    folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndexRange(LabelId label_id, uint16_t prop_id, const std::optional<PropertyValue>& start,
                             const std::optional<PropertyValue>& end, std::vector<VertexId>& out,
                             bool start_inclusive = false, bool end_inclusive = false, bool ascending = true) override;
    folly::coro::AsyncGenerator<std::span<const VertexId>> scanVerticesByIndexRangeComposite(
        LabelId label_id, const std::vector<uint16_t>& prop_ids, const std::optional<std::vector<PropertyValue>>& start,
        const std::optional<std::vector<PropertyValue>>& end, std::vector<VertexId>& out, bool start_inclusive = false,
        bool end_inclusive = false, const IndexAccessorDirections& directions = {}) override;
    folly::coro::AsyncGenerator<std::span<const VertexId>> scanVerticesByIndexCompositePrefix(
        LabelId label_id, const std::vector<uint16_t>& prop_ids, const std::vector<PropertyValue>& values,
        size_t prefix_col, std::vector<VertexId>& out, const IndexAccessorDirections& directions = {}) override;
    folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndexId(uint32_t index_id, const std::vector<PropertyValue>& values, std::vector<VertexId>& out,
                          const IndexAccessorDirections& directions = {}) override;
    folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndexIdPrefix(uint32_t index_id, const std::vector<PropertyValue>& values, size_t prefix_col,
                                std::vector<VertexId>& out, const IndexAccessorDirections& directions = {}) override;
    folly::coro::Task<std::optional<VertexId>>
    lookupVertexByPrimaryKey(uint32_t index_id, const std::vector<PropertyValue>& values) override;
    folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndexIdRange(uint32_t index_id, const std::optional<std::vector<PropertyValue>>& start,
                               const std::optional<std::vector<PropertyValue>>& end, std::vector<VertexId>& out,
                               bool start_inclusive = false, bool end_inclusive = false,
                               const IndexAccessorDirections& directions = {}, bool reverse = false) override;

    // ==================== Edge Index Scan ====================

    folly::coro::AsyncGenerator<std::span<const EdgeIndexScanEntry>>
    scanEdgesByIndex(EdgeLabelId label_id, uint16_t prop_id, const PropertyValue& value,
                     std::vector<EdgeIndexScanEntry>& out, bool ascending = true) override;
    folly::coro::AsyncGenerator<std::span<const EdgeIndexScanEntry>>
    scanEdgesByIndexComposite(EdgeLabelId label_id, const std::vector<uint16_t>& prop_ids,
                              const std::vector<PropertyValue>& values, std::vector<EdgeIndexScanEntry>& out,
                              const IndexAccessorDirections& directions = {}) override;
    folly::coro::AsyncGenerator<std::span<const EdgeIndexScanEntry>>
    scanEdgesByIndexRange(EdgeLabelId label_id, uint16_t prop_id, const std::optional<PropertyValue>& start,
                          const std::optional<PropertyValue>& end, std::vector<EdgeIndexScanEntry>& out,
                          bool ascending = true) override;
    folly::coro::AsyncGenerator<std::span<const EdgeIndexScanEntry>> scanEdgesByIndexRangeComposite(
        EdgeLabelId label_id, const std::vector<uint16_t>& prop_ids,
        const std::optional<std::vector<PropertyValue>>& start, const std::optional<std::vector<PropertyValue>>& end,
        std::vector<EdgeIndexScanEntry>& out, const IndexAccessorDirections& directions = {}) override;

    // ==================== Delete Operations ====================

    folly::coro::Task<bool> deleteVertex(VertexId vid) override;
    folly::coro::Task<bool> deleteEdge(EdgeId eid, EdgeLabelId label_id, VertexId src_id, VertexId dst_id) override;
    folly::coro::Task<bool> deleteEdgeProperty(EdgeId eid, EdgeLabelId label_id, uint16_t prop_id) override;
    folly::coro::Task<bool> putEdgeProperty(EdgeId eid, EdgeLabelId label_id, uint16_t prop_id,
                                            const PropertyValue& value) override;

    // ==================== Batch Write ====================

    folly::coro::Task<void> batchInsertVertices(std::vector<BatchVertexEntry> entries,
                                                const std::unordered_map<LabelId, LabelDef>& label_defs) override;
    folly::coro::Task<void>
    batchInsertEdges(EdgeLabelId edge_label_id, std::vector<BatchEdgeEntry> entries,
                     const std::unordered_map<EdgeLabelId, EdgeLabelDef>& edge_label_defs) override;

private:
    struct Detail;

    struct IoStats {
        uint64_t dispatches = 0;
        std::shared_ptr<StorageOpCounters> seeks = std::make_shared<StorageOpCounters>();
        std::unordered_map<uint32_t, uint64_t> by_line;
        std::unordered_map<uint32_t, std::string> line_names;
    };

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
