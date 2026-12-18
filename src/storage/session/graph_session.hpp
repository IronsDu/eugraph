#pragma once

// `GraphSession`：一次**租约**的独占事务作用域（1 个 WtSession + 可变事务 + cursor provider）✓
//
// 设计依据：docs/storage/session-cursor-pool-design.md §3 / §4 / §5。
//  - 分配者 ≠ 持有者：`SessionPool` 拥有并复用本类型 ✓；本类型只负责**事务状态与收尾顺序** ✓
//  - **直接持有 `WtSession`** ✓：不做半截 backend 抽象（WT 类型本来就在存储层公开；
//    以后若真要换引擎，再在更外层做抽象 ✓）
//  - close()：关全部 cursor → 未提交（或毒化后事务仍开着）⇒ 回滚 ✓（绝不静默丢数据）
//  - **失败即禁止提交**：数据 op 失败经 `fail*()` 粘住 ⇒ `commit()` 直接拒绝并回滚 ✓
//  - 只有不可重试错误才毒化会话 ✓（Busy 可重试，见 `TxnErrorClass`）
//  - 纯事务状态机在 `TxnController`/`StickyError` ⇒ 可脱离 WT 单测 ✓

#include "common/schema/graph_schema.hpp"
#include "common/types/graph_types.hpp"
#include "storage/index/index_runtime_registry.hpp"
#include "storage/session/cursor_provider.hpp"
#include "storage/session/session_test_hooks.hpp"
#include "storage/session/session_types.hpp"
#include "storage/session/txn_controller.hpp"
#include "storage/stats/graph_stats.hpp"
#include "storage/wt_error.hpp"
#include "storage/wt_session.hpp"

#include <spdlog/spdlog.h>

#include <cerrno>
#include <functional>
#include <memory>
#include <optional>
#include <shared_mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>

namespace eugraph {

class SyncGraphDataStore;

class GraphSession {
public:
    /// `cursors == nullptr` ⇒ 默认的每会话缓存 provider ✓（测试可注入假 provider ✓）
    explicit GraphSession(WtSession session, std::shared_ptr<CursorProvider> cursors = nullptr)
        : session_(std::move(session)),
          cursors_(cursors ? std::move(cursors) : std::make_shared<SessionCursorProvider>(session_.get())) {}
    GraphSession(const GraphSession&) = delete;
    GraphSession& operator=(const GraphSession&) = delete;
    ~GraphSession() {
        close();
    } // 兜底：关 cursor + 回滚未提交（不负责归还 ✓）

    bool begin_read() {
        return begin(TxnKind::Read);
    }
    bool begin_write() {
        return begin(TxnKind::Write);
    }

    /// 显式提交（唯一成功路径 ✓）
    /// 先检查粘性错误：本事务出现过任何失败 ⇒ **拒绝提交**并回滚 ✓（绝不把部分写入当成功 ✗）
    TxnOutcome commit() {
        if (err_.has()) {
            const auto& first = err_.outcome();
            TxnOutcome refused{TxnState::Failed, first.wt_error,
                               "commit refused after earlier failure: " + first.message, err_.error_class()};
            rollback();
            return refused;
        }
        auto request = txn_.commit_request();
        if (!request) {
            runTransactionEndHooks();
            clearSchemaPin();
            TxnOutcome out{TxnState::Failed, 0, "commit without active transaction"};
            err_.set(out);
            return out;
        }

        TxnOutcome out;
        uint64_t stats_seq = 0;
        const bool stats_delta_pending = !stats_delta_.empty();
        // Held across journal write + data commit + apply so a stats checkpoint
        // cannot scan/compact a journal row before its transaction is committed.
        std::shared_lock<std::shared_mutex> stats_commit_guard;
        if (stats_delta_pending && stats_commit_guard_)
            stats_commit_guard = stats_commit_guard_();
        if (!session_) {
            out = TxnOutcome{TxnState::Failed, EINVAL, "commit: no WT session", TxnErrorClass::Unknown};
        } else {
            bool stats_failed = false;
            // journal 必须与用户数据在同一个 WT 事务中；失败则整个事务失败。
            if (stats_delta_pending && stats_journal_writer_) {
                stats_seq = stats_seq_allocator_ ? stats_seq_allocator_() : 0;
                const int stats_ret = stats_journal_writer_(session_.get(), stats_seq, stats_delta_);
                if (stats_ret != 0) {
                    // commit_transaction 尚未调用，后端事务仍开着；这里按 WT 自身
                    // 提交失败的路径显式回滚，同时保留真实 WT 错误码/分类。
                    const int rollback_ret = session_.get()->rollback_transaction(session_.get(), nullptr);
                    if (rollback_ret != 0) {
                        out = TxnOutcome{TxnState::Failed, rollback_ret,
                                         "stats journal write failed, rollback failed: " +
                                             std::string(describeWtError(rollback_ret)),
                                         TxnErrorClass::Unknown};
                        txn_.poison();
                        err_.set(out);
                        summary_written_.clear();
                        clearStatsDelta();
                        runTransactionEndHooks();
                        clearSchemaPin();
                        return out;
                    }
                    out = TxnOutcome{TxnState::Failed, stats_ret,
                                     "stats journal write failed: " + std::string(describeWtError(stats_ret)),
                                     classifyWtError(stats_ret)};
                    stats_failed = true;
                }
            }
            if (!stats_failed) {
                int ret = 0;
                const int injected = session_hooks::point("commit.before_wt");
                if (injected != 0) {
                    // 测试注入：模拟 WT 提交失败路径（WT 自己在 commit error 里回滚事务）。
                    const int rollback_ret = session_.get()->rollback_transaction(session_.get(), nullptr);
                    if (rollback_ret != 0) {
                        out = TxnOutcome{TxnState::Failed, rollback_ret,
                                         "injected commit failure, rollback failed: " +
                                             std::string(describeWtError(rollback_ret)),
                                         TxnErrorClass::Unknown};
                        txn_.poison();
                        err_.set(out);
                        summary_written_.clear();
                        clearStatsDelta();
                        runTransactionEndHooks();
                        clearSchemaPin();
                        return out;
                    }
                    ret = injected;
                } else {
                    ret = session_.get()->commit_transaction(session_.get(), nullptr);
                }
                if (ret == 0)
                    out = TxnOutcome{TxnState::Committed, 0, {}, TxnErrorClass::None};
                else
                    out = TxnOutcome{TxnState::Failed, ret, describeWtError(ret), classifyWtError(ret)};
            }
        }
        txn_.on_commit_result(out);
        err_.set(out);
        summary_written_.clear();
        // 统计是 advisory：commit 成功后合并；失败时随事务丢弃。
        if (out.state == TxnState::Committed && stats_delta_pending && stats_apply_) {
            try {
                stats_apply_(stats_delta_, stats_seq);
            } catch (...) {
                // 统计合并失败不能把已提交的数据说成失败；下次重建可修复。
            }
        }
        clearStatsDelta();
        runTransactionEndHooks();
        clearSchemaPin();
        return out;
    }

    /// 回滚（幂等 ✓）；不洗白毒化 ✗
    /// 回滚失败 ⇒ 会话不可信：毒化并粘住错误，池会销毁它（绝不带着未收尾事务回池 ✗）。
    void rollback() noexcept {
        if (txn_.transaction_open() && session_) {
            const int ret = session_.get()->rollback_transaction(session_.get(), nullptr);
            if (ret != 0) {
                spdlog::error("[GraphSession] rollback_transaction failed: {}", describeWtError(ret));
                txn_.poison();
                err_.set(TxnOutcome{TxnState::Failed, ret,
                                    std::string("rollback_transaction failed: ") + describeWtError(ret),
                                    classifyWtError(ret)});
                runTransactionEndHooks();
                clearSchemaPin();
                return; // 保留 transaction_open：由池销毁/会话析构收尾 ✓
            }
        }
        txn_.on_rollback();
        summary_written_.clear();
        runTransactionEndHooks();
        clearSchemaPin();
    }

    /// 收尾：关全部 cursor → 后端事务仍开着 ⇒ 回滚 ✓（归还由池负责 ✓）
    void close() noexcept {
        if (closed_)
            return;
        closed_ = true;
        // cursor 必须先于事务回滚/会话复用关闭：WtCursor 绑定 WT session ✓
        if (cursors_)
            cursors_->clear();
        if (txn_.transaction_open()) {
            if (session_) {
                const int ret = session_.get()->rollback_transaction(session_.get(), nullptr);
                if (ret != 0) {
                    spdlog::error("[GraphSession] close rollback failed: {}", describeWtError(ret));
                    txn_.poison();
                    err_.set(TxnOutcome{TxnState::Failed, ret,
                                        std::string("close rollback failed: ") + describeWtError(ret),
                                        classifyWtError(ret)});
                    runTransactionEndHooks();
                    clearSchemaPin();
                    return; // 毒化 ⇒ 池销毁；不谎报“已回滚” ✓
                }
            }
            txn_.on_rollback();
            summary_written_.clear();
            spdlog::warn("[GraphSession] 未提交就收尾 ⇒ 已回滚（调用方应显式 commit/rollback）");
        }
        runTransactionEndHooks();
        clearSchemaPin();
    }

    /// 记录本事务的一次失败（数据 op / 表原语）✓
    ///  - 任何失败都会阻止后续 commit ✓
    ///  - 不可重试类错误同时毒化会话 ✓（池销毁，不回池）
    void fail(TxnErrorClass error_class, int wt_error, std::string message) {
        err_.set(TxnOutcome{TxnState::Failed, wt_error, std::move(message), error_class});
        if (poisons_session(error_class))
            txn_.poison();
    }
    /// 数据 op 返回 WT 错误码时的统一入口 ✓
    void fail_from_wt(int wt_error, std::string message) {
        fail(classifyWtError(wt_error), wt_error, std::move(message));
    }

    // ==================== schema 版本 pin（在线索引构建）====================
    /// 事务开始时的 schema 快照代数/兼容版本。语义见设计 §10.1：
    ///   * 索引可用性冻结在事务开始（`public_generation <= pin.generation` 才可选）；
    ///   * 兼容新增（新标签/属性）仍按语句边界采用（读活 schema）；
    ///   * `compat_version` 变化时整体退回旧视图（破坏性 DDL 尚未开放）。
    struct SchemaPin {
        uint64_t generation = 0;
        uint64_t compat_version = 0;
        bool valid = false;
        bool tracked = false; ///< 是否已在图级 tracker 计数（每事务只计一次）
        /// 事务开始时固定的 schema 版本；旧版本由服务用引用计数管理。
        std::shared_ptr<const GraphSchema> schema;
    };
    void setSchemaPin(SchemaPin pin) noexcept {
        schema_pin_ = pin;
    }
    const SchemaPin& schemaPin() const noexcept {
        return schema_pin_;
    }
    void clearSchemaPin() noexcept {
        schema_pin_ = {};
        releaseIndexAdmissions();
        clearStatsDelta();
    }

    // ==================== 统计 delta / journal ====================
    /// 事务本地统计增量；写路径只改这里，commit 成功后才合并到 GraphStatsStore。
    StatsDelta& statsDelta() noexcept {
        return stats_delta_;
    }
    const StatsDelta& statsDelta() const noexcept {
        return stats_delta_;
    }
    bool hasStatsDelta() const noexcept {
        return !stats_delta_.empty();
    }
    void clearStatsDelta() noexcept {
        stats_delta_ = {};
    }
    using StatsSeqAllocator = std::function<uint64_t()>;
    using StatsJournalWriter = std::function<int(WT_SESSION*, uint64_t, const StatsDelta&)>;
    using StatsApply = std::function<void(const StatsDelta&, uint64_t)>;
    /// 返回 commit 期间持有的 shared lock；checkpoint 用 unique lock 阻止
    /// journal scan/compact 与尚未提交的 journal 行交错。
    using StatsCommitGuard = std::function<std::shared_lock<std::shared_mutex>()>;
    /// 由数据层在 for_session() 时绑定：journal 写入同一 WT 事务，提交后 apply。
    void setStatsSink(StatsSeqAllocator alloc, StatsJournalWriter writer, StatsApply apply,
                      StatsCommitGuard commit_guard = {}) {
        stats_seq_allocator_ = std::move(alloc);
        stats_journal_writer_ = std::move(writer);
        stats_apply_ = std::move(apply);
        stats_commit_guard_ = std::move(commit_guard);
    }
    bool hasStatsSink() const noexcept {
        return static_cast<bool>(stats_apply_);
    }

    // ==================== 事务级索引准入 ====================
    /// 准入 guard 必须持有到整个用户事务结束：FINALIZE 的 closeAndWait 等的是
    /// 事务，不是单条索引写入。只有同一个事务已经持有某索引准入时，后续写入
    /// 才可以在闸门关闭后继续写 delta，避免"事务等 FINALIZE、FINALIZE 等事务"死锁。
    bool hasIndexAdmission(uint32_t index_id) const noexcept {
        return index_admissions_.find(index_id) != index_admissions_.end();
    }
    bool hasAnyIndexAdmission() const noexcept {
        return !index_admissions_.empty();
    }
    void bindIndexAdmission(uint32_t index_id, IndexWriteGuard guard) {
        index_admissions_.insert_or_assign(index_id, std::move(guard));
    }
    void releaseIndexAdmissions() noexcept {
        index_admissions_.clear();
    }
    void markSchemaPinTracked() noexcept {
        schema_pin_.tracked = true;
    }

    // ==================== 事务结束回调（通用，不依赖具体特性）====================
    /// 注册"事务结束时必须执行"的回调（如释放写准入名额、解绑 schema pin）。
    /// commit/rollback/close 时**逐个执行**（异常吞掉，保证其余回调仍执行）。
    void onTransactionEnd(std::function<void()> hook) {
        if (hook)
            txn_end_hooks_.push_back(std::move(hook));
    }
    void runTransactionEndHooks() noexcept {
        std::vector<std::function<void()>> hooks;
        hooks.swap(txn_end_hooks_);
        for (auto& hook : hooks) {
            try {
                hook();
            } catch (...) {
                // 事务收尾路径：回调失败不能让收尾半途而废。
            }
        }
    }
    size_t transactionEndHookCount() const noexcept {
        return txn_end_hooks_.size();
    }

    /// 会话级 cursor 缓存（§7 ✓）：同表复用 ✓；close()/end_statement() 统一关闭 ✓
    /// 打开失败 ⇒ `valid()==false` + `error()` ✓（调用方必须 `fail_from_wt()` ✓）
    [[nodiscard]] CursorHandle acquire_cursor(const std::string& table) {
        return cursors_->acquire(table);
    }
    /// 扫描用**独立** cursor（不复用缓存 ✓；可同表并发 ✓）
    [[nodiscard]] CursorHandle acquire_scan_cursor(const std::string& table) {
        return cursors_->acquire_scan(table);
    }
    /// 唯一索引写入用：WT cursor 必须 overwrite=false，避免重复 key 覆盖已有条目。
    [[nodiscard]] CursorHandle acquire_no_overwrite_cursor(const std::string& table) {
        return cursors_->acquire_no_overwrite(table);
    }
    /// 语句边界（显式事务跨语句/测试）：只清 cursor 缓存，不结束事务 ✓
    void end_statement() noexcept {
        if (cursors_)
            cursors_->clear();
    }
    void reset_for_reuse() noexcept {
        // 非致命失败后事务可能仍开着（例如 Busy 未提交）⇒ 必须先回滚再复位 ✓
        if (txn_.transaction_open())
            rollback();
        if (cursors_)
            cursors_->clear();
        txn_.reset();
        err_.clear();
        runTransactionEndHooks();
        clearSchemaPin();
        closed_ = false; // close() 会置真 ✗ ⇒ 复用前必须复位 ✓
    }

    [[nodiscard]] bool active() const noexcept {
        return txn_.active();
    }

    /// Vertex summaries written by this transaction.  A summary is normally a
    /// committed cache row, but a fresh `insertVertex` writes it inside the
    /// user transaction; a later property/label mutation in the same
    /// transaction must delete that uncommitted row through this session rather
    /// than a separate autocommit session (which cannot see it).
    void markSummaryWritten(VertexId vid) {
        summary_written_.insert(vid);
    }
    bool consumeSummaryWritten(VertexId vid) {
        return summary_written_.erase(vid) != 0;
    }
    void clearSummaryWritten() noexcept {
        summary_written_.clear();
    }
    [[nodiscard]] TxnState state() const noexcept {
        return txn_.state();
    }
    [[nodiscard]] TxnKind kind() const noexcept {
        return txn_.kind();
    }
    [[nodiscard]] bool poisoned() const noexcept {
        return txn_.poisoned();
    }
    /// 本事务是否已出现失败（⇒ 不允许提交 ✓）
    [[nodiscard]] bool transaction_failed() const noexcept {
        return err_.has();
    }
    [[nodiscard]] const StickyError& error() const noexcept {
        return err_;
    }
    [[nodiscard]] bool closed() const noexcept {
        return closed_;
    }

private:
    friend class SyncGraphDataStore;

    /// 仅**存储层**使用（§3 ✓；业务层不得直接读写 WT）
    [[nodiscard]] WT_SESSION* wt_session() const noexcept {
        return session_.get();
    }

    bool begin(TxnKind kind) {
        if (closed_ || txn_.poisoned())
            return false;
        // 先确认新事务真的能开始；失败时**不得**清掉上一个事务的粘性错误 ✗
        // （否则重复 begin 会洗掉失败标记，后续 commit 会把部分写入当成功）
        if (!txn_.begin(kind))
            return false;
        // 新事务成功开始后，才清掉上一个事务留下的非致命错误 ✓
        if (err_.has())
            err_.clear();
        summary_written_.clear();
        if (!session_) {
            txn_.on_rollback();
            err_.set(TxnOutcome{TxnState::Failed, EINVAL, "begin: no WT session", TxnErrorClass::Unknown});
            return false;
        }
        const int ret = session_.get()->begin_transaction(session_.get(), "isolation=snapshot");
        if (ret != 0) {
            txn_.on_rollback();
            const TxnErrorClass cls = classifyWtError(ret);
            err_.set(TxnOutcome{TxnState::Failed, ret, "begin_transaction failed", cls});
            // begin 失败通常可重试（事务根本没开）；只有引擎 panic 才毒化 ✓
            if (cls == TxnErrorClass::Panic)
                txn_.poison();
            return false;
        }
        return true;
    }

    WtSession session_;                       // 独占 1 个 WT session ✓
    std::shared_ptr<CursorProvider> cursors_; // cursor 所有权边界 ✓（默认每会话缓存）
    TxnController txn_{};
    StickyError err_{};
    std::unordered_set<VertexId> summary_written_;
    /// 事务开始时绑定的 schema 版本（见上）。
    SchemaPin schema_pin_;
    /// 事务结束时需要释放的资源（RAII 闭包）。事务结束统一清空，防止资源泄漏。
    std::vector<std::function<void()>> txn_end_hooks_;
    /// index_id → 事务级写准入（commit/rollback/close 时统一释放）。
    std::unordered_map<uint32_t, IndexWriteGuard> index_admissions_;

    StatsDelta stats_delta_;
    StatsSeqAllocator stats_seq_allocator_;
    StatsJournalWriter stats_journal_writer_;
    StatsApply stats_apply_;
    StatsCommitGuard stats_commit_guard_;
    bool closed_ = false;
};

/// 可选的非拥有会话引用 ✓（显式事务跨语句传递用；无裸指针 ✓）
using SessionRef = std::optional<std::reference_wrapper<GraphSession>>;

} // namespace eugraph
