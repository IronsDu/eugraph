#pragma once
/// 单文件内的批 RPC 流水线。
///
/// 文件之间串行；一个文件由解析线程产出一个 batch，N 个 worker（每条 RPC 连接一个）
/// 并行提交。队列有界，任何 worker 失败都 abort 整个流水线；错误由首个失败者保存。

#include "program/loader/batch_retry_gate.hpp"

#include <condition_variable>
#include <cstddef>
#include <deque>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace eugraph::shell {
class EuGraphRpcClient;
}

namespace eugraph::loader {

template <typename Batch, typename ProcessFn> class BatchPipeline {
public:
    BatchPipeline(const std::vector<shell::EuGraphRpcClient*>& clients, ProcessFn process, BatchRetryGate& gate)
        : clients_(clients), process_(std::move(process)), gate_(gate) {
        workers_ = clients_.size();
        if (workers_ == 0)
            throw std::invalid_argument("BatchPipeline: no RPC clients");
        capacity_ = workers_ * 2;
        threads_.reserve(workers_);
        for (size_t worker = 0; worker < workers_; ++worker)
            threads_.emplace_back([this, worker] { workerLoop(worker); });
    }

    ~BatchPipeline() {
        abort();
    }

    BatchPipeline(const BatchPipeline&) = delete;
    BatchPipeline& operator=(const BatchPipeline&) = delete;

    void submit(Batch batch) {
        {
            std::unique_lock lock(mu_);
            space_cv_.wait(lock, [this] { return stop_ || queue_.size() < capacity_; });
            if (stop_ || gate_.aborted())
                throw std::runtime_error("batch pipeline aborted");
            queue_.push_back(std::move(batch));
        }
        cv_.notify_one();
    }

    void finish() {
        {
            std::lock_guard lock(mu_);
            producer_done_ = true;
        }
        cv_.notify_all();
        joinWorkers();
        if (error_)
            std::rethrow_exception(error_);
    }

    void abort() noexcept {
        {
            std::lock_guard lock(mu_);
            stop_ = true;
        }
        cv_.notify_all();
        space_cv_.notify_all();
        joinWorkers();
    }

    [[nodiscard]] std::exception_ptr error() const {
        std::lock_guard lock(mu_);
        return error_;
    }

private:
    void workerLoop(size_t worker_id) {
        while (true) {
            Batch batch;
            {
                std::unique_lock lock(mu_);
                cv_.wait(lock, [this] { return stop_ || !queue_.empty() || producer_done_; });
                if (stop_)
                    break;
                if (queue_.empty()) {
                    if (producer_done_)
                        break;
                    continue;
                }
                batch = std::move(queue_.front());
                queue_.pop_front();
            }
            space_cv_.notify_one();
            try {
                process_(*clients_[worker_id], batch);
            } catch (...) {
                {
                    std::lock_guard lock(mu_);
                    if (!error_)
                        error_ = std::current_exception();
                    stop_ = true;
                }
                gate_.abort();
                cv_.notify_all();
                space_cv_.notify_all();
                break;
            }
        }
    }

    void joinWorkers() noexcept {
        for (auto& thread : threads_) {
            if (!thread.joinable())
                continue;
            try {
                thread.join();
            } catch (...) {}
        }
    }

    std::vector<shell::EuGraphRpcClient*> clients_;
    ProcessFn process_;
    BatchRetryGate& gate_;
    size_t workers_ = 0;
    size_t capacity_ = 0;
    std::deque<Batch> queue_;
    mutable std::mutex mu_;
    std::condition_variable cv_;
    std::condition_variable space_cv_;
    bool producer_done_ = false;
    bool stop_ = false;
    std::exception_ptr error_;
    std::vector<std::thread> threads_;
};

} // namespace eugraph::loader
