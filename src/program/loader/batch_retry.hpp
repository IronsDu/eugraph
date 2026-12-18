#pragma once
/// Loader 侧批量导入重试策略。
///
/// 服务端只做单次尝试并返回声明的 Thrift `BatchInsertError`；这里只在
/// `retryable=true`（服务端确认事务未提交）时重试。RPC 超时、连接断开、
/// generic 异常直接向上传播，绝不自动重放（结果未知，重放可能重复写边）。

#include "program/loader/batch_retry_gate.hpp"
#include "program/loader/loader_progress.hpp"
#include "service/thrift/gen-cpp2/eugraph_types.h"

#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <thread>

namespace eugraph::loader {

inline constexpr std::chrono::milliseconds kBatchRetryWait{500};
inline constexpr std::chrono::milliseconds kBatchStuckLogInterval{5 * 60 * 1000};
inline constexpr uint64_t kBatchRetryLogEvery = 10;

inline std::string describeBatchInsertError(const thrift_service::BatchInsertError& e) {
    return "error_class=" + *e.error_class() + ", wt_error=" + std::to_string(*e.wt_error()) +
           ", message=" + *e.message();
}

template <typename Rpc>
auto runBatchRpcWithRetry(BatchRetryGate& gate, const std::string& operation, Rpc&& rpc,
                          ProgressReporter* progress = nullptr) -> decltype(rpc()) {
    auto log_warn = [progress](const std::string& message) {
        if (progress != nullptr)
            progress->warn(message);
        else
            spdlog::warn("{}", message);
    };
    auto log_error = [progress](const std::string& message) {
        if (progress != nullptr)
            progress->error(message);
        else
            spdlog::error("{}", message);
    };
    uint64_t attempt = 0;
    for (;;) {
        ++attempt;
        auto permit = gate.acquire();
        try {
            auto response = rpc();
            gate.on_success();
            return response;
        } catch (const thrift_service::BatchInsertError& e) {
            const std::string detail = describeBatchInsertError(e);
            if (!*e.retryable()) {
                throw std::runtime_error(operation + " failed: " + detail);
            }
            const auto now = std::chrono::steady_clock::now();
            const bool became_degraded = gate.on_failure(now);
            if (became_degraded) {
                log_warn("[loader] " + operation +
                         " failed with retryable storage error; degrading batch-import concurrency to 1: " + detail);
            } else if (attempt == 1 || attempt % kBatchRetryLogEvery == 0) {
                log_warn("[loader] " + operation + " retryable failure (attempt " + std::to_string(attempt) +
                         "); retrying in " + std::to_string(kBatchRetryWait.count()) + "ms: " + detail);
            }
            if (gate.shouldLogStuck(now, kBatchStuckLogInterval)) {
                log_error("[loader] " + operation +
                          " still failing after repeated retries in single-concurrency mode (attempt " +
                          std::to_string(attempt) + "): " + detail);
            }
            permit.reset();
            std::this_thread::sleep_for(kBatchRetryWait);
        }
    }
}

} // namespace eugraph::loader
