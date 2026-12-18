#pragma once

// WT 错误分类的**纯类型**（不依赖 WiredTiger，也不依赖会话/事务状态机）。
//
// 为什么单独成文件：`storage/wt_error.hpp`（WT 原语层）需要把返回码分类成
// `TxnErrorClass`，而该 enum 原先定义在 `storage/data/session_types.hpp` ——
// 等于最底层 include 了上层目录。分类语义属于"WT 错误码 → 重试/毒化"这一层，
// 与事务状态机（TxnState / TxnOutcome / StickyError）无关，故拆到独立头，
// 供 `wt_error.hpp`（WT 层）与 `storage/session/session_types.hpp`（会话层）共用。
//
// 设计依据：docs/storage/session-cursor-pool-design.md §5。

#include <cstdint>

namespace eugraph {

/// WT 错误分类（§5）：决定「能否重试」与「是否毒化会话 ✓」
enum class TxnErrorClass : uint8_t {
    None,          // 成功
    Busy,          // EBUSY：可重试，**不毒化** ✓
    Rollback,      // WT_ROLLBACK：事务失效 ⇒ 毒化，语句边界可换会话重试 ✓
    CacheOverflow, // WT_CACHE_OVERFLOW：事务过大 ⇒ 毒化 ✓
    Panic,         // WT_PANIC：引擎不可信 ⇒ 毒化并停止服务 ✓
    Unknown,       // 未知错误 ⇒ 保守毒化 ✓
    UniqueConflict // 唯一索引冲突 ⇒ 不可重试（loader/语句必须失败）
};

[[nodiscard]] constexpr bool is_retryable(TxnErrorClass cls) noexcept {
    return cls == TxnErrorClass::Busy;
}

/// 能否丢弃当前事务、用**新事务/新会话**重试整个操作（而不是复用原会话）：
///  - Busy：本事务未生效，原会话仍可复用，但整批重放同样合法；
///  - Rollback：WT 在提交/写入时回滚了整个事务（例如缓存紧张触发
///    eviction 的 oldest-transaction 回滚），会话已不可信，必须换会话重放。
///
/// 与 `is_retryable()`（原会话能否直接复用）区分：Rollback 会毒化会话，
/// 但批量导入可以在新会话上安全地重放整批事务（WT 返回非 0 表示未提交）。
[[nodiscard]] constexpr bool is_retryable_on_new_session(TxnErrorClass cls) noexcept {
    return cls == TxnErrorClass::Busy || cls == TxnErrorClass::Rollback;
}

/// 是否**必须销毁**该会话（不回池）✓：保守策略——未知错误也算不可信 ✗
[[nodiscard]] constexpr bool poisons_session(TxnErrorClass cls) noexcept {
    return cls == TxnErrorClass::Rollback || cls == TxnErrorClass::CacheOverflow || cls == TxnErrorClass::Panic ||
           cls == TxnErrorClass::Unknown || cls == TxnErrorClass::UniqueConflict;
}

[[nodiscard]] constexpr const char* to_string(TxnErrorClass cls) noexcept {
    switch (cls) {
    case TxnErrorClass::None:
        return "None";
    case TxnErrorClass::Busy:
        return "Busy";
    case TxnErrorClass::Rollback:
        return "Rollback";
    case TxnErrorClass::CacheOverflow:
        return "CacheOverflow";
    case TxnErrorClass::Panic:
        return "Panic";
    case TxnErrorClass::Unknown:
        return "Unknown";
    case TxnErrorClass::UniqueConflict:
        return "UniqueConflict";
    }
    return "Unknown";
}

} // namespace eugraph
