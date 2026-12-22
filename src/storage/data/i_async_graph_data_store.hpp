#pragma once

#include "common/types/graph_types.hpp"
#include "storage/data/i_sync_graph_data_store.hpp"
#include "storage/storage_op_metrics.hpp"

#include <folly/coro/AsyncGenerator.h>
#include <folly/coro/Task.h>

#include <memory>
#include <optional>
#include <span>
#include <unordered_map>
#include <vector>

namespace eugraph {

class GraphSession;
class IndexRuntimeRegistry;

/// Per-statement holder for the counters storage calls are charged to right
/// now (see StorageProfileState in storage/storage_op_metrics.hpp).
struct StorageProfileState;

/// Async graph data store interface.
/// Compute layer depends on this interface instead of sync types.
///
/// 只做异步门面（docs/storage/session-cursor-pool-design.md §2 / §3）：
///  - 实现**构造即绑定语句会话**（每个语句一个轻量实例）；DDL 内部走 admin session ✓
///  - 本接口**不**开/提交/回滚事务 ✗（归 GraphSession ✓）、**不**管池 ✗（归 GraphInstance ✓）
class IAsyncGraphDataStore {
public:
    virtual ~IAsyncGraphDataStore() = default;

    /// Counters the storage calls issued *now* are charged to. The traced
    /// operator installs its own counters here while it runs; the statement's
    /// async store reads them per dispatch. Statement-scoped, no TLS (#310).
    virtual StorageOpCounters* currentStorageCounters() const {
        return nullptr;
    }

    // ==================== 在线索引构建（可选）====================
    /// 每图索引运行时注册表；null ⇒ 老行为（直接写索引表）。
    virtual IndexRuntimeRegistry* indexRegistry() const {
        return nullptr;
    }
    /// 本语句绑定的会话（准入守卫挂到它上面，I6）；null ⇒ 不支持准入。
    virtual GraphSession* graphSession() {
        return nullptr;
    }

    // 数据 op 由**构造即绑定会话**的实现执行（见 AsyncGraphDataStore）：
    // 每个语句一个轻量实例，不共享会话；DDL 仍走内部 admin session ✓。

    // ==================== DDL ====================

    /// Create storage tables for a new label (async dispatch to IO pool).
    virtual folly::coro::Task<bool> createLabel(LabelId label_id) = 0;

    /// Create storage tables for a new edge label (async dispatch to IO pool).
    virtual folly::coro::Task<bool> createEdgeLabel(EdgeLabelId edge_label_id) = 0;

    // Vertex Properties
    virtual folly::coro::Task<std::optional<Properties>> getVertexProperties(VertexId vid, LabelId label_id) = 0;
    /// Projection-aware variant: fetch only specified property IDs. Default delegates to full fetch.
    virtual folly::coro::Task<std::optional<Properties>>
    getVertexProperties(VertexId vid, LabelId label_id, const std::vector<uint16_t>& /*projection*/) {
        return getVertexProperties(vid, label_id);
    }
    /// Single-property convenience wrapper. Returns the value at index prop_id
    /// from the full Properties vector, or std::nullopt if not present.
    folly::coro::Task<std::optional<PropertyValue>> getVertexProperty(VertexId vid, LabelId label_id,
                                                                      uint16_t prop_id) {
        auto props = co_await getVertexProperties(vid, label_id);
        if (props && prop_id < props->size())
            co_return (*props)[prop_id];
        co_return std::nullopt;
    }
    virtual folly::coro::Task<LabelIdSet> getVertexLabels(VertexId vid) = 0;
    virtual folly::coro::Task<std::vector<LabelIdSet>> getVertexLabelsBatch(const std::vector<VertexId>& vids) = 0;
    /// Membership-only batch label check. The default delegates to the full
    /// label fetch; the WT implementation probes the per-label forward index.
    virtual folly::coro::Task<std::vector<uint8_t>>
    matchVertexLabelsBatch(const std::vector<VertexId>& vids, const std::vector<LabelId>& required_labels) {
        auto labels = co_await getVertexLabelsBatch(vids);
        std::vector<uint8_t> out(vids.size(), 0);
        for (size_t i = 0; i < vids.size() && i < labels.size(); ++i) {
            bool matches = true;
            for (LabelId need : required_labels) {
                if (labels[i].find(need) == labels[i].end()) {
                    matches = false;
                    break;
                }
            }
            out[i] = matches ? 1 : 0;
        }
        co_return out;
    }
    /// Labels + all properties for each vid, one IO dispatch / one prefix scan per vertex.
    virtual folly::coro::Task<std::vector<ISyncGraphDataStore::VertexDataBatchEntry>>
    batchGetVertexData(const std::vector<VertexId>& vids) = 0;

    // Edge Properties
    virtual folly::coro::Task<std::optional<Properties>> getEdgeProperties(EdgeLabelId label_id, EdgeId eid) = 0;
    /// Projection-aware variant: fetch only specified property IDs. Default delegates to full fetch.
    virtual folly::coro::Task<std::optional<Properties>>
    getEdgeProperties(EdgeLabelId label_id, EdgeId eid, const std::vector<uint16_t>& /*projection*/) {
        return getEdgeProperties(label_id, eid);
    }
    /// Single-property convenience wrapper.
    folly::coro::Task<std::optional<PropertyValue>> getEdgeProperty(EdgeLabelId label_id, EdgeId eid,
                                                                    uint16_t prop_id) {
        auto props = co_await getEdgeProperties(label_id, eid);
        if (props && prop_id < props->size())
            co_return (*props)[prop_id];
        co_return std::nullopt;
    }
    /// Batch single-property fetch for multiple edges (same label, same property).
    /// Reduces N+1 coroutine/IO dispatch overhead in projection extraction.
    virtual folly::coro::Task<std::vector<std::optional<PropertyValue>>>
    getEdgePropertyBatch(EdgeLabelId label_id, const std::vector<EdgeId>& edge_ids, uint16_t prop_id) = 0;

    /// Batch vertex property fetch for multiple vertices (same label, same projection).
    /// Reduces N+1 call overhead in Expand operator.
    virtual folly::coro::Task<std::vector<std::optional<Properties>>>
    batchGetVertexProperties(const std::vector<VertexId>& vids, LabelId label_id,
                             const std::vector<uint16_t>& /*projection*/) {
        std::vector<std::optional<Properties>> results;
        results.reserve(vids.size());
        for (auto vid : vids) {
            results.push_back(co_await getVertexProperties(vid, label_id));
        }
        co_return results;
    }

    /// Batch multi-label coalesce property fetch. Default: per-vertex point
    /// lookups; the storage implementation overrides with one prefix scan.
    virtual folly::coro::Task<std::vector<std::vector<PropertyValue>>>
    batchGetVertexCoalesceProperties(const std::vector<VertexId>& vids,
                                     const std::vector<std::pair<LabelId, uint16_t>>& candidates) {
        std::vector<std::vector<PropertyValue>> out;
        out.reserve(vids.size());
        for (auto vid : vids) {
            std::vector<PropertyValue> values;
            for (const auto& [lid, pid] : candidates) {
                auto v = co_await getVertexProperty(vid, lid, pid);
                if (v)
                    values.push_back(*v);
            }
            out.push_back(std::move(values));
        }
        co_return out;
    }

    /// Labels + coalesced candidates in one batch. Default falls back to the
    /// two existing batch calls; storage overrides with one prefix scan.
    virtual folly::coro::Task<std::vector<ISyncGraphDataStore::CoalescedVertexData>>
    batchGetVertexCoalesceData(const std::vector<VertexId>& vids,
                               const std::vector<std::pair<LabelId, uint16_t>>& candidates) {
        auto values = co_await batchGetVertexCoalesceProperties(vids, candidates);
        auto labels = co_await getVertexLabelsBatch(vids);
        std::vector<ISyncGraphDataStore::CoalescedVertexData> out(vids.size());
        for (size_t i = 0; i < vids.size() && i < values.size() && i < labels.size(); ++i) {
            out[i].values = std::move(values[i]);
            out[i].labels = std::move(labels[i]);
        }
        co_return out;
    }

    // Vertex Property Write
    virtual folly::coro::Task<bool> putVertexProperty(VertexId vid, LabelId label_id, uint16_t prop_id,
                                                      const PropertyValue& value) = 0;
    virtual folly::coro::Task<bool> putVertexProperties(VertexId vid, LabelId label_id, const Properties& props) = 0;
    virtual folly::coro::Task<bool> deleteVertexProperty(VertexId vid, LabelId label_id, uint16_t prop_id) = 0;
    virtual folly::coro::Task<bool> deleteEdgeProperty(EdgeId eid, EdgeLabelId label_id, uint16_t prop_id) = 0;
    virtual folly::coro::Task<bool> putEdgeProperty(EdgeId eid, EdgeLabelId label_id, uint16_t prop_id,
                                                    const PropertyValue& value) = 0;

    // Vertex Label Write
    virtual folly::coro::Task<bool> addVertexLabel(VertexId vid, LabelId label_id) = 0;
    virtual folly::coro::Task<bool> removeVertexLabel(VertexId vid, LabelId label_id) = 0;

    // Vertex Scan
    virtual folly::coro::AsyncGenerator<std::span<const VertexId>> scanVerticesByLabel(LabelId label_id,
                                                                                       std::vector<VertexId>& out) = 0;
    virtual folly::coro::AsyncGenerator<std::span<const VertexId>> scanAllVertices(std::vector<VertexId>& out) = 0;

    // Edge Scan
    virtual folly::coro::AsyncGenerator<std::span<const ISyncGraphDataStore::EdgeIndexEntry>>
    scanEdges(VertexId vid, Direction direction, std::optional<EdgeLabelId> label_filter,
              std::vector<ISyncGraphDataStore::EdgeIndexEntry>& out) = 0;
    struct BatchedEdge {
        VertexId src_id;
        ISyncGraphDataStore::EdgeIndexEntry entry;
    };
    virtual folly::coro::AsyncGenerator<std::vector<BatchedEdge>>
    scanEdgesBatch(const std::vector<VertexId>& src_ids, Direction direction,
                   std::optional<EdgeLabelId> label_filter) = 0;
    virtual folly::coro::AsyncGenerator<std::span<const ISyncGraphDataStore::EdgeIndexEntry>>
    scanEdgesExact(VertexId vid, Direction direction, EdgeLabelId label_id, VertexId neighbor_id,
                   std::vector<ISyncGraphDataStore::EdgeIndexEntry>& out) = 0;
    /// One hit of scanEdgesExactBatch, tagged with the query that produced it.
    struct BatchedExactEdge {
        size_t query_index;
        ISyncGraphDataStore::EdgeIndexEntry entry;
    };
    /// Batch exact lookup: one IO dispatch (per chunk) for many point seeks.
    virtual folly::coro::AsyncGenerator<std::vector<BatchedExactEdge>>
    scanEdgesExactBatch(const std::vector<ISyncGraphDataStore::ExactEdgeQuery>& queries) = 0;

    // Edge Type Scan
    virtual folly::coro::AsyncGenerator<std::span<const ISyncGraphDataStore::EdgeTypeIndexEntry>>
    scanEdgesByType(EdgeLabelId label_id, std::optional<VertexId> src_filter, std::optional<VertexId> dst_filter,
                    std::vector<ISyncGraphDataStore::EdgeTypeIndexEntry>& out) = 0;

    // Write Operations
    virtual folly::coro::Task<bool> insertVertex(VertexId vid,
                                                 std::span<const std::pair<LabelId, Properties>> label_props) = 0;
    virtual folly::coro::Task<bool> insertEdge(EdgeId eid, VertexId src_id, VertexId dst_id, EdgeLabelId label_id,
                                               const Properties& props) = 0;
    virtual folly::coro::Task<bool> deleteVertex(VertexId vid) = 0;
    virtual folly::coro::Task<bool> deleteEdge(EdgeId eid, EdgeLabelId label_id, VertexId src_id, VertexId dst_id) = 0;

    // Index Operations
    virtual folly::coro::Task<bool> createIndex(const std::string& table_name) = 0;
    virtual folly::coro::Task<bool> dropIndex(const std::string& table_name) = 0;
    virtual folly::coro::Task<bool> insertIndexEntry(const std::string& table, const PropertyValue& value,
                                                     uint64_t entity_id, bool ascending = true) = 0;
    virtual folly::coro::Task<bool> insertIndexEntry(const std::string& table, const std::vector<PropertyValue>& values,
                                                     uint64_t entity_id,
                                                     const IndexAccessorDirections& directions = {}) = 0;
    virtual folly::coro::Task<bool> insertIndexEntry(const std::string& table, const PropertyValue& value,
                                                     uint64_t entity_id, std::string payload,
                                                     bool ascending = true) = 0;
    virtual folly::coro::Task<bool> insertIndexEntry(const std::string& table, const std::vector<PropertyValue>& values,
                                                     uint64_t entity_id, std::string payload,
                                                     const IndexAccessorDirections& directions = {}) = 0;
    virtual folly::coro::Task<bool> deleteIndexEntry(const std::string& table, const PropertyValue& value,
                                                     uint64_t entity_id, bool ascending = true) = 0;
    virtual folly::coro::Task<bool> deleteIndexEntry(const std::string& table, const std::vector<PropertyValue>& values,
                                                     uint64_t entity_id,
                                                     const IndexAccessorDirections& directions = {}) = 0;
    virtual folly::coro::Task<UniqueIndexInsertResult>
    insertUniqueIndexEntry(const std::string& table, const std::vector<PropertyValue>& values, uint64_t entity_id,
                           std::string_view payload = {}, const IndexAccessorDirections& directions = {}) = 0;
    virtual folly::coro::Task<bool> deleteUniqueIndexEntry(const std::string& table,
                                                           const std::vector<PropertyValue>& values, uint64_t entity_id,
                                                           const IndexAccessorDirections& directions = {}) = 0;
    virtual folly::coro::Task<bool> checkUniqueConstraint(const std::string& table, const PropertyValue& value,
                                                          bool ascending = true) = 0;
    virtual folly::coro::Task<bool> checkUniqueConstraint(const std::string& table,
                                                          const std::vector<PropertyValue>& values,
                                                          const IndexAccessorDirections& directions = {}) = 0;

    // ==================== 在线索引构建：变更表（delta） ====================

    struct IndexDeltaReplayResult {
        size_t applied = 0;
        std::string last_key; ///< 供续扫；空 = 从头
    };

    /// 写一条变更（与实体写入同一事务，由调用方保证）。
    virtual folly::coro::Task<bool> putDeltaEntry(const std::string& delta_table,
                                                  const std::vector<PropertyValue>& values, uint64_t entity_id,
                                                  bool is_delete, std::string_view payload = {},
                                                  const IndexAccessorDirections& directions = {}) = 0;

    /// 重放一批：按键序应用到索引表、删除已应用的 delta 行；调用方负责事务。
    virtual folly::coro::Task<IndexDeltaReplayResult> replayDeltaBatch(const std::string& index_table,
                                                                       const std::string& delta_table, size_t max_rows,
                                                                       std::string_view start_after = {},
                                                                       bool unique = false) = 0;

    /// 唯一性最终校验（相邻 key 前缀比较）；nullopt = 失败。
    virtual folly::coro::Task<std::optional<bool>> indexHasDuplicateKeys(const std::string& table) = 0;

    // Index Scan
    virtual folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndex(LabelId label_id, uint16_t prop_id, const PropertyValue& value, std::vector<VertexId>& out,
                        bool ascending = true) = 0;
    virtual folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndexPrefix(LabelId label_id, uint16_t prop_id, const PropertyValue& prefix,
                              std::vector<VertexId>& out, bool ascending = true) = 0;
    virtual folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndexComposite(LabelId label_id, const std::vector<uint16_t>& prop_ids,
                                 const std::vector<PropertyValue>& values, std::vector<VertexId>& out,
                                 const IndexAccessorDirections& directions = {}) = 0;
    virtual folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndexCompositePrefix(LabelId label_id, const std::vector<uint16_t>& prop_ids,
                                       const std::vector<PropertyValue>& values, size_t prefix_col,
                                       std::vector<VertexId>& out, const IndexAccessorDirections& directions = {}) = 0;
    virtual folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndexRange(LabelId label_id, uint16_t prop_id, const std::optional<PropertyValue>& start,
                             const std::optional<PropertyValue>& end, std::vector<VertexId>& out,
                             bool start_inclusive = false, bool end_inclusive = false, bool ascending = true) = 0;
    virtual folly::coro::AsyncGenerator<std::span<const VertexId>> scanVerticesByIndexRangeComposite(
        LabelId label_id, const std::vector<uint16_t>& prop_ids, const std::optional<std::vector<PropertyValue>>& start,
        const std::optional<std::vector<PropertyValue>>& end, std::vector<VertexId>& out, bool start_inclusive = false,
        bool end_inclusive = false, const IndexAccessorDirections& directions = {}) = 0;
    virtual folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndexId(uint32_t index_id, const std::vector<PropertyValue>& values, std::vector<VertexId>& out,
                          const IndexAccessorDirections& directions = {}) = 0;
    virtual folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndexIdPrefix(uint32_t index_id, const std::vector<PropertyValue>& values, size_t prefix_col,
                                std::vector<VertexId>& out, const IndexAccessorDirections& directions = {}) = 0;

    /// 主键点查：在 index_id 指定的唯一索引上按完整元组做等值查找，返回其 owner。
    /// 找不到返回 nullopt。唯一/PK 索引固定 ASC，key 唯一，至多一条。
    virtual folly::coro::Task<std::optional<VertexId>>
    lookupVertexByPrimaryKey(uint32_t index_id, const std::vector<PropertyValue>& values) = 0;
    virtual folly::coro::AsyncGenerator<std::span<const VertexId>>
    scanVerticesByIndexIdRange(uint32_t index_id, const std::optional<std::vector<PropertyValue>>& start,
                               const std::optional<std::vector<PropertyValue>>& end, std::vector<VertexId>& out,
                               bool start_inclusive = false, bool end_inclusive = false,
                               const IndexAccessorDirections& directions = {}, bool reverse = false) = 0;

    // Edge Index Scan
    virtual folly::coro::AsyncGenerator<std::span<const EdgeIndexScanEntry>>
    scanEdgesByIndex(EdgeLabelId label_id, uint16_t prop_id, const PropertyValue& value,
                     std::vector<EdgeIndexScanEntry>& out, bool ascending = true) = 0;
    virtual folly::coro::AsyncGenerator<std::span<const EdgeIndexScanEntry>>
    scanEdgesByIndexComposite(EdgeLabelId label_id, const std::vector<uint16_t>& prop_ids,
                              const std::vector<PropertyValue>& values, std::vector<EdgeIndexScanEntry>& out,
                              const IndexAccessorDirections& directions = {}) = 0;
    virtual folly::coro::AsyncGenerator<std::span<const EdgeIndexScanEntry>>
    scanEdgesByIndexRange(EdgeLabelId label_id, uint16_t prop_id, const std::optional<PropertyValue>& start,
                          const std::optional<PropertyValue>& end, std::vector<EdgeIndexScanEntry>& out,
                          bool ascending = true) = 0;
    virtual folly::coro::AsyncGenerator<std::span<const EdgeIndexScanEntry>> scanEdgesByIndexRangeComposite(
        EdgeLabelId label_id, const std::vector<uint16_t>& prop_ids,
        const std::optional<std::vector<PropertyValue>>& start, const std::optional<std::vector<PropertyValue>>& end,
        std::vector<EdgeIndexScanEntry>& out, const IndexAccessorDirections& directions = {}) = 0;

    // Batch write (single transaction, single dispatch)
    struct BatchVertexEntry {
        VertexId vid;
        std::vector<std::pair<LabelId, Properties>> label_props;
    };
    struct BatchEdgeEntry {
        EdgeId eid;
        VertexId src_id;
        VertexId dst_id;
        Properties props;
    };
    /// 批量写入顶点，并**在同一事务内维护索引条目**（与查询写路径语义一致）。
    /// label_defs 为该图的标签定义（索引定义在其中）；调用方从元数据服务取。
    virtual folly::coro::Task<void> batchInsertVertices(std::vector<BatchVertexEntry> entries,
                                                        const std::unordered_map<LabelId, LabelDef>& label_defs) = 0;
    /// 批量写入边，并维护边索引条目（同上）。
    virtual folly::coro::Task<void>
    batchInsertEdges(EdgeLabelId edge_label_id, std::vector<BatchEdgeEntry> entries,
                     const std::unordered_map<EdgeLabelId, EdgeLabelDef>& edge_label_defs) = 0;
};

} // namespace eugraph
