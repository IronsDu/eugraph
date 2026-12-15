#pragma once
/// 统计 checkpoint 的**测试钩子**。
///
/// 约定与 `storage/index/index_test_hooks.hpp` 一致：生产代码里恒存在、默认
/// no-op；未安装时只有一次 atomic 检查；安装的 handler 在钩子点同步调用，
/// 测试可以在其中阻塞以控制并发时序。
///
/// 已定义的点：
///   `checkpoint.after_scan` —— 已退出 snapshot/journal 扫描并释放
///   `stats_checkpoint_mu_` unique lock，尚未开始写新 snapshot/删除 journal。

#include <atomic>
#include <functional>
#include <mutex>
#include <string_view>
#include <utility>

namespace eugraph::stats_hooks {

using Handler = std::function<void(std::string_view point)>;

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

inline void point(std::string_view name) {
    if (!installed().load(std::memory_order_acquire))
        return;
    Handler copy;
    {
        std::lock_guard<std::mutex> lock(handlerMutex());
        copy = handler();
    }
    if (copy)
        copy(name);
}

} // namespace eugraph::stats_hooks
