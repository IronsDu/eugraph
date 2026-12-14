#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

namespace eugraph {
namespace compute {

/// Accounting class for operator-owned working memory. The enum is part of the
/// PROFILE/future-spill bookkeeping; v1 reports the aggregate total.
enum class MemoryClass : uint8_t {
    OperatorState = 0,
    Cache,
    SpillBuffer,
    ResultBuffer,
};

inline constexpr std::size_t kMemoryClassCount = static_cast<std::size_t>(MemoryClass::ResultBuffer) + 1;

/// Hierarchical memory budget.
///
/// A tracker reserves bytes with itself and every ancestor (process -> query ->
/// operator). A reservation fails if any level's hard limit would be exceeded;
/// failed reservations leave every level unchanged. Accounting is explicit: the
/// tracker never intercepts malloc/new and never allocates memory itself.
class MemoryTracker {
public:
    MemoryTracker(std::string label, uint64_t limit_bytes, std::shared_ptr<MemoryTracker> parent = nullptr);
    ~MemoryTracker();

    MemoryTracker(const MemoryTracker&) = delete;
    MemoryTracker& operator=(const MemoryTracker&) = delete;

    /// Reserve bytes at this tracker and all ancestors. Returns false and leaves
    /// all counters unchanged when any hard limit would be exceeded.
    bool tryReserve(uint64_t bytes, MemoryClass kind = MemoryClass::OperatorState) noexcept;
    /// Same as tryReserve but throws QueryException(ExecutionFailed,
    /// "MemoryLimitExceeded: ...") on failure.
    void reserve(uint64_t bytes, MemoryClass kind = MemoryClass::OperatorState);
    void release(uint64_t bytes, MemoryClass kind = MemoryClass::OperatorState) noexcept;

    uint64_t used() const noexcept;
    uint64_t used(MemoryClass kind) const noexcept;
    uint64_t peak() const noexcept;
    uint64_t limit() const noexcept;
    uint64_t limitHits() const noexcept;
    const std::string& label() const noexcept;
    const std::shared_ptr<MemoryTracker>& parent() const noexcept;

    /// Message for a reservation that failed at this level or an ancestor.
    std::string describeLimitFailure(uint64_t requested_bytes) const;

private:
    friend class MemoryReservation;

    bool tryReserveLocal(uint64_t bytes) noexcept;
    void releaseLocal(uint64_t bytes, MemoryClass kind) noexcept;
    void notePeak(uint64_t current) noexcept;

    std::string label_;
    uint64_t limit_ = 0;
    std::shared_ptr<MemoryTracker> parent_;
    std::atomic<uint64_t> used_{0};
    std::atomic<uint64_t> peak_{0};
    std::atomic<uint64_t> limit_hits_{0};
    std::array<std::atomic<uint64_t>, kMemoryClassCount> class_used_;
};

/// RAII accounting handle for operator-owned memory.
///
/// Constructed with a tracker and an optional initial reservation. `grow`
/// reserves additional bytes (throwing on failure); `tryGrow` returns false and
/// leaves the held amount unchanged on failure. A null tracker makes the
/// reservation a no-op (unit tests that build operators without a QueryContext).
class MemoryReservation {
public:
    MemoryReservation() = default;
    MemoryReservation(MemoryTracker* tracker, uint64_t bytes, MemoryClass kind = MemoryClass::OperatorState);
    ~MemoryReservation();

    MemoryReservation(const MemoryReservation&) = delete;
    MemoryReservation& operator=(const MemoryReservation&) = delete;
    MemoryReservation(MemoryReservation&& other) noexcept;
    MemoryReservation& operator=(MemoryReservation&& other) noexcept;

    bool tryGrow(uint64_t additional_bytes) noexcept;
    void grow(uint64_t additional_bytes);
    void shrink(uint64_t bytes) noexcept;
    void reset() noexcept;
    uint64_t bytes() const noexcept;

private:
    MemoryTracker* tracker_ = nullptr;
    uint64_t bytes_ = 0;
    MemoryClass kind_ = MemoryClass::OperatorState;
};

} // namespace compute
} // namespace eugraph
