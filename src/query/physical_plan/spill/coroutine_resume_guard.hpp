#pragma once

#include <folly/coro/CurrentExecutor.h>

#include <cstddef>

namespace eugraph {
namespace compute {

/// Spill loops often await per-row coroutines whose work is synchronous. Folly
/// resumes those awaits inline, so a long sweep accumulates resume-stack
/// frames and can overflow an 8 MiB ASan stack. Callers break the chain with
/// `co_await folly::coro::co_reschedule_on_current_executor` when this returns
/// true; the reschedule is skipped on the other iterations to keep the hot path
/// free of per-row suspension.
inline constexpr size_t kResumeStackYieldInterval = 16;

inline bool resumeStackYieldDue(size_t& count) noexcept {
    if (++count < kResumeStackYieldInterval)
        return false;
    count = 0;
    return true;
}

} // namespace compute
} // namespace eugraph
