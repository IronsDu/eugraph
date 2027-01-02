#include "storage/data/async_graph_data_store.hpp"

#include "common/config/env_vars.hpp"
#include "common/types/constants.hpp"
#include "storage/index/index_maintenance.hpp"
#include "storage/index/index_runtime_factory.hpp"
#include "storage/io_scheduler.hpp"
#include "storage/kv/index_key_codec.hpp"
#include "storage/kv/value_codec.hpp"
#include "storage/session/graph_session.hpp"

#include <algorithm>
#include <cstdlib>
#include <source_location>
#include <type_traits>

namespace eugraph {

struct AsyncGraphDataStore::Detail {
    static IndexRuntimeRegistry* effectiveIndexRegistry(const AsyncGraphDataStore& self) {
        return self.registry_ != nullptr ? self.registry_ : self.store_.indexRegistry();
    }

    static bool indexIsUnique(const AsyncGraphDataStore& self, uint32_t index_id) {
        if (auto* registry = effectiveIndexRegistry(self)) {
            if (auto runtime = registry->find(index_id))
                return runtime->unique();
        }
        const auto& pin = self.session_.schemaPin();
        if (pin.valid && pin.schema) {
            if (auto index = pin.schema->findIndexById(index_id))
                return index->unique;
        }
        return false;
    }

    static bool tableIsUnique(const AsyncGraphDataStore& self, const std::string& table) {
        if (auto* registry = effectiveIndexRegistry(self)) {
            if (auto unique = registry->tableUnique(table))
                return *unique;
        }
        const auto& pin = self.session_.schemaPin();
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

    static void recordDispatch(AsyncGraphDataStore& self, const std::source_location& loc) {
        ++self.io_stats_.dispatches;
        auto& count = self.io_stats_.by_line[loc.line()];
        if (count == 0)
            self.io_stats_.line_names[loc.line()] = shortFunctionName(loc);
        ++count;
    }

    template <typename F>
    static folly::coro::Task<std::invoke_result_t<F>> dispatchImpl(AsyncGraphDataStore& self, F func,
                                                                   bool force_io_pool, std::source_location loc) {
        const bool trace = ioTraceEnabled();
        if (trace)
            recordDispatch(self, loc);
        // Which counter object this call is charged to: the counters the
        // traced operator installed for this statement segment, else the
        // statement-level counters. Statement-scoped shared_ptr, never TLS: the
        // old thread-local carried another statement's (possibly destroyed)
        // counters across thread migrations -- the PROFILE + concurrency crash
        // (#310). Capturing the shared_ptr also keeps the object alive until the
        // queued IO lambda finishes, even if the query is cancelled meanwhile.
        std::shared_ptr<StorageOpCounters> counters = (self.profile_state_ && self.profile_state_->current)
                                                          ? self.profile_state_->current
                                                          : self.profile_counters_;
        if (counters) {
            recordIoDispatch(counters.get());
            auto wrapped = [func = std::move(func),
                            counters = std::move(counters)]() mutable -> std::invoke_result_t<F> {
                StorageOpMetricsScope scope(counters);
                return func();
            };
            return force_io_pool ? self.io_.dispatchOnIoPool(std::move(wrapped))
                                 : self.io_.dispatch(std::move(wrapped));
        }
        if (!trace)
            return force_io_pool ? self.io_.dispatchOnIoPool(std::move(func)) : self.io_.dispatch(std::move(func));

        auto statement_counters = self.io_stats_.seeks;
        auto wrapped = [func = std::move(func),
                        statement_counters = std::move(statement_counters)]() mutable -> std::invoke_result_t<F> {
            StorageOpMetricsScope scope(statement_counters.get());
            return func();
        };
        return force_io_pool ? self.io_.dispatchOnIoPool(std::move(wrapped)) : self.io_.dispatch(std::move(wrapped));
    }

    template <typename F>
    static folly::coro::Task<std::invoke_result_t<F>>
    dispatch(AsyncGraphDataStore& self, F func, std::source_location loc = std::source_location::current()) {
        return dispatchImpl(self, std::move(func), /*force_io_pool=*/false, loc);
    }

    /// Session control (BEGIN/COMMIT/ROLLBACK) must stay on the storage IO pool
    /// even when data calls run inline or on the compute pool: a commit may
    /// fsync and must not occupy a query slot.
    template <typename F>
    static folly::coro::Task<std::invoke_result_t<F>>
    dispatchOnIoPool(AsyncGraphDataStore& self, F func, std::source_location loc = std::source_location::current()) {
        return dispatchImpl(self, std::move(func), /*force_io_pool=*/true, loc);
    }

    template <typename F>
    static folly::coro::Task<void> dispatchVoidImpl(AsyncGraphDataStore& self, F func, bool force_io_pool,
                                                    std::source_location loc) {
        const bool trace = ioTraceEnabled();
        if (trace)
            recordDispatch(self, loc);
        // Same rule as dispatch(): statement-scoped counters, never TLS (#310).
        std::shared_ptr<StorageOpCounters> counters = (self.profile_state_ && self.profile_state_->current)
                                                          ? self.profile_state_->current
                                                          : self.profile_counters_;
        if (counters) {
            recordIoDispatch(counters.get());
            auto wrapped = [func = std::move(func), counters = std::move(counters)]() mutable {
                StorageOpMetricsScope scope(counters);
                func();
            };
            return force_io_pool ? self.io_.dispatchVoidOnIoPool(std::move(wrapped))
                                 : self.io_.dispatchVoid(std::move(wrapped));
        }
        if (!trace)
            return force_io_pool ? self.io_.dispatchVoidOnIoPool(std::move(func))
                                 : self.io_.dispatchVoid(std::move(func));

        auto statement_counters = self.io_stats_.seeks;
        auto wrapped = [func = std::move(func), statement_counters = std::move(statement_counters)]() mutable {
            StorageOpMetricsScope scope(statement_counters.get());
            func();
        };
        return force_io_pool ? self.io_.dispatchVoidOnIoPool(std::move(wrapped))
                             : self.io_.dispatchVoid(std::move(wrapped));
    }

    template <typename F>
    static folly::coro::Task<void> dispatchVoid(AsyncGraphDataStore& self, F func,
                                                std::source_location loc = std::source_location::current()) {
        return dispatchVoidImpl(self, std::move(func), /*force_io_pool=*/false, loc);
    }

    template <typename F>
    static folly::coro::Task<void> dispatchVoidOnIoPool(AsyncGraphDataStore& self, F func,
                                                        std::source_location loc = std::source_location::current()) {
        return dispatchVoidImpl(self, std::move(func), /*force_io_pool=*/true, loc);
    }

    /// 游标式扫描的统一驱动：第一次 dispatch 同时**创建 cursor 并填充首批**，
    /// 后续每批再 dispatch；扫描结果填进调用方传入的 `out`，batch 之间复用
    /// 同一 vector（不每批构造临时 vector），yield 的 span 只在本次 batch 内有效。
    template <typename Entry, typename MakeCursor, typename Fetch>
    static folly::coro::AsyncGenerator<std::span<const Entry>>
    scanCursorStream(AsyncGraphDataStore& self, std::vector<Entry>& out, MakeCursor make_cursor, Fetch fetch) {
        auto cursor = co_await dispatch(self, [&]() {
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
            const bool has_more = co_await dispatch(self, [&]() {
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
    static folly::coro::AsyncGenerator<std::span<const Entry>>
    scanIndexCursor(AsyncGraphDataStore& self, std::vector<Entry>& out, MakeCursor make_cursor, Convert convert) {
        return scanCursorStream<Entry>(self, out, std::move(make_cursor),
                                       [convert = std::move(convert)](auto& cursor, std::vector<Entry>& batch) {
                                           constexpr size_t BATCH = 1024;
                                           batch.reserve(BATCH);
                                           for (size_t i = 0; i < BATCH && cursor.valid(); ++i) {
                                               batch.push_back(convert(cursor));
                                               cursor.next();
                                           }
                                       });
    }
};

AsyncGraphDataStore::AsyncGraphDataStore(ISyncGraphDataStore& store, IoScheduler& io, GraphSession& session)
    : store_(store), io_(io), session_(session) {}

AsyncGraphDataStore::~AsyncGraphDataStore() = default;

AsyncGraphDataStore AsyncGraphDataStore::for_session(GraphSession& session) const {
    AsyncGraphDataStore store(store_, io_, session);
    store_.attachStatsSink(session);
    store.profile_counters_ = profile_counters_;
    store.profile_state_ = profile_state_;
    store.registry_ = registry_; // 语句级实例共享同一张注册表（每图一份）
    return store;
}

// ==================== Session transaction control ====================

folly::coro::Task<bool> AsyncGraphDataStore::beginSession(bool write) {
    co_return co_await Detail::dispatchOnIoPool(
        *this, [this, write] { return write ? session_.begin_write() : session_.begin_read(); });
}

folly::coro::Task<TxnOutcome> AsyncGraphDataStore::commitSession() {
    co_return co_await Detail::dispatchOnIoPool(*this, [this] { return session_.commit(); });
}

folly::coro::Task<void> AsyncGraphDataStore::rollbackSession() {
    co_await Detail::dispatchVoidOnIoPool(*this, [this] { session_.rollback(); });
}

std::string AsyncGraphDataStore::ioDispatchSummary() const {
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

folly::coro::Task<bool> AsyncGraphDataStore::createLabel(LabelId label_id) {
    auto ok = co_await Detail::dispatch(*this, [this, label_id]() { return store_.createLabel(label_id); });
    co_return ok;
}

folly::coro::Task<bool> AsyncGraphDataStore::createEdgeLabel(EdgeLabelId edge_label_id) {
    auto ok =
        co_await Detail::dispatch(*this, [this, edge_label_id]() { return store_.createEdgeLabel(edge_label_id); });
    co_return ok;
}

// ==================== Vertex Properties ====================

folly::coro::Task<std::optional<Properties>> AsyncGraphDataStore::getVertexProperties(VertexId vid, LabelId label_id) {
    auto result = co_await Detail::dispatch(
        *this, [this, vid, label_id]() { return store_.getVertexProperties(session_, vid, label_id); });
    co_return std::move(result);
}

folly::coro::Task<std::optional<Properties>>
AsyncGraphDataStore::getVertexProperties(VertexId vid, LabelId label_id, const std::vector<uint16_t>& projection) {
    auto proj = projection; // copy to avoid dangling reference in IO-dispatched lambda
    auto result =
        co_await Detail::dispatch(*this, [this, vid, label_id, proj = std::move(proj)]() -> std::optional<Properties> {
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

folly::coro::Task<LabelIdSet> AsyncGraphDataStore::getVertexLabels(VertexId vid) {
    auto result = co_await Detail::dispatch(*this, [this, vid]() { return store_.getVertexLabels(session_, vid); });
    co_return result;
}

folly::coro::Task<std::vector<LabelIdSet>>
AsyncGraphDataStore::getVertexLabelsBatch(const std::vector<VertexId>& vids) {
    auto ids = vids;
    auto result = co_await Detail::dispatch(
        *this, [this, ids = std::move(ids)]() { return store_.getVertexLabelsBatch(session_, ids); });
    co_return std::move(result);
}

folly::coro::Task<std::vector<uint8_t>>
AsyncGraphDataStore::matchVertexLabelsBatch(const std::vector<VertexId>& vids,
                                            const std::vector<LabelId>& required_labels) {
    auto ids = vids;
    auto required = required_labels;
    auto result = co_await Detail::dispatch(*this, [this, ids = std::move(ids), required = std::move(required)]() {
        return store_.matchVertexLabelsBatch(session_, ids, required);
    });
    co_return std::move(result);
}

folly::coro::Task<std::vector<ISyncGraphDataStore::VertexDataBatchEntry>>
AsyncGraphDataStore::batchGetVertexData(const std::vector<VertexId>& vids) {
    auto ids = vids;
    auto result = co_await Detail::dispatch(
        *this, [this, ids = std::move(ids)]() { return store_.getVertexDataBatch(session_, ids); });
    co_return std::move(result);
}

folly::coro::Task<std::vector<std::optional<Properties>>>
AsyncGraphDataStore::batchGetVertexProperties(const std::vector<VertexId>& vids, LabelId label_id,
                                              const std::vector<uint16_t>& projection) {
    auto ids = vids;
    auto proj = projection;
    auto result = co_await Detail::dispatch(*this, [this, label_id, ids = std::move(ids), proj = std::move(proj)]() {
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
AsyncGraphDataStore::batchGetVertexCoalesceProperties(const std::vector<VertexId>& vids,
                                                      const std::vector<std::pair<LabelId, uint16_t>>& candidates) {
    auto ids = vids;
    auto cands = candidates;
    auto result = co_await Detail::dispatch(*this, [this, ids = std::move(ids), cands = std::move(cands)]() {
        return store_.getVertexCoalescePropertiesBatch(session_, ids, cands);
    });
    co_return std::move(result);
}

folly::coro::Task<std::vector<ISyncGraphDataStore::CoalescedVertexData>>
AsyncGraphDataStore::batchGetVertexCoalesceData(const std::vector<VertexId>& vids,
                                                const std::vector<std::pair<LabelId, uint16_t>>& candidates) {
    auto ids = vids;
    auto cands = candidates;
    auto result = co_await Detail::dispatch(*this, [this, ids = std::move(ids), cands = std::move(cands)]() {
        return store_.getVertexCoalesceDataBatch(session_, ids, cands);
    });
    co_return std::move(result);
}

// ==================== Edge Properties ====================

folly::coro::Task<std::optional<Properties>> AsyncGraphDataStore::getEdgeProperties(EdgeLabelId label_id, EdgeId eid) {
    auto result = co_await Detail::dispatch(
        *this, [this, label_id, eid]() { return store_.getEdgeProperties(session_, label_id, eid); });
    co_return std::move(result);
}

folly::coro::Task<std::optional<Properties>>
AsyncGraphDataStore::getEdgeProperties(EdgeLabelId label_id, EdgeId eid, const std::vector<uint16_t>& projection) {
    auto proj = projection;
    auto result =
        co_await Detail::dispatch(*this, [this, label_id, eid, proj = std::move(proj)]() -> std::optional<Properties> {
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
AsyncGraphDataStore::getEdgePropertyBatch(EdgeLabelId label_id, const std::vector<EdgeId>& edge_ids, uint16_t prop_id) {
    auto ids = edge_ids;
    auto result = co_await Detail::dispatch(*this, [this, label_id, ids = std::move(ids), prop_id]() {
        return store_.getEdgePropertyBatch(session_, label_id, ids, prop_id);
    });
    co_return std::move(result);
}

// ==================== Vertex Scan ====================

folly::coro::AsyncGenerator<std::span<const VertexId>>
AsyncGraphDataStore::scanVerticesByLabel(LabelId label_id, std::vector<VertexId>& out) {
    return Detail::scanCursorStream<VertexId>(
        *this, out, [this, label_id]() { return store_.createVertexScanCursor(session_, label_id); },
        [](ISyncGraphDataStore::IVertexScanCursor& cursor, std::vector<VertexId>& batch) {
            constexpr size_t BATCH = 1024;
            batch.reserve(BATCH);
            for (size_t i = 0; i < BATCH && cursor.valid(); ++i) {
                batch.push_back(cursor.vertexId());
                cursor.next();
            }
        });
}

folly::coro::AsyncGenerator<std::span<const VertexId>>
AsyncGraphDataStore::scanAllVertices(std::vector<VertexId>& out) {
    // 与 scanVerticesByLabel 同样的游标式流：vid 升序、每点一次，内存只有一个批。
    return Detail::scanCursorStream<VertexId>(
        *this, out, [this]() { return store_.createAllVertexScanCursor(session_); },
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
AsyncGraphDataStore::scanEdges(VertexId vid, Direction direction, std::optional<EdgeLabelId> label_filter,
                               std::vector<ISyncGraphDataStore::EdgeIndexEntry>& out) {
    return Detail::scanCursorStream<ISyncGraphDataStore::EdgeIndexEntry>(
        *this, out,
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

folly::coro::AsyncGenerator<std::vector<AsyncGraphDataStore::BatchedEdge>>
AsyncGraphDataStore::scanEdgesBatch(const std::vector<VertexId>& src_ids, Direction direction,
                                    std::optional<EdgeLabelId> label_filter) {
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
        co_await Detail::dispatchVoid(*this, [this, &chunk, dir, filter, &batch]() {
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
AsyncGraphDataStore::scanEdgesExact(VertexId vid, Direction direction, EdgeLabelId label_id, VertexId neighbor_id,
                                    std::vector<ISyncGraphDataStore::EdgeIndexEntry>& out) {
    auto entries = co_await Detail::dispatch(*this, [this, vid, direction, label_id, neighbor_id]() {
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

folly::coro::AsyncGenerator<std::vector<AsyncGraphDataStore::BatchedExactEdge>>
AsyncGraphDataStore::scanEdgesExactBatch(const std::vector<ISyncGraphDataStore::ExactEdgeQuery>& queries) {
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
        co_await Detail::dispatchVoid(*this, [this, &chunk, &batch]() {
            store_.scanEdgesExactBatch(session_, chunk,
                                       [&batch](size_t query_index, const ISyncGraphDataStore::EdgeIndexEntry& entry) {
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
AsyncGraphDataStore::scanEdgesByType(EdgeLabelId label_id, std::optional<VertexId> src_filter,
                                     std::optional<VertexId> dst_filter,
                                     std::vector<ISyncGraphDataStore::EdgeTypeIndexEntry>& out) {
    return Detail::scanCursorStream<ISyncGraphDataStore::EdgeTypeIndexEntry>(
        *this, out,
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

folly::coro::Task<bool> AsyncGraphDataStore::putVertexProperty(VertexId vid, LabelId label_id, uint16_t prop_id,
                                                               const PropertyValue& value) {
    auto val = value;
    auto ok = co_await Detail::dispatch(*this, [this, vid, label_id, prop_id, val = std::move(val)]() {
        return store_.putVertexProperty(session_, vid, label_id, prop_id, val);
    });
    co_return ok;
}

folly::coro::Task<bool> AsyncGraphDataStore::putVertexProperties(VertexId vid, LabelId label_id,
                                                                 const Properties& props) {
    auto p = props;
    auto ok = co_await Detail::dispatch(*this, [this, vid, label_id, p = std::move(p)]() {
        return store_.putVertexProperties(session_, vid, label_id, p);
    });
    co_return ok;
}

folly::coro::Task<bool> AsyncGraphDataStore::deleteVertexProperty(VertexId vid, LabelId label_id, uint16_t prop_id) {
    auto ok = co_await Detail::dispatch(*this, [this, vid, label_id, prop_id]() {
        return store_.deleteVertexProperty(session_, vid, label_id, prop_id);
    });
    co_return ok;
}

// ==================== Vertex Label Write ====================

folly::coro::Task<bool> AsyncGraphDataStore::addVertexLabel(VertexId vid, LabelId label_id) {
    auto ok = co_await Detail::dispatch(
        *this, [this, vid, label_id]() { return store_.addVertexLabel(session_, vid, label_id); });
    co_return ok;
}

folly::coro::Task<bool> AsyncGraphDataStore::removeVertexLabel(VertexId vid, LabelId label_id) {
    auto ok = co_await Detail::dispatch(
        *this, [this, vid, label_id]() { return store_.removeVertexLabel(session_, vid, label_id); });
    co_return ok;
}

// ==================== Write Operations ====================

folly::coro::Task<bool> AsyncGraphDataStore::insertVertex(VertexId vid,
                                                          std::span<const std::pair<LabelId, Properties>> label_props) {
    auto result = co_await Detail::dispatch(
        *this, [this, vid, label_props]() -> bool { return store_.insertVertex(session_, vid, label_props); });
    co_return result;
}

folly::coro::Task<bool> AsyncGraphDataStore::insertEdge(EdgeId eid, VertexId src_id, VertexId dst_id,
                                                        EdgeLabelId label_id, const Properties& props) {
    auto p = props;
    auto result = co_await Detail::dispatch(*this, [this, eid, src_id, dst_id, label_id, p = std::move(p)]() -> bool {
        return store_.insertEdge(session_, eid, src_id, dst_id, label_id, p);
    });
    co_return result;
}

// ==================== Index Operations ====================

folly::coro::Task<bool> AsyncGraphDataStore::createIndex(const std::string& table_name) {
    auto name = table_name;
    auto ok = co_await Detail::dispatch(*this, [this, name = std::move(name)]() { return store_.createIndex(name); });
    co_return ok;
}

folly::coro::Task<bool> AsyncGraphDataStore::dropIndex(const std::string& table_name) {
    auto name = table_name;
    auto ok = co_await Detail::dispatch(*this, [this, name = std::move(name)]() { return store_.dropIndex(name); });
    co_return ok;
}

folly::coro::Task<bool> AsyncGraphDataStore::insertIndexEntry(const std::string& table, const PropertyValue& value,
                                                              uint64_t entity_id, bool ascending) {
    auto t = table;
    auto val = value;
    auto ok = co_await Detail::dispatch(*this, [this, t = std::move(t), val = std::move(val), entity_id, ascending]() {
        return store_.insertIndexEntry(session_, t, val, entity_id, ascending);
    });
    co_return ok;
}

folly::coro::Task<bool> AsyncGraphDataStore::insertIndexEntry(const std::string& table,
                                                              const std::vector<PropertyValue>& values,
                                                              uint64_t entity_id,
                                                              const IndexAccessorDirections& directions) {
    auto t = table;
    auto vals = values;
    auto dirs = directions;
    auto ok = co_await Detail::dispatch(
        *this, [this, t = std::move(t), vals = std::move(vals), entity_id, dirs = std::move(dirs)]() {
            return store_.insertIndexEntry(session_, t, vals, entity_id, dirs);
        });
    co_return ok;
}

folly::coro::Task<bool> AsyncGraphDataStore::insertIndexEntry(const std::string& table, const PropertyValue& value,
                                                              uint64_t entity_id, std::string payload, bool ascending) {
    auto t = table;
    auto val = value;
    auto ok = co_await Detail::dispatch(
        *this, [this, t = std::move(t), val = std::move(val), entity_id, payload = std::move(payload), ascending]() {
            return store_.insertIndexEntry(session_, t, val, entity_id, payload, ascending);
        });
    co_return ok;
}

folly::coro::Task<bool> AsyncGraphDataStore::insertIndexEntry(const std::string& table,
                                                              const std::vector<PropertyValue>& values,
                                                              uint64_t entity_id, std::string payload,
                                                              const IndexAccessorDirections& directions) {
    auto t = table;
    auto vals = values;
    auto dirs = directions;
    auto ok = co_await Detail::dispatch(*this, [this, t = std::move(t), vals = std::move(vals), entity_id,
                                                payload = std::move(payload), dirs = std::move(dirs)]() {
        return store_.insertIndexEntry(session_, t, vals, entity_id, payload, dirs);
    });
    co_return ok;
}

folly::coro::Task<bool> AsyncGraphDataStore::deleteIndexEntry(const std::string& table, const PropertyValue& value,
                                                              uint64_t entity_id, bool ascending) {
    auto t = table;
    auto val = value;
    auto ok = co_await Detail::dispatch(*this, [this, t = std::move(t), val = std::move(val), entity_id, ascending]() {
        return store_.deleteIndexEntry(session_, t, val, entity_id, ascending);
    });
    co_return ok;
}

folly::coro::Task<bool> AsyncGraphDataStore::deleteIndexEntry(const std::string& table,
                                                              const std::vector<PropertyValue>& values,
                                                              uint64_t entity_id,
                                                              const IndexAccessorDirections& directions) {
    auto t = table;
    auto vals = values;
    auto dirs = directions;
    auto ok = co_await Detail::dispatch(
        *this, [this, t = std::move(t), vals = std::move(vals), entity_id, dirs = std::move(dirs)]() {
            return store_.deleteIndexEntry(session_, t, vals, entity_id, dirs);
        });
    co_return ok;
}

folly::coro::Task<UniqueIndexInsertResult>
AsyncGraphDataStore::insertUniqueIndexEntry(const std::string& table, const std::vector<PropertyValue>& values,
                                            uint64_t entity_id, std::string_view payload,
                                            const IndexAccessorDirections& directions) {
    auto t = table;
    auto vals = values;
    auto bytes = std::string(payload);
    auto dirs = directions;
    auto result = co_await Detail::dispatch(*this, [this, t = std::move(t), vals = std::move(vals), entity_id,
                                                    bytes = std::move(bytes), dirs = std::move(dirs)]() {
        return store_.insertUniqueIndexEntry(session_, t, vals, entity_id, bytes, dirs);
    });
    co_return result;
}

folly::coro::Task<bool> AsyncGraphDataStore::deleteUniqueIndexEntry(const std::string& table,
                                                                    const std::vector<PropertyValue>& values,
                                                                    uint64_t entity_id,
                                                                    const IndexAccessorDirections& directions) {
    auto t = table;
    auto vals = values;
    auto dirs = directions;
    auto ok = co_await Detail::dispatch(
        *this, [this, t = std::move(t), vals = std::move(vals), entity_id, dirs = std::move(dirs)]() {
            return store_.deleteUniqueIndexEntry(session_, t, vals, entity_id, dirs);
        });
    co_return ok;
}

folly::coro::Task<bool> AsyncGraphDataStore::putDeltaEntry(const std::string& delta_table,
                                                           const std::vector<PropertyValue>& values, uint64_t entity_id,
                                                           bool is_delete, std::string_view payload,
                                                           const IndexAccessorDirections& directions) {
    auto table = delta_table;
    auto vals = values;
    auto bytes = std::string(payload);
    auto dirs = directions;
    auto ok = co_await Detail::dispatch(*this, [this, table = std::move(table), vals = std::move(vals), entity_id,
                                                is_delete, bytes = std::move(bytes), dirs = std::move(dirs)]() {
        return store_.putDeltaEntry(session_, table, vals, entity_id, is_delete, bytes, dirs);
    });
    co_return ok;
}

folly::coro::Task<AsyncGraphDataStore::IndexDeltaReplayResult>
AsyncGraphDataStore::replayDeltaBatch(const std::string& index_table, const std::string& delta_table, size_t max_rows,
                                      std::string_view start_after, bool unique) {
    auto index = index_table;
    auto delta = delta_table;
    auto start = std::string(start_after);
    auto result = co_await Detail::dispatch(*this, [this, index = std::move(index), delta = std::move(delta), max_rows,
                                                    start = std::move(start), unique]() {
        IndexDeltaReplayResult out;
        out.applied = store_.replayDeltaBatch(session_, index, delta, max_rows, start, out.last_key, unique);
        return out;
    });
    co_return result;
}

folly::coro::Task<std::optional<bool>> AsyncGraphDataStore::indexHasDuplicateKeys(const std::string& table) {
    auto name = table;
    co_return co_await Detail::dispatch(
        *this, [this, name = std::move(name)]() { return store_.indexHasDuplicateKeys(session_, name); });
}

folly::coro::Task<bool> AsyncGraphDataStore::checkUniqueConstraint(const std::string& table, const PropertyValue& value,
                                                                   bool ascending) {
    auto t = table;
    auto val = value;
    auto ok = co_await Detail::dispatch(*this, [this, t = std::move(t), val = std::move(val), ascending]() {
        return store_.checkUniqueConstraint(session_, t, val, ascending);
    });
    co_return ok;
}

folly::coro::Task<bool> AsyncGraphDataStore::checkUniqueConstraint(const std::string& table,
                                                                   const std::vector<PropertyValue>& values,
                                                                   const IndexAccessorDirections& directions) {
    auto t = table;
    auto vals = values;
    auto dirs = directions;
    auto ok =
        co_await Detail::dispatch(*this, [this, t = std::move(t), vals = std::move(vals), dirs = std::move(dirs)]() {
            return store_.checkUniqueConstraint(session_, t, vals, dirs);
        });
    co_return ok;
}

// ==================== Index Scan ====================

folly::coro::AsyncGenerator<std::span<const VertexId>>
AsyncGraphDataStore::scanVerticesByIndex(LabelId label_id, uint16_t prop_id, const PropertyValue& value,
                                         std::vector<VertexId>& out, bool ascending) {
    std::string table = vidxTable(label_id, prop_id);
    const bool unique = Detail::tableIsUnique(*this, table);
    auto val = value;
    return Detail::scanIndexCursor<VertexId>(
        *this, out,
        [this, table, val, ascending, unique]() {
            return store_.createIndexEqualityCursor(session_, table, val, ascending, unique);
        },
        [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
}

folly::coro::AsyncGenerator<std::span<const VertexId>>
AsyncGraphDataStore::scanVerticesByIndexComposite(LabelId label_id, const std::vector<uint16_t>& prop_ids,
                                                  const std::vector<PropertyValue>& values, std::vector<VertexId>& out,
                                                  const IndexAccessorDirections& directions) {
    std::string table = vidxCompositeTable(label_id, prop_ids);
    const bool unique = Detail::tableIsUnique(*this, table);
    auto vals = values;
    auto dirs = directions;
    return Detail::scanIndexCursor<VertexId>(
        *this, out,
        [this, table, vals, dirs = std::move(dirs), unique]() {
            return store_.createIndexEqualityCursor(session_, table, vals, dirs, unique);
        },
        [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
}

folly::coro::AsyncGenerator<std::span<const VertexId>>
AsyncGraphDataStore::scanVerticesByIndexPrefix(LabelId label_id, uint16_t prop_id, const PropertyValue& prefix,
                                               std::vector<VertexId>& out, bool ascending) {
    std::string table = vidxTable(label_id, prop_id);
    const bool unique = Detail::tableIsUnique(*this, table);
    auto encoded = IndexKeyCodec::encodePrefix(prefix, ascending);
    return Detail::scanIndexCursor<VertexId>(
        *this, out,
        [this, table, encoded = std::move(encoded), unique]() {
            return store_.createIndexPrefixCursor(session_, table, encoded, unique);
        },
        [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
}

folly::coro::AsyncGenerator<std::span<const VertexId>>
AsyncGraphDataStore::scanVerticesByIndexRange(LabelId label_id, uint16_t prop_id,
                                              const std::optional<PropertyValue>& start,
                                              const std::optional<PropertyValue>& end, std::vector<VertexId>& out,
                                              bool start_inclusive, bool end_inclusive, bool ascending) {
    std::string table = vidxTable(label_id, prop_id);
    const bool unique = Detail::tableIsUnique(*this, table);
    auto s = start;
    auto e = end;
    return Detail::scanIndexCursor<VertexId>(
        *this, out,
        [this, table, s, e, start_inclusive, end_inclusive, ascending, unique]() {
            return store_.createIndexRangeCursor(session_, table, s, e, start_inclusive, end_inclusive, ascending,
                                                 unique);
        },
        [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
}

folly::coro::AsyncGenerator<std::span<const VertexId>> AsyncGraphDataStore::scanVerticesByIndexRangeComposite(
    LabelId label_id, const std::vector<uint16_t>& prop_ids, const std::optional<std::vector<PropertyValue>>& start,
    const std::optional<std::vector<PropertyValue>>& end, std::vector<VertexId>& out, bool start_inclusive,
    bool end_inclusive, const IndexAccessorDirections& directions) {
    std::string table = vidxCompositeTable(label_id, prop_ids);
    const bool unique = Detail::tableIsUnique(*this, table);
    auto s = start;
    auto e = end;
    auto dirs = directions;
    return Detail::scanIndexCursor<VertexId>(
        *this, out,
        [this, table, s, e, start_inclusive, end_inclusive, dirs = std::move(dirs), unique]() {
            return store_.createIndexRangeCursor(session_, table, s, e, start_inclusive, end_inclusive, dirs, unique);
        },
        [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
}

folly::coro::AsyncGenerator<std::span<const VertexId>> AsyncGraphDataStore::scanVerticesByIndexCompositePrefix(
    LabelId label_id, const std::vector<uint16_t>& prop_ids, const std::vector<PropertyValue>& values,
    size_t prefix_col, std::vector<VertexId>& out, const IndexAccessorDirections& directions) {
    std::string table = vidxCompositeTable(label_id, prop_ids);
    const bool unique = Detail::tableIsUnique(*this, table);
    auto encoded = IndexKeyCodec::encodePrefix(values, prefix_col, directions);
    return Detail::scanIndexCursor<VertexId>(
        *this, out,
        [this, table, encoded = std::move(encoded), unique]() {
            return store_.createIndexPrefixCursor(session_, table, encoded, unique);
        },
        [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
}

folly::coro::AsyncGenerator<std::span<const VertexId>>
AsyncGraphDataStore::scanVerticesByIndexId(uint32_t index_id, const std::vector<PropertyValue>& values,
                                           std::vector<VertexId>& out, const IndexAccessorDirections& directions) {
    std::string table = vidxTableById(index_id);
    const bool unique = Detail::indexIsUnique(*this, index_id);
    auto vals = values;
    auto dirs = directions;
    return Detail::scanIndexCursor<VertexId>(
        *this, out,
        [this, table, vals, dirs = std::move(dirs), unique]() {
            return store_.createIndexEqualityCursor(session_, table, vals, dirs, unique);
        },
        [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
}

folly::coro::AsyncGenerator<std::span<const VertexId>>
AsyncGraphDataStore::scanVerticesByIndexIdPrefix(uint32_t index_id, const std::vector<PropertyValue>& values,
                                                 size_t prefix_col, std::vector<VertexId>& out,
                                                 const IndexAccessorDirections& directions) {
    std::string table = vidxTableById(index_id);
    const bool unique = Detail::indexIsUnique(*this, index_id);
    auto encoded = IndexKeyCodec::encodePrefix(values, prefix_col, directions);
    return Detail::scanIndexCursor<VertexId>(
        *this, out,
        [this, table, encoded = std::move(encoded), unique]() {
            return store_.createIndexPrefixCursor(session_, table, encoded, unique);
        },
        [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
}

folly::coro::Task<std::optional<VertexId>>
AsyncGraphDataStore::lookupVertexByPrimaryKey(uint32_t index_id, const std::vector<PropertyValue>& values) {
    std::string table = vidxTableById(index_id);
    const bool unique = Detail::indexIsUnique(*this, index_id);
    auto vals = values;
    // 唯一/PK 索引 key（索引值）本身唯一，value 里存 entity_id；直接返回其 owner。
    // 唯一/PK 索引固定 ASC。
    auto best = co_await Detail::dispatch(*this, [this, &table, &vals, unique]() -> std::optional<VertexId> {
        auto cursor = store_.createIndexEqualityCursor(session_, table, vals, {}, unique);
        if (!cursor || !cursor->valid())
            return std::nullopt;
        return static_cast<VertexId>(cursor->entityId());
    });
    co_return best;
}

folly::coro::AsyncGenerator<std::span<const VertexId>> AsyncGraphDataStore::scanVerticesByIndexIdRange(
    uint32_t index_id, const std::optional<std::vector<PropertyValue>>& start,
    const std::optional<std::vector<PropertyValue>>& end, std::vector<VertexId>& out, bool start_inclusive,
    bool end_inclusive, const IndexAccessorDirections& directions, bool reverse) {
    std::string table = vidxTableById(index_id);
    const bool unique = Detail::indexIsUnique(*this, index_id);
    auto s = start;
    auto e = end;
    auto dirs = directions;
    return Detail::scanIndexCursor<VertexId>(
        *this, out,
        [this, table, s, e, start_inclusive, end_inclusive, dirs = std::move(dirs), unique, reverse]() {
            return store_.createIndexRangeCursor(session_, table, s, e, start_inclusive, end_inclusive, dirs, unique,
                                                 reverse);
        },
        [](const ISyncGraphDataStore::IIndexScanCursor& c) { return static_cast<VertexId>(c.entityId()); });
}

// ==================== Edge Index Scan ====================

folly::coro::AsyncGenerator<std::span<const EdgeIndexScanEntry>>
AsyncGraphDataStore::scanEdgesByIndex(EdgeLabelId label_id, uint16_t prop_id, const PropertyValue& value,
                                      std::vector<EdgeIndexScanEntry>& out, bool ascending) {
    std::string table = eidxTable(label_id, prop_id);
    const bool unique = Detail::tableIsUnique(*this, table);
    auto val = value;
    return Detail::scanIndexCursor<EdgeIndexScanEntry>(
        *this, out,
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

folly::coro::AsyncGenerator<std::span<const EdgeIndexScanEntry>> AsyncGraphDataStore::scanEdgesByIndexComposite(
    EdgeLabelId label_id, const std::vector<uint16_t>& prop_ids, const std::vector<PropertyValue>& values,
    std::vector<EdgeIndexScanEntry>& out, const IndexAccessorDirections& directions) {
    std::string table = eidxCompositeTable(label_id, prop_ids);
    const bool unique = Detail::tableIsUnique(*this, table);
    auto vals = values;
    auto dirs = directions;
    return Detail::scanIndexCursor<EdgeIndexScanEntry>(
        *this, out,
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

folly::coro::AsyncGenerator<std::span<const EdgeIndexScanEntry>> AsyncGraphDataStore::scanEdgesByIndexRange(
    EdgeLabelId label_id, uint16_t prop_id, const std::optional<PropertyValue>& start,
    const std::optional<PropertyValue>& end, std::vector<EdgeIndexScanEntry>& out, bool ascending) {
    std::string table = eidxTable(label_id, prop_id);
    const bool unique = Detail::tableIsUnique(*this, table);
    auto s = start;
    auto e = end;
    return Detail::scanIndexCursor<EdgeIndexScanEntry>(
        *this, out,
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

folly::coro::AsyncGenerator<std::span<const EdgeIndexScanEntry>> AsyncGraphDataStore::scanEdgesByIndexRangeComposite(
    EdgeLabelId label_id, const std::vector<uint16_t>& prop_ids, const std::optional<std::vector<PropertyValue>>& start,
    const std::optional<std::vector<PropertyValue>>& end, std::vector<EdgeIndexScanEntry>& out,
    const IndexAccessorDirections& directions) {
    std::string table = eidxCompositeTable(label_id, prop_ids);
    const bool unique = Detail::tableIsUnique(*this, table);
    auto s = start;
    auto e = end;
    auto dirs = directions;
    return Detail::scanIndexCursor<EdgeIndexScanEntry>(
        *this, out,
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

folly::coro::Task<bool> AsyncGraphDataStore::deleteVertex(VertexId vid) {
    auto ok = co_await Detail::dispatch(*this, [this, vid]() { return store_.deleteVertex(session_, vid); });
    co_return ok;
}

folly::coro::Task<bool> AsyncGraphDataStore::deleteEdge(EdgeId eid, EdgeLabelId label_id, VertexId src_id,
                                                        VertexId dst_id) {
    auto ok = co_await Detail::dispatch(*this, [this, eid, label_id, src_id, dst_id]() {
        return store_.deleteEdge(session_, eid, label_id, src_id, dst_id);
    });
    co_return ok;
}

folly::coro::Task<bool> AsyncGraphDataStore::deleteEdgeProperty(EdgeId eid, EdgeLabelId label_id, uint16_t prop_id) {
    auto ok = co_await Detail::dispatch(*this, [this, eid, label_id, prop_id]() {
        return store_.deleteEdgeProperty(session_, label_id, eid, prop_id);
    });
    co_return ok;
}

folly::coro::Task<bool> AsyncGraphDataStore::putEdgeProperty(EdgeId eid, EdgeLabelId label_id, uint16_t prop_id,
                                                             const PropertyValue& value) {
    auto val = value;
    auto ok = co_await Detail::dispatch(*this, [this, eid, label_id, prop_id, val = std::move(val)]() {
        return store_.putEdgeProperty(session_, label_id, eid, prop_id, val);
    });
    co_return ok;
}

// ==================== Batch Write ====================

folly::coro::Task<void>
AsyncGraphDataStore::batchInsertVertices(std::vector<BatchVertexEntry> entries,
                                         const std::unordered_map<LabelId, LabelDef>& label_defs) {
    co_await Detail::dispatchVoid(*this, [this, entries = std::move(entries), &label_defs]() {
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
AsyncGraphDataStore::batchInsertEdges(EdgeLabelId edge_label_id, std::vector<BatchEdgeEntry> entries,
                                      const std::unordered_map<EdgeLabelId, EdgeLabelDef>& edge_label_defs) {
    co_await Detail::dispatchVoid(*this, [this, edge_label_id, entries = std::move(entries), &edge_label_defs]() {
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

} // namespace eugraph
