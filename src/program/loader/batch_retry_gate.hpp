#pragma once
/// Loader 侧的批量导入退避协调器。
///
/// 服务端只做单次尝试并返回可分类错误；loader 只在服务端确认未提交
/// （retryable=true）时重试。首次可重试失败后退化为所有批量 RPC 串行
/// （单并发），一次成功提交后恢复客户端配置的并发数。

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace eugraph::loader {

class BatchRetryGate {
public:
    class Permit {
    public:
        Permit() noexcept = default;
        Permit(Permit&& other) noexcept : gate_(other.gate_) {
            other.gate_ = nullptr;
        }
        Permit& operator=(Permit&& other) noexcept {
            if (this != &other) {
                reset();
                gate_ = other.gate_;
                other.gate_ = nullptr;
            }
            return *this;
        }
        Permit(const Permit&) = delete;
        Permit& operator=(const Permit&) = delete;
        ~Permit() {
            reset();
        }

        void reset() noexcept {
            if (gate_ != nullptr) {
                auto* gate = gate_;
                gate_ = nullptr;
                gate->release();
            }
        }

    private:
        friend class BatchRetryGate;
        explicit Permit(BatchRetryGate* gate) noexcept : gate_(gate) {}
        BatchRetryGate* gate_ = nullptr;
    };

    [[nodiscard]] Permit acquire() {
        std::unique_lock lock(mu_);
        if (aborted_)
            throw std::runtime_error("batch import aborted: another batch failed");
        if (!degraded_)
            return Permit{};
        ++waiters_;
        cv_.wait(lock, [this] { return aborted_ || !degraded_ || !in_flight_; });
        --waiters_;
        if (aborted_)
            throw std::runtime_error("batch import aborted: another batch failed");
        if (!degraded_)
            return Permit{};
        in_flight_ = true;
        return Permit{this};
    }

    /// 记录可重试失败；返回是否发生 normal → degraded 转换。
    bool on_failure(std::chrono::steady_clock::time_point now) {
        {
            std::lock_guard lock(mu_);
            if (degraded_)
                return false;
            degraded_ = true;
            degraded_since_ = now;
            last_stuck_log_ = now;
        }
        cv_.notify_all();
        return true;
    }

    /// 记录成功提交；返回是否发生 degraded → normal 转换。
    bool on_success() {
        {
            std::lock_guard lock(mu_);
            if (!degraded_)
                return false;
            degraded_ = false;
            degraded_since_ = {};
            last_stuck_log_ = {};
        }
        cv_.notify_all();
        return true;
    }

    /// 其他 worker 遇到不可恢复失败：唤醒所有等待者并拒绝后续 acquire。
    void abort() {
        {
            std::lock_guard lock(mu_);
            aborted_ = true;
        }
        cv_.notify_all();
    }

    [[nodiscard]] bool aborted() const {
        std::lock_guard lock(mu_);
        return aborted_;
    }

    /// 降级状态连续失败达到 interval 且未成功过时返回 true（每 interval 一次）。
    bool shouldLogStuck(std::chrono::steady_clock::time_point now, std::chrono::milliseconds interval) {
        std::lock_guard lock(mu_);
        if (!degraded_ || degraded_since_ == std::chrono::steady_clock::time_point{})
            return false;
        if (now - degraded_since_ < interval || now - last_stuck_log_ < interval)
            return false;
        last_stuck_log_ = now;
        return true;
    }

    [[nodiscard]] bool degraded() const {
        std::lock_guard lock(mu_);
        return degraded_;
    }

    [[nodiscard]] std::size_t waitingCount() const {
        std::lock_guard lock(mu_);
        return waiters_;
    }

private:
    void release() noexcept {
        {
            std::lock_guard lock(mu_);
            in_flight_ = false;
        }
        cv_.notify_all();
    }

    mutable std::mutex mu_;
    std::condition_variable cv_;
    bool aborted_ = false;
    bool degraded_ = false;
    bool in_flight_ = false;
    std::size_t waiters_ = 0;
    std::chrono::steady_clock::time_point degraded_since_{};
    std::chrono::steady_clock::time_point last_stuck_log_{};
};

} // namespace eugraph::loader
