#pragma once

#include "common/types/graph_types.hpp"

#include <folly/Function.h>

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace eugraph {

/// Synchronous graph data storage interface.
///
/// **纯读写**（docs/storage/session-cursor-pool-design.md §2）：每个数据操作都接收调用方的
/// `GraphSession&`，内部只用 `session.wt_session()` 与
/// `session.acquire_cursor(table)`（point）/ `acquire_scan_cursor(table)`（扫描）✓。
/// 本接口**不**建连接 ✗、**不**开/提交/回滚事务 ✗、**不**持有事务表 ✗。
class GraphSession;
class IndexRuntimeRegistry;

enum class UniqueIndexInsertResult : uint8_t {
    Applied = 0,
    Duplicate = 1,
    Failed = 2,
};

class ISyncGraphDataStore {
public:
    virtual ~ISyncGraphDataStore() = default;

    // ==================== DDL ====================

    /// Create storage tables for a new label.
    virtual bool createLabel(LabelId label_id) = 0;

    /// Drop storage tables for a label.
    virtual bool dropLabel(LabelId label_id) = 0;

    /// Create storage tables for a new edge label.
    virtual bool createEdgeLabel(EdgeLabelId edge_label_id) = 0;

    /// Drop storage tables for an edge label.
    virtual bool dropEdgeLabel(EdgeLabelId edge_label_id) = 0;

    // ==================== Vertex ====================

    virtual bool insertVertex(GraphSession& session, VertexId vid,
                              std::span<const std::pair<LabelId, Properties>> label_props) = 0;
    virtual bool deleteVertex(GraphSession& session, VertexId vid) = 0;

    // ==================== Vertex Properties ====================

    virtual std::optional<Properties> getVertexProperties(GraphSession& session, VertexId vid, LabelId label_id) = 0;
    virtual std::optional<PropertyValue> getVertexProperty(GraphSession& session, VertexId vid, LabelId label_id,
                                                           uint16_t prop_id) = 0;
    virtual bool putVertexProperty(GraphSession& session, VertexId vid, LabelId label_id, uint16_t prop_id,
                                   const PropertyValue& value) = 0;
    virtual bool putVertexProperties(GraphSession& session, VertexId vid, LabelId label_id,
                                     const Properties& props) = 0;
    virtual bool deleteVertexProperty(GraphSession& session, VertexId vid, LabelId label_id, uint16_t prop_id) = 0;

    // ==================== Vertex Labels ====================

    virtual LabelIdSet getVertexLabels(GraphSession& session, VertexId vid) = 0;
    virtual std::vector<LabelIdSet> getVertexLabelsBatch(GraphSession& session, const std::vector<VertexId>& vids) = 0;
    /// Whether each vertex has every label in `required_labels`.
    ///
    /// This is the membership-only counterpart of getVertexLabelsBatch: the
    /// query engine uses it for destination-label filters, VLE label preload
    /// and EXISTS probes, which never need the full LabelIdSet. The default
    /// implementation keeps the old full-label fetch so existing stores/mocks
    /// remain source-compatible; the WT store overrides it with direct probes
    /// of the per-label forward tables.
    virtual std::vector<uint8_t> matchVertexLabelsBatch(GraphSession& session, const std::vector<VertexId>& vids,
                                                        const std::vector<LabelId>& required_labels) {
        auto labels = getVertexLabelsBatch(session, vids);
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
        return out;
    }
    struct VertexDataBatchEntry {
        LabelIdSet labels;
        std::unordered_map<LabelId, Properties> properties;
    };
    /// Labels + all properties for each vid, one prefix scan per vertex.
    virtual std::vector<VertexDataBatchEntry> getVertexDataBatch(GraphSession& session,
                                                                 const std::vector<VertexId>& vids) = 0;
    virtual std::vector<std::optional<Properties>> getVertexPropertiesBatch(GraphSession& session, LabelId label_id,
                                                                            const std::vector<VertexId>& vids) = 0;
    /// Batch coalesced property fetch: for each vertex, collect values for the
    /// given (label, prop) candidates in one prefix scan. Used by the
    /// multi-label coalesce path to avoid a separate labels fetch.
    virtual std::vector<std::vector<PropertyValue>>
    getVertexCoalescePropertiesBatch(GraphSession& session, const std::vector<VertexId>& vids,
                                     const std::vector<std::pair<LabelId, uint16_t>>& candidates) = 0;
    /// Combined result: coalesced candidate values + the vertex's full label set.
    struct CoalescedVertexData {
        std::vector<PropertyValue> values;
        LabelIdSet labels;
    };
    /// Labels + coalesced candidates in one `{vid}` prefix scan. Default
    /// implementation reuses the two existing batch calls; the storage
    /// implementation overrides it with a single cursor pass.
    virtual std::vector<CoalescedVertexData>
    getVertexCoalesceDataBatch(GraphSession& session, const std::vector<VertexId>& vids,
                               const std::vector<std::pair<LabelId, uint16_t>>& candidates) {
        auto values = getVertexCoalescePropertiesBatch(session, vids, candidates);
        auto labels = getVertexLabelsBatch(session, vids);
        std::vector<CoalescedVertexData> out(vids.size());
        for (size_t i = 0; i < vids.size(); ++i) {
            out[i].values = std::move(values[i]);
            out[i].labels = std::move(labels[i]);
        }
        return out;
    }
    /// Batch fetch of a SUBSET of properties. Default implementation falls back to one
    /// point lookup per (row, property); implementations may override it to read the whole
    /// batch with a single cursor. Semantics must match the fallback exactly: `props` is
    /// sized max(proj)+1, only the requested ids are filled, and a row with none of them
    /// present yields nullopt.
    virtual std::vector<std::optional<Properties>>
    getVertexPropertiesBatchProjected(GraphSession& session, LabelId label_id, const std::vector<VertexId>& vids,
                                      const std::vector<uint16_t>& proj) {
        std::vector<std::optional<Properties>> out;
        out.reserve(vids.size());
        for (VertexId vid : vids) {
            Properties props;
            props.resize(*std::max_element(proj.begin(), proj.end()) + 1);
            bool found = false;
            for (uint16_t pid : proj) {
                auto pv = getVertexProperty(session, vid, label_id, pid);
                if (pv) {
                    props[pid] = std::move(*pv);
                    found = true;
                }
            }
            out.emplace_back(found ? std::optional<Properties>{std::move(props)} : std::nullopt);
        }
        return out;
    }
    virtual bool addVertexLabel(GraphSession& session, VertexId vid, LabelId label_id) = 0;
    virtual bool removeVertexLabel(GraphSession& session, VertexId vid, LabelId label_id) = 0;

    // ==================== Edge Traversal Types ====================

    struct EdgeIndexEntry {
        VertexId neighbor_id;
        EdgeLabelId edge_label_id;
        EdgeId edge_id;
    };

    struct EdgeTypeIndexEntry {
        VertexId src_vertex_id;
        VertexId dst_vertex_id;
        EdgeId edge_id;
    };

    /// One exact `{src}{dir}{label}{neighbor}` lookup for scanEdgesExactBatch.
    /// The batch call reports each hit with its query index so a caller that
    /// batches per-row point lookups can map the entry back to its input row.
    struct ExactEdgeQuery {
        VertexId src_id;
        Direction direction;
        EdgeLabelId label_id;
        VertexId neighbor_id;
    };

    // ==================== Scan Cursors ====================

    class IVertexScanCursor {
    public:
        virtual ~IVertexScanCursor() = default;
        virtual bool valid() const = 0;
        virtual VertexId vertexId() const = 0;
        virtual void next() = 0;
    };

    class IEdgeScanCursor {
    public:
        virtual ~IEdgeScanCursor() = default;
        virtual bool valid() const = 0;
        virtual const EdgeIndexEntry& entry() const = 0;
        virtual void next() = 0;
    };

    class IEdgeTypeScanCursor {
    public:
        virtual ~IEdgeTypeScanCursor() = default;
        virtual bool valid() const = 0;
        virtual const EdgeTypeIndexEntry& entry() const = 0;
        virtual void next() = 0;
    };

    // ==================== Label Index Scan ====================

    virtual void scanVerticesByLabel(GraphSession& session, LabelId label_id,
                                     folly::FunctionRef<bool(VertexId)> callback) = 0;
    virtual std::unique_ptr<IVertexScanCursor> createVertexScanCursor(GraphSession& session, LabelId label_id) = 0;
    /// 全顶点游标（vid 升序、每个点一次）。scanAllVertices() 的回调式接口无法跨批次续扫，
    /// 需要流式输出的算子（AllNodeScan）用它，避免把全图 vid 先收进内存。
    virtual std::unique_ptr<IVertexScanCursor> createAllVertexScanCursor(GraphSession& session) = 0;

    virtual void scanAllVertices(GraphSession& session, folly::FunctionRef<bool(VertexId)> callback) = 0;

    // ==================== Edge ====================

    virtual bool insertEdge(GraphSession& session, EdgeId eid, VertexId src_id, VertexId dst_id, EdgeLabelId label_id,
                            const Properties& props) = 0;
    virtual bool deleteEdge(GraphSession& session, EdgeId eid, EdgeLabelId label_id, VertexId src_id,
                            VertexId dst_id) = 0;

    // ==================== Edge Properties ====================

    virtual std::optional<Properties> getEdgeProperties(GraphSession& session, EdgeLabelId label_id, EdgeId eid) = 0;
    virtual std::optional<PropertyValue> getEdgeProperty(GraphSession& session, EdgeLabelId label_id, EdgeId eid,
                                                         uint16_t prop_id) = 0;
    virtual std::vector<std::optional<PropertyValue>> getEdgePropertyBatch(GraphSession& session, EdgeLabelId label_id,
                                                                           const std::vector<EdgeId>& edge_ids,
                                                                           uint16_t prop_id) = 0;
    virtual bool putEdgeProperty(GraphSession& session, EdgeLabelId label_id, EdgeId eid, uint16_t prop_id,
                                 const PropertyValue& value) = 0;
    virtual bool deleteEdgeProperty(GraphSession& session, EdgeLabelId label_id, EdgeId eid, uint16_t prop_id) = 0;

    // ==================== Edge Traversal ====================

    virtual void scanEdges(GraphSession& session, VertexId vid, Direction direction,
                           std::optional<EdgeLabelId> label_filter,
                           folly::FunctionRef<bool(const EdgeIndexEntry&)> callback) = 0;
    /// One cursor for a whole batch of sources instead of one per vid.
    virtual void scanEdgesBatch(GraphSession& session, const std::vector<VertexId>& src_ids, Direction direction,
                                std::optional<EdgeLabelId> label_filter,
                                folly::FunctionRef<bool(VertexId, const EdgeIndexEntry&)> callback) = 0;
    /// Exact `{src}{dir}{label}{neighbor}` lookup: one B-tree seek instead of
    /// scanning every edge of `src` and filtering by neighbour.
    virtual void scanEdgesExact(GraphSession& session, VertexId vid, Direction direction, EdgeLabelId label_id,
                                VertexId neighbor_id, folly::FunctionRef<bool(const EdgeIndexEntry&)> callback) = 0;
    /// Batch exact lookup: one edge_index cursor serves the whole batch, which
    /// removes the per-row cursor-open + IO-dispatch cost of scanEdgesExact.
    /// `callback` receives the index of the query that produced the entry.
    virtual void scanEdgesExactBatch(GraphSession& session, const std::vector<ExactEdgeQuery>& queries,
                                     folly::FunctionRef<bool(size_t, const EdgeIndexEntry&)> callback) = 0;
    virtual std::unique_ptr<IEdgeScanCursor> createEdgeScanCursor(GraphSession& session, VertexId vid,
                                                                  Direction direction,
                                                                  std::optional<EdgeLabelId> label_filter) = 0;
    virtual void scanEdgesByType(GraphSession& session, EdgeLabelId label_id, std::optional<VertexId> src_filter,
                                 std::optional<VertexId> dst_filter,
                                 folly::FunctionRef<bool(const EdgeTypeIndexEntry&)> callback) = 0;
    virtual std::unique_ptr<IEdgeTypeScanCursor> createEdgeTypeScanCursor(GraphSession& session, EdgeLabelId label_id,
                                                                          std::optional<VertexId> src_filter,
                                                                          std::optional<VertexId> dst_filter) = 0;

    // ==================== Statistics ====================

    virtual uint64_t countVerticesByLabel(GraphSession& session, LabelId label_id) = 0;
    virtual uint64_t countDegree(GraphSession& session, VertexId vid, Direction direction,
                                 std::optional<EdgeLabelId> label_filter) = 0;

    // ==================== Index DDL ====================

    virtual bool createIndex(const std::string& table_name) = 0;
    virtual bool dropIndex(const std::string& table_name) = 0;

    /// 每图索引运行时注册表（批量路径路由用）；null ⇒ legacy 直写索引表。
    virtual IndexRuntimeRegistry* indexRegistry() const {
        return nullptr;
    }
    /// 数据层为会话绑定统计 sink（默认 no-op；生产 SyncGraphDataStore 覆盖）。
    virtual void attachStatsSink(GraphSession& /*session*/) {}

    // ==================== Index Entry Operations ====================

    // 索引条目写入/删除/唯一性检查都必须在**调用方的事务**里完成：
    // 否则条目与实体数据落在不同事务，批量导入时会出现「顶点已提交、索引没跟上」
    // 或者唯一索引与实体写入落在不同事务造成约束/可见性不一致。
    // 方向参数：单列用 bool，复合用按 accessor 顺序的方向表（空 = 全 ASC）。
    virtual bool insertIndexEntry(GraphSession& session, const std::string& table, const PropertyValue& value,
                                  uint64_t entity_id, bool ascending = true) = 0;
    virtual bool insertIndexEntry(GraphSession& session, const std::string& table,
                                  const std::vector<PropertyValue>& values, uint64_t entity_id,
                                  const IndexAccessorDirections& directions = {}) = 0;
    virtual bool insertIndexEntry(GraphSession& session, const std::string& table, const PropertyValue& value,
                                  uint64_t entity_id, std::string_view payload, bool ascending = true) = 0;
    virtual bool insertIndexEntry(GraphSession& session, const std::string& table,
                                  const std::vector<PropertyValue>& values, uint64_t entity_id,
                                  std::string_view payload, const IndexAccessorDirections& directions = {}) = 0;
    virtual bool deleteIndexEntry(GraphSession& session, const std::string& table, const PropertyValue& value,
                                  uint64_t entity_id, bool ascending = true) = 0;
    virtual bool deleteIndexEntry(GraphSession& session, const std::string& table,
                                  const std::vector<PropertyValue>& values, uint64_t entity_id,
                                  const IndexAccessorDirections& directions = {}) = 0;
    /// 唯一索引写入：key = 索引值，value = entity_id + payload；以 WT no-overwrite insert 写入。
    virtual UniqueIndexInsertResult insertUniqueIndexEntry(GraphSession& session, const std::string& table,
                                                           const std::vector<PropertyValue>& values, uint64_t entity_id,
                                                           std::string_view payload = {},
                                                           const IndexAccessorDirections& directions = {}) = 0;
    virtual bool deleteUniqueIndexEntry(GraphSession& session, const std::string& table,
                                        const std::vector<PropertyValue>& values, uint64_t entity_id,
                                        const IndexAccessorDirections& directions = {}) = 0;
    virtual bool checkUniqueConstraint(GraphSession& session, const std::string& table, const PropertyValue& value,
                                       bool ascending = true) = 0;
    virtual bool checkUniqueConstraint(GraphSession& session, const std::string& table,
                                       const std::vector<PropertyValue>& values,
                                       const IndexAccessorDirections& directions = {}) = 0;

    // ==================== 在线索引构建：变更表（delta） ====================

    /// 写一条变更：key 与索引表一致（values..., entity_id），value = `{op, payload}`。
    /// **必须与实体写入同一事务**（由调用方保证）。
    virtual bool putDeltaEntry(GraphSession& session, const std::string& delta_table,
                               const std::vector<PropertyValue>& values, uint64_t entity_id, bool is_delete,
                               std::string_view payload = {}, const IndexAccessorDirections& directions = {}) = 0;

    /// 重放一批：按键序把 delta 应用到 index_table（PUT 写 / DEL 删），应用后删除 delta 行。
    /// 调用方负责事务（begin/commit）；`WT_ROLLBACK` 时必须整事务重试。
    /// 返回本批应用行数；`last_key_out` 供续扫（空 = 从头开始）。
    virtual size_t replayDeltaBatch(GraphSession& session, const std::string& index_table,
                                    const std::string& delta_table, size_t max_rows, std::string_view start_after,
                                    std::string& last_key_out, bool unique = false) = 0;

    /// 唯一性最终校验：索引按键序扫描，相邻 key 的前缀（去掉 8B entity_id）相同 ⇒ 重复。
    /// 返回 nullopt = 扫描失败（会话已标记失败）；false = 无重复。
    virtual std::optional<bool> indexHasDuplicateKeys(GraphSession& session, const std::string& table) = 0;

    // ==================== Index Scan ====================

    virtual void scanIndexEquality(GraphSession& session, const std::string& table, const PropertyValue& value,
                                   folly::FunctionRef<bool(uint64_t)> callback, bool ascending = true,
                                   bool unique = false) = 0;
    virtual void scanIndexEquality(GraphSession& session, const std::string& table,
                                   const std::vector<PropertyValue>& values,
                                   folly::FunctionRef<bool(uint64_t)> callback,
                                   const IndexAccessorDirections& directions = {}, bool unique = false) = 0;
    virtual void scanIndexRange(GraphSession& session, const std::string& table,
                                const std::optional<PropertyValue>& start, const std::optional<PropertyValue>& end,
                                folly::FunctionRef<bool(uint64_t)> callback, bool ascending = true,
                                bool unique = false) = 0;
    virtual void scanIndexRange(GraphSession& session, const std::string& table,
                                const std::optional<std::vector<PropertyValue>>& start,
                                const std::optional<std::vector<PropertyValue>>& end,
                                folly::FunctionRef<bool(uint64_t)> callback,
                                const IndexAccessorDirections& directions = {}, bool unique = false) = 0;

    // ==================== 可恢复的索引扫描 cursor ====================
    // 索引扫描可能命中大量条目；callback 式接口无法跨批次续扫 ⇒ async 层只能先物化全集 ✗。
    // cursor 式接口让 async 层每次只拉 BATCH 条，内存 O(batch) ✓。
    class IIndexScanCursor {
    public:
        virtual ~IIndexScanCursor() = default;
        virtual bool valid() const = 0;
        virtual uint64_t entityId() const = 0;
        /// 索引 value（边索引 = adjacency payload；顶点索引通常为空）✓
        virtual std::string_view value() const = 0;
        virtual void next() = 0;
    };

    virtual std::unique_ptr<IIndexScanCursor> createIndexEqualityCursor(GraphSession& session, const std::string& table,
                                                                        const PropertyValue& value,
                                                                        bool ascending = true, bool unique = false) = 0;
    virtual std::unique_ptr<IIndexScanCursor> createIndexEqualityCursor(GraphSession& session, const std::string& table,
                                                                        const std::vector<PropertyValue>& values,
                                                                        const IndexAccessorDirections& directions = {},
                                                                        bool unique = false) = 0;
    /// Prefix cursor for a raw, already-encoded string prefix (no terminator).
    /// 调用方用 `IndexKeyCodec::encodePrefix(value, ascending)` 编码后再传入。
    virtual std::unique_ptr<IIndexScanCursor> createIndexPrefixCursor(GraphSession& session, const std::string& table,
                                                                      const std::string& prefix,
                                                                      bool unique = false) = 0;
    /// range：start/end 是 value-space 上下界，inclusive 标志在 value-space 定义；
    /// 方向由 `ascending`/`directions` 决定（DESC 分量交换上下界）。
    virtual std::unique_ptr<IIndexScanCursor>
    createIndexRangeCursor(GraphSession& session, const std::string& table, const std::optional<PropertyValue>& start,
                           const std::optional<PropertyValue>& end, bool start_inclusive = false,
                           bool end_inclusive = false, bool ascending = true, bool unique = false) = 0;
    virtual std::unique_ptr<IIndexScanCursor> createIndexRangeCursor(
        GraphSession& session, const std::string& table, const std::optional<std::vector<PropertyValue>>& start,
        const std::optional<std::vector<PropertyValue>>& end, bool start_inclusive = false, bool end_inclusive = false,
        const IndexAccessorDirections& directions = {}, bool unique = false, bool reverse = false) = 0;

    // Index scan that also returns the stored value (for edge indexes with adjacency info)
    virtual void scanIndexEqualityWithValue(GraphSession& session, const std::string& table, const PropertyValue& value,
                                            folly::FunctionRef<bool(uint64_t, std::string_view)> callback,
                                            bool ascending = true, bool unique = false) = 0;
    virtual void scanIndexEqualityWithValue(GraphSession& session, const std::string& table,
                                            const std::vector<PropertyValue>& values,
                                            folly::FunctionRef<bool(uint64_t, std::string_view)> callback,
                                            const IndexAccessorDirections& directions = {}, bool unique = false) = 0;
    virtual void scanIndexRangeWithValue(GraphSession& session, const std::string& table,
                                         const std::optional<PropertyValue>& start,
                                         const std::optional<PropertyValue>& end,
                                         folly::FunctionRef<bool(uint64_t, std::string_view)> callback,
                                         bool ascending = true, bool unique = false) = 0;
    virtual void scanIndexRangeWithValue(GraphSession& session, const std::string& table,
                                         const std::optional<std::vector<PropertyValue>>& start,
                                         const std::optional<std::vector<PropertyValue>>& end,
                                         folly::FunctionRef<bool(uint64_t, std::string_view)> callback,
                                         const IndexAccessorDirections& directions = {}, bool unique = false) = 0;

    // ==================== Index Cleanup ====================
};

} // namespace eugraph
