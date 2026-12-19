#include "query/physical_plan/spill/spill_context.hpp"

#include <folly/coro/BlockingWait.h>
#include <folly/executors/CPUThreadPoolExecutor.h>
#include <gtest/gtest.h>

#include <atomic>
#include <cstdlib>
#include <filesystem>
#include <iostream>
#include <memory>
#include <thread>
#include <utility>

#ifdef OBSERVE_SPILL_LOCKS
namespace {

class LockOwnerCheck {
public:
    explicit LockOwnerCheck(const char* operation) : operation_(operation) {
        ++observed;
    }

    ~LockOwnerCheck() {
        const auto current = std::this_thread::get_id();
        if (current != owner_) {
            std::cerr << operation_ << " mutex acquired on " << owner_ << ", about to unlock on " << current
                      << std::endl;
            // Avoid invoking undefined behaviour. The workflow isolates each probe in its own process.
            std::_Exit(42);
        }
    }

    static inline std::atomic<unsigned> observed{0};

private:
    const char* operation_;
    std::thread::id owner_ = std::this_thread::get_id();
};

} // namespace

#include "observed_spill.inc"
#endif

namespace {

using eugraph::IoScheduler;
using eugraph::compute::SpillContext;
using eugraph::compute::SpillFile;
using folly::coro::blockingWait;

class WindowsSpill : public ::testing::Test {
protected:
    IoScheduler io{1};
    std::shared_ptr<SpillContext> ctx =
        std::make_shared<SpillContext>(std::filesystem::temp_directory_path().string(), 1024, &io);
    std::shared_ptr<SpillFile> file = ctx->createFile("probe");
};

#ifndef OBSERVE_SPILL_LOCKS
TEST_F(WindowsSpill, AppendAfterPartialRead) {
    blockingWait(ctx->append(*file, "abc"));
    ASSERT_EQ(blockingWait(ctx->readAt(*file, 0, 1)), "a");
    blockingWait(ctx->append(*file, "d"));
    EXPECT_EQ(blockingWait(ctx->readAt(*file, 0, 4)), "abcd");
    EXPECT_EQ(file->size(), 4u);
    EXPECT_EQ(std::filesystem::file_size(file->path()), file->size());
}
#else
// One executor, two workers. Alternate postings so that an IO round trip can
// resume on a different worker without relying on timing or on a busy machine.
class AlternatingExecutor final : public folly::Executor {
public:
    void add(folly::Func func) override {
        auto& worker = next_.fetch_add(1) % 2 == 0 ? first_ : second_;
        worker.add(std::move(func));
    }

private:
    folly::CPUThreadPoolExecutor first_{1};
    folly::CPUThreadPoolExecutor second_{1};
    std::atomic<unsigned> next_{0};
};

folly::coro::Task<bool> exercise(SpillContext& ctx, SpillFile& file, bool read) {
    const auto before = std::this_thread::get_id();
    if (read) {
        auto result = co_await ctx.readAt(file, 0, 1);
        EXPECT_EQ(result, "x");
    } else {
        co_await ctx.append(file, "x");
    }
    co_return before != std::this_thread::get_id();
}

void checkOwner(SpillContext& ctx, SpillFile& file, bool read) {
    if (read)
        blockingWait(ctx.append(file, "x"));
    AlternatingExecutor compute;
    LockOwnerCheck::observed = 0;
    bool migrated =
        blockingWait(folly::coro::co_withExecutor(folly::getKeepAliveToken(&compute), exercise(ctx, file, read)));
    EXPECT_TRUE(migrated) << "Inconclusive: continuation did not change worker";
    EXPECT_GT(LockOwnerCheck::observed.load(), 0u) << "Inconclusive: update the lock probe for the current source";
}

TEST_F(WindowsSpill, AppendOwner) {
    checkOwner(*ctx, *file, false);
}

TEST_F(WindowsSpill, ReadOwner) {
    checkOwner(*ctx, *file, true);
}
#endif

} // namespace
