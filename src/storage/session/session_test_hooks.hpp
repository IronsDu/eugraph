#pragma once
/// 会话/事务的**测试钩子**。
///
/// 约定与 `storage/index/index_test_hooks.hpp`、`storage/stats/stats_test_hooks.hpp`
/// 一致：生产代码里恒存在、默认 no-op；未安装时只有一次 atomic 检查。
/// handler 在钩子点同步调用，返回值 0 表示不注入，非 0 为注入的 WT 错误码。
///
/// 已定义的点：
///   `commit.before_wt` —— `GraphSession::commit()` 真正调用 WT commit 之前。
///   注入非 0 时，GraphSession 会像 WT 自身提交失败一样回滚后端事务，并返回
///   对应分类的 `TxnOutcome`。

#include <atomic>
#include <functional>
#include <mutex>
#include <string_view>
#include <utility>

namespace eugraph::session_hooks {

using Handler = std::function<int(std::string_view point)>;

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

inline int point(std::string_view name) {
    if (!installed().load(std::memory_order_acquire))
        return 0;
    Handler copy;
    {
        std::lock_guard<std::mutex> lock(handlerMutex());
        copy = handler();
    }
    return copy ? copy(name) : 0;
}

} // namespace eugraph::session_hooks
