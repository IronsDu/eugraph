#pragma once
/// WT 表写入/删除原语的**故障注入测试钩子**。
///
/// 约定与 `storage/index/index_test_hooks.hpp`、`storage/stats/stats_test_hooks.hpp` 一致：
/// 生产代码里恒存在、默认 no-op；未安装时只有一次 atomic 检查。
///
/// 钩子点在真正执行 WT cursor 操作**之前**调用；返回非 0 时原语直接返回该
/// 错误码（模拟 WT cursor 操作在事务中失败），不触碰 WT。
///
/// 已定义的操作名：
///   `put`    —— `table_put` 的 cursor insert；
///   `delete` —— `table_del` 的 cursor remove。

#include <atomic>
#include <functional>
#include <mutex>
#include <string_view>
#include <utility>

namespace eugraph::wt_table_hooks {

using Handler = std::function<int(std::string_view table, std::string_view operation)>;

inline std::atomic<bool>& installed() {
    static std::atomic<bool> flag{false};
    return flag;
}

inline std::mutex& handlerMutex() {
    static std::mutex mutex;
    return mutex;
}

inline Handler& handler() {
    static Handler h;
    return h;
}

inline void install(Handler h) {
    {
        std::lock_guard<std::mutex> lock(handlerMutex());
        handler() = std::move(h);
    }
    installed().store(handler() != nullptr, std::memory_order_release);
}

inline void clear() {
    {
        std::lock_guard<std::mutex> lock(handlerMutex());
        handler() = nullptr;
    }
    installed().store(false, std::memory_order_release);
}

inline bool hasHandler() {
    return installed().load(std::memory_order_acquire);
}

inline int point(std::string_view table, std::string_view operation) {
    if (!installed().load(std::memory_order_acquire))
        return 0;
    Handler copy;
    {
        std::lock_guard<std::mutex> lock(handlerMutex());
        copy = handler();
    }
    return copy ? copy(table, operation) : 0;
}

} // namespace eugraph::wt_table_hooks
