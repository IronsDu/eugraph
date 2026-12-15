#pragma once

#include "common/concurrency/graph_usage_gate.hpp"
#include "common/config/env_vars.hpp"
#include "common/config/query_memory_config.hpp"
#include "common/schema/graph_schema.hpp"
#include "query/catalog/catalog.hpp"
#include "query/dataset/data_chunk.hpp"
#include "query/dataset/row.hpp"
#include "query/function/function_registry.hpp"
#include "query/parser/ast.hpp"
#include "query/parser/cypher_parser.hpp"
#include "query/parser/index_ddl_parser.hpp"
#include "query/physical_plan/explain/label_order.hpp"
#include "query/physical_plan/memory/memory_tracker.hpp"
#include "query/physical_plan/planner/physical_planner.hpp"
#include "query/physical_plan/query_context.hpp"
#include "query/planner/binder.hpp"
#include "query/profile/query_profile.hpp"
#include "storage/data/async_graph_data_store.hpp"
#include "storage/data/i_async_graph_data_store.hpp"
#include "storage/index/index_build_service.hpp"
#include "storage/index/index_builder.hpp"
#include "storage/index/index_runtime_registry.hpp"
#include "storage/meta/i_async_graph_meta_store.hpp"
#include "storage/session/schema_generation_tracker.hpp"
#include "storage/session/session_pool.hpp"
#include "storage/stats/graph_stats_store.hpp"

#include <folly/coro/Task.h>
#include <folly/executors/CPUThreadPoolExecutor.h>

#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdlib>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <variant>

namespace eugraph {
namespace compute {

struct ExplainNode;

struct StreamContext {
    Schema columns;
    std::string error;
    /// Set by prepareStream; used only by the EUGRAPH_IO_TRACE log.
    std::string query_text;
    /// 图租约：流在 executeCypher 返回后才被消费 ⇒ 必须让图活到流销毁 ✓（声明在 session 之前
    /// ⇒ 比 session 后销毁 ✓）。
    std::optional<GraphUsageGate::Guard> graph_guard;
    /// 本语句独占的会话租约 ✓。**声明在 query_store/phys_op 之前** ⇒ 最后销毁 ✓：
    /// 算子树/游标先释放，随后会话才 close（否则 ~WtCursor 碰已关闭的会话 ✗）。
    std::optional<SessionLease> session;
    /// 本语句会话绑定的异步门面（构造即绑定；算子与 EvalContext 引用它）。
    /// **声明在 phys_op/gen 之前** ⇒ 比算子树后销毁 ✓。
    std::optional<AsyncGraphDataStore> query_store;
    std::unique_ptr<PhysicalOperator> phys_op;
    folly::coro::AsyncGenerator<DataChunk> gen;
    /// Per-statement execution state, shared with the operator tree (see
    /// PhysicalOperator::setQueryContext). Declared after phys_op/query_store on
    /// purpose: it must not be the thing that keeps them alive during teardown.
    std::shared_ptr<QueryContext> query_context;
    bool should_commit = true;
    // Owned by StreamContext so references in physical operators remain valid
    /// 写语句的本地可变 schema 副本（DML 隐式建标签/属性会修改它）；只读语句为空。
    std::shared_ptr<GraphSchema> owned_schema;
    /// 本语句固定的 schema 版本；label/edge_label 定义直接引用它，不再逐语句复制。
    std::shared_ptr<const GraphSchema> schema;
    const std::unordered_map<LabelId, LabelDef>& label_defs;
    const std::unordered_map<EdgeLabelId, EdgeLabelDef>& edge_label_defs;
    std::unordered_map<std::string, LabelId> label_name_to_id;
    std::unordered_map<std::string, EdgeLabelId> edge_label_name_to_id;

    /// Planning heuristic: per-label vertex counts snapshotted for this
    /// statement (see GraphSchema::label_vertex_counts).
    const std::unordered_map<LabelId, uint64_t>& label_vertex_counts;

    explicit StreamContext(std::shared_ptr<const GraphSchema> schema_version)
        : schema(std::move(schema_version)), label_defs(schema->labels), edge_label_defs(schema->edge_labels),
          label_vertex_counts(schema->label_vertex_counts) {}

    /// 写语句专用：持有本地可变副本，DML 的隐式 schema 更新只影响本语句。
    explicit StreamContext(std::shared_ptr<GraphSchema> schema_version)
        : owned_schema(std::move(schema_version)), schema(owned_schema), label_defs(owned_schema->labels),
          edge_label_defs(owned_schema->edge_labels), label_vertex_counts(owned_schema->label_vertex_counts) {}
    /// PROFILE state. `profile` is only populated after the stream is fully
    /// drained (and, for auto-commit, after the transaction commit).
    bool profile_requested = false;
    std::optional<QueryProfile> profile;
    /// Structured EXPLAIN tree for Bolt/Web Console plan metadata. Only set when
    /// the statement is EXPLAIN; execution never reads it.
    std::shared_ptr<const ExplainNode> explain_node;
    uint64_t planning_ns = 0;
    std::optional<std::chrono::steady_clock::time_point> execution_start;

    void startProfileExecution() {
        if (profile_requested && !execution_start)
            execution_start = std::chrono::steady_clock::now();
    }

    QueryProfile finalizeProfile(uint64_t commit_ns) {
        if (!profile_requested || !query_context)
            return {};
        const auto now = std::chrono::steady_clock::now();
        const uint64_t execution_ns =
            execution_start ? static_cast<uint64_t>(
                                  std::chrono::duration_cast<std::chrono::nanoseconds>(now - *execution_start).count())
                            : 0;
        profile = query_context->buildProfile(planning_ns, execution_ns, commit_ns);
        return *profile;
    }
    // Binder results: catalog, function registry, bound expressions
    std::unique_ptr<catalog::Catalog> catalog;
    std::unique_ptr<function::FunctionRegistry> func_registry;
    std::unique_ptr<binder::BoundStatement> bound_plan;
    // Presentation metadata: per-column label order for vertex formatting.
    LabelOrderByName label_order;

    ~StreamContext() {
        if (query_store) {
            const char* trace = std::getenv(config::kEnvIoTrace);
            if (trace != nullptr && *trace != '\0') {
                const uint64_t dispatches = query_store->ioDispatches();
                const uint64_t searches = query_store->wtSearchCount();
                const uint64_t search_nears = query_store->wtSearchNearCount();
                if (dispatches != 0 || searches != 0 || search_nears != 0)
                    spdlog::info("[io-trace] io_dispatches={} wt_search={} wt_search_near={} {} query={}", dispatches,
                                 searches, search_nears, query_store->ioDispatchSummary(), query_text);
            }
        }
        if (query_context && query_context->opTraceLogEnabled()) {
            const auto& records = query_context->opTraceRecords();
            for (const auto& record : records) {
                uint64_t child_wall_ns = 0;
                uint64_t child_cpu_ns = 0;
                for (const auto& other : records) {
                    if (other->parent == record.get()) {
                        child_wall_ns += other->wall_ns;
                        child_cpu_ns += other->cpu_ns;
                    }
                }
                const uint64_t self_wall_ns = record->wall_ns > child_wall_ns ? record->wall_ns - child_wall_ns : 0;
                const uint64_t self_cpu_ns = record->cpu_ns > child_cpu_ns ? record->cpu_ns - child_cpu_ns : 0;
                const std::string indent(record->depth * 2, ' ');
                spdlog::info("[op-trace] {}{} rows={} chunks={} self_cpu_ms={:.3f} incl_cpu_ms={:.3f} "
                             "self_wall_ms={:.3f} incl_wall_ms={:.3f}",
                             indent, record->name, record->rows, record->chunks, static_cast<double>(self_cpu_ns) / 1e6,
                             static_cast<double>(record->cpu_ns) / 1e6, static_cast<double>(self_wall_ns) / 1e6,
                             static_cast<double>(record->wall_ns) / 1e6);
            }
        }
    }

    /// 提交本语句的事务（无会话/显式事务 ⇒ 幂等成功 ✓）；必须检查返回值 ✓
    ///
    /// commit 是可能 fsync 的 WT 调用，必须经 Storage IO 池执行：Thrift 流结束时
    /// 当前线程是网络 IO 线程，Bolt 是 Compute 线程，直接提交都会阻塞错误的对象。
    folly::coro::Task<bool> commitAsync() {
        if (!session || !should_commit)
            co_return true;
        if (!query_store) {
            // 理论不可达（有 session 的语句一定构造了 query_store）；保留兜底。
            co_return (*session)->commit().committed();
        }
        auto outcome = co_await query_store->commitSession();
        if (!outcome.committed()) {
            spdlog::error("[StreamContext] commit failed: {}", outcome.message);
            co_return false;
        }
        co_return true;
    }
    /// 回滚本语句的事务（幂等 ✓）。析构路径不能 await；rollback 不 fsync，保留同步。
    void rollback() noexcept {
        if (session)
            (*session)->rollback();
    }
};

/// Top-level query execution engine.
/// Orchestrates: parse → logical plan → physical plan → execute.
/// Depends only on async interfaces — no direct sync store dependency.
class QueryExecutor {
public:
    struct Config {
        size_t compute_threads = 4;
        /// Shared, process-wide compute pool. When set, compute_threads is
        /// ignored; GraphManager owns one pool for every graph. Thrift query
        /// planning/operator execution also runs on it. Null keeps the legacy
        /// per-executor pool for tests that construct a QueryExecutor directly.
        std::shared_ptr<folly::CPUThreadPoolExecutor> compute_pool;
        /// Query memory/spill settings (JSON/env-resolved in the server).
        QueryMemoryConfig memory;
        /// Process-wide memory tracker shared by all QueryExecutors of a
        /// GraphManager. Null keeps an independent tracker for direct tests.
        std::shared_ptr<MemoryTracker> global_memory_tracker;
        Config() = default;
    };

    QueryExecutor(AsyncGraphDataStore& async_data, IAsyncGraphMetaStore& async_meta, SessionPool& session_pool,
                  Config config);
    ~QueryExecutor();

    /// Build the streaming execution context for one query. `cancel`, when given, is
    /// armed on the query's store wrapper so that every physical operator observes it
    /// (see IAsyncGraphDataStore::cancelled); pass nullptr for non-cancellable callers.
    /// `existing_session` 非空 ⇒ 语句加入一个**已开启**的显式事务（Bolt BEGIN…COMMIT ✓）：
    /// 不由本语句 begin/commit，会话仍由调用方持有 ✓。
    folly::coro::Task<std::shared_ptr<StreamContext>>
    prepareStream(const std::string& cypher_query, const std::unordered_map<std::string, Value>& params = {},
                  QueryCancel cancel = nullptr, SessionRef existing_session = std::nullopt);

    folly::Executor* computeExecutor() const {
        return compute_pool_.get();
    }

    /// 绑定每图的索引运行时注册表（可空：单测/极小化装配不启用在线索引运行时）。
    /// 生命周期由 GraphInstance 保证：registry 必须先于 executor 销毁。
    void setIndexRegistry(IndexRuntimeRegistry* registry) noexcept {
        index_registry_ = registry;
    }
    /// 绑定每图构建服务（null ⇒ CREATE INDEX 同步执行，供单测/极小化装配使用）。
    void setIndexBuildService(IndexBuildService* service) noexcept {
        index_builds_ = service;
    }
    /// 绑定每图使用闸门（后台构建持 Guard，DROP DATABASE 的 waitDrained 会等它退出）。
    void setUsageGate(std::shared_ptr<GraphUsageGate> gate) {
        usage_gate_ = std::move(gate);
    }
    /// 绑定每图 schema 代数 tracker（DROP 等"旧 pin 事务"用）。
    void setSchemaGenerationTracker(std::shared_ptr<SchemaGenerationTracker> tracker) {
        schema_generations_ = std::move(tracker);
    }
    /// 图级统计（GraphInstance 注入）；规划时取一次快照，不用 schema 里的近似计数。
    void setStatsStore(GraphStatsStore* store) {
        stats_store_ = store;
    }
    /// 测试钩子：DROP 清理等待旧 pin/读句柄的上限（默认 30s）。
    void setIndexPurgeWaitMs(uint32_t wait_ms) noexcept {
        index_purge_wait_ms_ = wait_ms;
    }
    /// PENDING_PURGE 重试（周期任务调用；测试可直接调用）。
    folly::coro::Task<void> retryPendingIndexCleanups();

private:
    folly::coro::Task<void> handleIndexDdl(const IndexDdlStatement& stmt, ExecutionResult& result);
    /// 构建数据侧完成后的落库：失败置 ERROR，成功置 PUBLIC + 发布运行时；返回错误串（空=成功）。
    folly::coro::Task<std::string> applyIndexBuildOutcome(const IndexBuildSpec& spec, const IndexBuildOutcome& outcome);
    /// 异步 DROP 的清理任务：删表成功 ⇒ 删除清理记录 + 运行时 PURGED；失败 ⇒ 转 orphan 等下次启动。
    folly::coro::Task<void> cleanupDroppedIndex(IAsyncGraphMetaStore::IndexCleanupRecord record,
                                                uint64_t drop_generation);

    // ---- 索引运行时注册表的维护（DDL 的三个时机：创建 / 发布/失败 / 删除） ----
    void registerIndexRuntime(const std::string& index_name, uint32_t label_id, bool is_edge);
    void publishIndexRuntime(const std::string& index_name);
    void failIndexRuntime(const std::string& index_name, std::string_view error = {});
    void retireIndexRuntime(uint32_t index_id);
    AsyncGraphDataStore& async_data_;
    IAsyncGraphMetaStore& async_meta_;
    Config config_;
    std::shared_ptr<MemoryTracker> global_memory_tracker_;
    std::shared_ptr<folly::CPUThreadPoolExecutor> compute_pool_;
    SessionPool& session_pool_;
    IndexRuntimeRegistry* index_registry_ = nullptr;
    IndexBuildService* index_builds_ = nullptr;
    std::shared_ptr<SchemaGenerationTracker> schema_generations_;
    GraphStatsStore* stats_store_ = nullptr;
    std::shared_ptr<GraphUsageGate> usage_gate_;
    uint32_t index_purge_wait_ms_ = 30000;
};

} // namespace compute
} // namespace eugraph
