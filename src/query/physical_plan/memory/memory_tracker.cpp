#include "query/physical_plan/memory/memory_tracker.hpp"

#include "common/types/query_error.hpp"

#include <sstream>
#include <utility>

namespace eugraph {
namespace compute {

namespace {

size_t classIndex(MemoryClass kind) noexcept {
    return static_cast<size_t>(kind) < kMemoryClassCount ? static_cast<size_t>(kind) : 0;
}

/// Compare-exchange decrement that clamps at zero instead of wrapping uint64_t
/// if bookkeeping ever drifts. Correct callers always release exactly what they
/// reserved.
void subtractClamped(std::atomic<uint64_t>& counter, uint64_t bytes) noexcept {
    uint64_t current = counter.load(std::memory_order_relaxed);
    while (true) {
        const uint64_t next = current > bytes ? current - bytes : 0;
        if (counter.compare_exchange_weak(current, next, std::memory_order_relaxed))
            return;
    }
}

} // namespace

MemoryTracker::MemoryTracker(std::string label, uint64_t limit_bytes, std::shared_ptr<MemoryTracker> parent)
    : label_(std::move(label)), limit_(limit_bytes), parent_(std::move(parent)) {
    for (auto& counter : class_used_)
        counter.store(0, std::memory_order_relaxed);
}

MemoryTracker::~MemoryTracker() = default;

bool MemoryTracker::tryReserveLocal(uint64_t bytes) noexcept {
    if (bytes == 0)
        return true;
    uint64_t current = used_.load(std::memory_order_relaxed);
    while (true) {
        if (limit_ != 0 && (current > limit_ || bytes > limit_ - current)) {
            limit_hits_.fetch_add(1, std::memory_order_relaxed);
            return false;
        }
        if (used_.compare_exchange_weak(current, current + bytes, std::memory_order_relaxed))
            return true;
    }
}

void MemoryTracker::notePeak(uint64_t current) noexcept {
    uint64_t peak = peak_.load(std::memory_order_relaxed);
    while (current > peak && !peak_.compare_exchange_weak(peak, current, std::memory_order_relaxed)) {
    }
}

void MemoryTracker::releaseLocal(uint64_t bytes, MemoryClass kind) noexcept {
    if (bytes == 0)
        return;
    subtractClamped(used_, bytes);
    subtractClamped(class_used_[classIndex(kind)], bytes);
}

bool MemoryTracker::tryReserve(uint64_t bytes, MemoryClass kind) noexcept {
    if (bytes == 0)
        return true;
    if (!tryReserveLocal(bytes))
        return false;
    if (parent_ && !parent_->tryReserve(bytes, kind)) {
        // tryReserveLocal charged used_ but not class_used_ yet; roll back only
        // the bytes that were actually charged.
        subtractClamped(used_, bytes);
        limit_hits_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    class_used_[classIndex(kind)].fetch_add(bytes, std::memory_order_relaxed);
    notePeak(used_.load(std::memory_order_relaxed));
    return true;
}

void MemoryTracker::reserve(uint64_t bytes, MemoryClass kind) {
    if (!tryReserve(bytes, kind))
        throw QueryException(QueryErrorKind::ExecutionFailed, describeLimitFailure(bytes));
}

void MemoryTracker::release(uint64_t bytes, MemoryClass kind) noexcept {
    if (bytes == 0)
        return;
    releaseLocal(bytes, kind);
    if (parent_)
        parent_->release(bytes, kind);
}

uint64_t MemoryTracker::used() const noexcept {
    return used_.load(std::memory_order_relaxed);
}

uint64_t MemoryTracker::used(MemoryClass kind) const noexcept {
    return class_used_[classIndex(kind)].load(std::memory_order_relaxed);
}

uint64_t MemoryTracker::peak() const noexcept {
    return peak_.load(std::memory_order_relaxed);
}

uint64_t MemoryTracker::limit() const noexcept {
    return limit_;
}

uint64_t MemoryTracker::limitHits() const noexcept {
    return limit_hits_.load(std::memory_order_relaxed);
}

const std::string& MemoryTracker::label() const noexcept {
    return label_;
}

const std::shared_ptr<MemoryTracker>& MemoryTracker::parent() const noexcept {
    return parent_;
}

std::string MemoryTracker::describeLimitFailure(uint64_t requested_bytes) const {
    const MemoryTracker* limiter = nullptr;
    for (const MemoryTracker* tracker = this; tracker != nullptr; tracker = tracker->parent_.get()) {
        if (tracker->limit_ == 0)
            continue;
        const uint64_t used = tracker->used();
        if (used > tracker->limit_ || requested_bytes > tracker->limit_ - used) {
            limiter = tracker;
            break;
        }
    }

    std::ostringstream message;
    message << "MemoryLimitExceeded: " << label_ << " requested " << requested_bytes << " bytes";
    if (limiter != nullptr) {
        message << "; " << limiter->label_ << " memory limit " << limiter->limit_ << " bytes (used "
                << limiter->used() << " bytes)";
    } else {
        message << "; memory budget exhausted";
    }
    return message.str();
}

MemoryReservation::MemoryReservation(MemoryTracker* tracker, uint64_t bytes, MemoryClass kind)
    : tracker_(tracker), bytes_(0), kind_(kind) {
    if (bytes != 0)
        grow(bytes);
}

MemoryReservation::~MemoryReservation() {
    reset();
}

MemoryReservation::MemoryReservation(MemoryReservation&& other) noexcept
    : tracker_(other.tracker_), bytes_(other.bytes_), kind_(other.kind_) {
    other.tracker_ = nullptr;
    other.bytes_ = 0;
}

MemoryReservation& MemoryReservation::operator=(MemoryReservation&& other) noexcept {
    if (this != &other) {
        reset();
        tracker_ = other.tracker_;
        bytes_ = other.bytes_;
        kind_ = other.kind_;
        other.tracker_ = nullptr;
        other.bytes_ = 0;
    }
    return *this;
}

bool MemoryReservation::tryGrow(uint64_t additional_bytes) noexcept {
    if (additional_bytes == 0)
        return true;
    if (tracker_ == nullptr) {
        bytes_ += additional_bytes;
        return true;
    }
    if (!tracker_->tryReserve(additional_bytes, kind_))
        return false;
    bytes_ += additional_bytes;
    return true;
}

void MemoryReservation::grow(uint64_t additional_bytes) {
    if (additional_bytes == 0)
        return;
    if (tracker_ == nullptr) {
        bytes_ += additional_bytes;
        return;
    }
    tracker_->reserve(additional_bytes, kind_);
    bytes_ += additional_bytes;
}

void MemoryReservation::shrink(uint64_t bytes) noexcept {
    const uint64_t amount = bytes < bytes_ ? bytes : bytes_;
    if (amount == 0)
        return;
    if (tracker_ != nullptr)
        tracker_->release(amount, kind_);
    bytes_ -= amount;
}

void MemoryReservation::reset() noexcept {
    if (tracker_ != nullptr && bytes_ != 0)
        tracker_->release(bytes_, kind_);
    bytes_ = 0;
}

uint64_t MemoryReservation::bytes() const noexcept {
    return bytes_;
}

} // namespace compute
} // namespace eugraph
