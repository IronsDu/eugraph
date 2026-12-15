#pragma once

#include "common/config/env_vars.hpp"
#include "query/physical_plan/memory/memory_tracker.hpp"
#include "query/physical_plan/spill/spill_context.hpp"
#include "query/physical_plan/spill/spill_memory_manager.hpp"
#include "query/profile/query_profile.hpp"
#include "storage/storage_op_metrics.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace eugraph {
namespace compute {

/// Cooperative cancellation flag for one statement. Armed once -- typically when
/// the client goes away -- and checked by the operators as they consume each batch
/// of upstream chunks. A cancelled operator stops producing, and because the
/// execution model is pull-based the rest of the tree unwinds on its own; the
/// stream teardown then rolls the transaction back.
///
/// Deliberately a plain flag rather than a folly cancellation token: the check
/// points are chosen by the operators, and this needs no coroutine plumbing.
using QueryCancel = std::shared_ptr<const std::atomic<bool>>;

/// Per-statement execution state, shared by every operator of one physical plan.
///
/// It exists so that statement-scoped state has a statement-scoped home: a token
/// here can only ever belong to one statement, whereas the store it used to live on
/// (IAsyncGraphDataStore) is shared by every query of a graph.
///
/// Held through std::shared_ptr (see PhysicalOperator::setQueryContext), so it is
/// destroyed together with the last operator of the tree, whatever order the tree
/// happens to be torn down in.
///
/// The destructor deliberately does NO work: ending the statement's transaction
/// belongs to the teardown paths that destroy the stream first
/// (BoltSession::abandonStream, StreamAbandonRollback). Rolling back from here
/// would free the WT session while operator destructors are still closing the
/// cursors that live in it.
struct OpTraceRecord {
    std::string name;
    std::string details;
    std::vector<std::string> identifiers;
    uint64_t chunks = 0;
    uint64_t rows = 0;
    uint64_t wall_ns = 0;
    uint64_t cpu_ns = 0;
    OpTraceRecord* parent = nullptr;
    uint32_t depth = 0;
    uint64_t spill_files = 0;
    uint64_t spill_write_bytes = 0;
    uint64_t spill_read_bytes = 0;
    /// Per-operator storage counters. Only allocated when PROFILE is enabled;
    /// aggregate points at the statement-level counters.
    std::shared_ptr<StorageOpCounters> counters;
    /// Per-operator memory tracker (child of the statement tracker). Present for
    /// operators attached to a statement that has a MemoryTracker.
    std::shared_ptr<MemoryTracker> memory_tracker;
};

// Trace/counter context is statement-scoped and lives inside QueryContext (no
// thread-local): a statement executes one coroutine at a time, so a plain field
// is enough, and it cannot leak across statements/threads the way the old
// thread-local did (#310).

class QueryContext {
public:
    explicit QueryContext(QueryCancel cancel = nullptr, bool profile = false,
                          std::shared_ptr<MemoryTracker> memory = nullptr,
                          std::shared_ptr<SpillContext> spill = nullptr)
        : cancel_(std::move(cancel)), op_trace_(enabledFromEnv(config::kEnvOpTrace)), profile_(profile),
          op_trace_log_(op_trace_), memory_(std::move(memory)), spill_(std::move(spill)) {
        if (profile_)
            statement_counters_ = std::make_shared<StorageOpCounters>();
        // Storage calls issued between a traced operator's resume and suspend
        // are charged here; the statement's AsyncGraphDataStore reads it per
        // dispatch (#310).
        profile_state_ = std::make_shared<StorageProfileState>();
        if (memory_ && spill_)
            spill_memory_manager_ = SpillMemoryManager::create(memory_.get());
    }

    /// Operator-level trace is opt-in: disabled means executeChunkTraced() returns
    /// the operator's generator directly, with no wrapper coroutine.
    bool opTraceEnabled() const noexcept {
        return op_trace_ || profile_;
    }

    bool profileEnabled() const noexcept {
        return profile_;
    }

    /// Debug logging (EUGRAPH_OP_TRACE) is separate from PROFILE collection:
    /// a PROFILE statement must not spam the server log with op-trace lines.
    bool opTraceLogEnabled() const noexcept {
        return op_trace_log_;
    }

    const std::shared_ptr<StorageOpCounters>& statementCounters() const noexcept {
        return statement_counters_;
    }

    const std::shared_ptr<MemoryTracker>& memory() const noexcept {
        return memory_;
    }

    /// Create a child tracker owned by an operator. Returns null when this
    /// statement has no memory tracker (unit tests / minimal construction).
    std::shared_ptr<MemoryTracker> createOperatorMemoryTracker(const std::string& label) const {
        if (!memory_)
            return nullptr;
        return std::make_shared<MemoryTracker>(label, 0, memory_);
    }

    const std::shared_ptr<SpillContext>& spillContext() const noexcept {
        return spill_;
    }

    const std::shared_ptr<SpillMemoryManager>& spillMemoryManager() const noexcept {
        return spill_memory_manager_;
    }

    /// Per-statement "current operator counters" slot (see StorageProfileState).
    StorageProfileState* profileState() const noexcept {
        return profile_state_.get();
    }

    /// Parent record for a lazily created trace record: the traced wrapper
    /// installs its own record here while it runs and restores the caller's
    /// when it suspends. Statement-scoped, so no thread-local is involved.
    OpTraceRecord* currentOpTrace() const noexcept {
        return current_op_trace_;
    }
    void setCurrentOpTrace(OpTraceRecord* record) noexcept {
        current_op_trace_ = record;
    }

    /// Register one operator execution record. Execution is pull-based and
    /// single-threaded, so no synchronization is needed here.
    std::shared_ptr<OpTraceRecord> addOpTrace(std::string name, OpTraceRecord* parent,
                                              std::vector<std::string> identifiers = {}) {
        auto record = std::make_shared<OpTraceRecord>();
        record->name = std::move(name);
        record->parent = parent;
        record->depth = parent ? parent->depth + 1 : 0;
        record->identifiers = std::move(identifiers);
        if (profile_) {
            record->counters = std::make_shared<StorageOpCounters>();
            record->counters->aggregate = statement_counters_;
        }
        op_trace_records_.push_back(record);
        return record;
    }

    /// Materialize the tree/metrics when the stream is fully consumed.
    QueryProfile buildProfile(uint64_t planning_ns, uint64_t execution_ns, uint64_t commit_ns) const;

    const std::vector<std::shared_ptr<OpTraceRecord>>& opTraceRecords() const noexcept {
        return op_trace_records_;
    }

    /// True once the caller cancelled this statement (for Bolt: the client went
    /// away). Operators read it as they consume upstream chunks; a cancelled
    /// operator co_returns and the pull-based tree unwinds.
    bool cancelled() const {
        return cancel_ && cancel_->load(std::memory_order_relaxed);
    }

private:
    static bool enabledFromEnv(const char* name) {
        const char* value = std::getenv(name);
        return value != nullptr && *value != '\0';
    }

    QueryCancel cancel_;
    bool op_trace_ = false;
    bool profile_ = false;
    bool op_trace_log_ = false;
    std::shared_ptr<StorageOpCounters> statement_counters_;
    std::shared_ptr<StorageProfileState> profile_state_;
    OpTraceRecord* current_op_trace_ = nullptr;
    std::vector<std::shared_ptr<OpTraceRecord>> op_trace_records_;
    std::shared_ptr<MemoryTracker> memory_;
    std::shared_ptr<SpillContext> spill_;
    std::shared_ptr<SpillMemoryManager> spill_memory_manager_;
};

inline QueryProfile QueryContext::buildProfile(uint64_t planning_ns, uint64_t execution_ns, uint64_t commit_ns) const {
    QueryProfile profile;
    profile.planning_ns = planning_ns;
    profile.execution_ns = execution_ns;
    profile.commit_ns = commit_ns;

    std::unordered_map<const OpTraceRecord*, std::shared_ptr<ProfileNode>> nodes;
    nodes.reserve(op_trace_records_.size());
    for (const auto& record : op_trace_records_) {
        auto node = std::make_shared<ProfileNode>();
        const auto open = record->name.find('(');
        node->operator_type = open == std::string::npos ? record->name : record->name.substr(0, open);
        node->details = record->name;
        node->identifiers = record->identifiers;
        node->rows = record->rows;
        node->chunks = record->chunks;
        node->inclusive_wall_ns = record->wall_ns;
        node->inclusive_cpu_ns = record->cpu_ns;
        if (record->counters) {
            node->wt_search = record->counters->wt_search.load(std::memory_order_relaxed);
            node->wt_search_near = record->counters->wt_search_near.load(std::memory_order_relaxed);
            node->scan_rows = record->counters->wt_scan_rows.load(std::memory_order_relaxed);
            node->io_dispatches = record->counters->io_dispatches.load(std::memory_order_relaxed);
            node->prefetch_hits = record->counters->prefetch_hits.load(std::memory_order_relaxed);
            node->prefetch_misses = record->counters->prefetch_misses.load(std::memory_order_relaxed);
            node->db_hits = node->wt_search + node->wt_search_near + node->scan_rows;
        }
        if (record->memory_tracker) {
            node->memory_peak_bytes = record->memory_tracker->peak();
            node->memory_limit_hits = record->memory_tracker->limitHits();
        }
        node->spill_files = record->spill_files;
        node->spill_write_bytes = record->spill_write_bytes;
        node->spill_read_bytes = record->spill_read_bytes;
        nodes.emplace(record.get(), node);
        if (record->parent) {
            auto parent_it = nodes.find(record->parent);
            if (parent_it != nodes.end())
                parent_it->second->children.push_back(node);
            else
                profile.roots.push_back(node);
        } else {
            profile.roots.push_back(node);
        }
    }

    std::function<void(ProfileNode&)> finalize = [&](ProfileNode& node) {
        uint64_t child_wall = 0;
        uint64_t child_cpu = 0;
        for (auto& child : node.children) {
            finalize(*child);
            child_wall += child->inclusive_wall_ns;
            child_cpu += child->inclusive_cpu_ns;
        }
        node.self_wall_ns = node.inclusive_wall_ns > child_wall ? node.inclusive_wall_ns - child_wall : 0;
        node.self_cpu_ns = node.inclusive_cpu_ns > child_cpu ? node.inclusive_cpu_ns - child_cpu : 0;
    };
    for (auto& root : profile.roots)
        finalize(*root);

    if (!profile.roots.empty()) {
        profile.rows = profile.roots.front()->rows;
        profile.chunks = profile.roots.front()->chunks;
    }
    if (statement_counters_) {
        profile.db_hits = statement_counters_->wt_search.load(std::memory_order_relaxed) +
                          statement_counters_->wt_search_near.load(std::memory_order_relaxed) +
                          statement_counters_->wt_scan_rows.load(std::memory_order_relaxed);
        profile.wt_search = statement_counters_->wt_search.load(std::memory_order_relaxed);
        profile.wt_search_near = statement_counters_->wt_search_near.load(std::memory_order_relaxed);
        profile.scan_rows = statement_counters_->wt_scan_rows.load(std::memory_order_relaxed);
        profile.io_dispatches = statement_counters_->io_dispatches.load(std::memory_order_relaxed);
        profile.prefetch_hits = statement_counters_->prefetch_hits.load(std::memory_order_relaxed);
        profile.prefetch_misses = statement_counters_->prefetch_misses.load(std::memory_order_relaxed);
    } else {
        for (const auto& record : op_trace_records_) {
            if (record->counters) {
                profile.wt_search += record->counters->wt_search.load(std::memory_order_relaxed);
                profile.wt_search_near += record->counters->wt_search_near.load(std::memory_order_relaxed);
                profile.scan_rows += record->counters->wt_scan_rows.load(std::memory_order_relaxed);
                profile.io_dispatches += record->counters->io_dispatches.load(std::memory_order_relaxed);
                profile.prefetch_hits += record->counters->prefetch_hits.load(std::memory_order_relaxed);
                profile.prefetch_misses += record->counters->prefetch_misses.load(std::memory_order_relaxed);
            }
        }
        profile.db_hits = profile.wt_search + profile.wt_search_near + profile.scan_rows;
    }
    if (memory_) {
        profile.query_memory_peak_bytes = memory_->peak();
        profile.query_memory_limit_bytes = memory_->limit();
        if (const auto& parent = memory_->parent()) {
            profile.global_memory_peak_bytes = parent->peak();
            profile.global_memory_limit_bytes = parent->limit();
        }
    }
    if (spill_) {
        profile.spill_files = spill_->filesCreated();
        profile.spill_write_bytes = spill_->totalWrittenBytes();
        profile.spill_read_bytes = spill_->totalReadBytes();
        profile.spill_peak_bytes = spill_->peakBytes();
    }
    return profile;
}

} // namespace compute
} // namespace eugraph
