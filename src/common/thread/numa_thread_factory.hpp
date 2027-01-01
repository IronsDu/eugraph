#pragma once
/// A folly thread factory that pins each created thread to a NUMA node (round-robin), so that IO
/// threads and CPU threads stay node-local. No-op unless EUGRAPH_NUMA_BIND=1, and a no-op on
/// single-node machines, so default behaviour is unchanged.
///
/// Rationale: keeping a query's storage read and the compute consuming it on the same node means
/// the produced chunk is first-touched and consumed locally (node-local L3, no cross-socket
/// traffic). Node granularity — not core pinning — so the node's cores stay interchangeable for
/// load balancing. See docs/storage/session-cursor-pool-design.md (§3).
///
/// Without libnuma: discovery reads sysfs and binding uses pthread_setaffinity_np
/// (see numa_topology.hpp). The parsing/lookup logic is unit-tested there.
#include "common/thread/numa_topology.hpp"

#include <folly/executors/thread_factory/NamedThreadFactory.h>
#include <folly/system/ThreadName.h>

#include "common/config/env_vars.hpp"
#include <atomic>
#include <cstdlib>
#if defined(__APPLE__)
#include <pthread.h>
#endif

#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

namespace eugraph::common {

/// True when the caller asked for NUMA binding (EUGRAPH_NUMA_BIND=1). Read once.
inline bool numaBindingEnabled() {
    static const bool enabled = [] {
        const char* v = std::getenv(config::kEnvNumaBind);
        return v != nullptr && v[0] == '1';
    }();
    return enabled;
}

class NumaThreadFactory : public folly::NamedThreadFactory {
public:
    explicit NumaThreadFactory(std::string name)
        : folly::NamedThreadFactory(std::move(name)), topology_(NumaTopology::discover()) {}

    std::thread newThread(folly::Func&& func) override {
        const size_t node = next_node_.fetch_add(1, std::memory_order_relaxed);
        return std::thread([this, f = std::move(func), node]() mutable {
            if (topology_.has_value() && topology_->nodeCount() > 0)
                topology_->bindCurrentThreadToNode(node % topology_->nodeCount());
            f();
        });
    }

    /// How many NUMA nodes were discovered (0 = unknown/single node, binding is then skipped).
    size_t nodeCount() const {
        return topology_.has_value() ? topology_->nodeCount() : 0;
    }

private:
    std::optional<NumaTopology> topology_;
    std::atomic<size_t> next_node_{0};
};

#if defined(__APPLE__)
/// macOS has no `pthread_setattr_default_np`, and `std::thread` inherits the
/// 512 KiB default pthread stack — too small for the recursive binder/plan
/// walking that large CREATE/path queries perform (observed as a stack-guard
/// SIGBUS in the TCK). `std::thread` cannot be given a stack size, so create
/// the worker with `pthread_attr_setstacksize` and return a `std::thread` that
/// joins it; the wrapper thread itself is idle.
class LargeStackThreadFactory : public folly::ThreadFactory {
public:
    explicit LargeStackThreadFactory(std::string name) : name_(std::move(name)) {}

    std::thread newThread(folly::Func&& func) override {
        auto start = std::make_unique<Start>(Start{std::move(func), name_});
        pthread_attr_t attr;
        pthread_attr_init(&attr);
        pthread_attr_setstacksize(&attr, kStackSize);
        pthread_t tid{};
        const int rc = pthread_create(&tid, &attr, &LargeStackThreadFactory::run, start.get());
        pthread_attr_destroy(&attr);
        if (rc != 0)
            throw std::system_error(rc, std::generic_category(), "pthread_create");
        start.release();
        return std::thread([tid]() { pthread_join(tid, nullptr); });
    }

    const std::string& getNamePrefix() const override {
        return name_;
    }

private:
    // Match the 32 MiB that the server targets via raiseThreadStackLimit() on
    // glibc. Deep plans recurse through Memo::copyOut/cloneBoundLogicalOperator
    // (TCK CREATE scenarios reach ~1.5k frames); the 512 KiB macOS default is
    // far too small even without sanitizers.
    static constexpr size_t kStackSize = 32 * 1024 * 1024;

    struct Start {
        folly::Func func;
        std::string name;
    };

    static void* run(void* arg) {
        std::unique_ptr<Start> start(static_cast<Start*>(arg));
        if (!start->name.empty())
            pthread_setname_np(start->name.c_str());
        start->func();
        return nullptr;
    }

    std::string name_;
};
#endif

/// Builds the thread factory for an executor: the NUMA-aware one when enabled, else folly's
/// default naming factory (identical behaviour to today). On macOS the factory creates threads
/// with a larger stack (NUMA binding is Linux-only).
inline std::shared_ptr<folly::ThreadFactory> makeThreadFactory(const std::string& name) {
#if defined(__APPLE__)
    return std::make_shared<LargeStackThreadFactory>(name);
#else
    if (numaBindingEnabled())
        return std::make_shared<NumaThreadFactory>(name);
    return std::make_shared<folly::NamedThreadFactory>(name);
#endif
}

} // namespace eugraph::common
