#include "query/physical_plan/spill/spill_memory_manager.hpp"

#include "query/physical_plan/memory/memory_tracker.hpp"

#include <algorithm>
#include <utility>

namespace eugraph {
namespace compute {

SpillMemoryState::SpillMemoryState(std::shared_ptr<SpillMemoryManager> manager) : manager_(std::move(manager)) {}

SpillMemoryState::~SpillMemoryState() {
    if (manager_)
        manager_->removeState(this);
}

void SpillMemoryState::setRequested(uint64_t bytes) {
    requested_ = bytes;
    if (manager_)
        manager_->rebalance();
}

void SpillMemoryState::setActual(uint64_t bytes) noexcept {
    if (bytes == actual_)
        return;
    if (manager_) {
        if (bytes > actual_)
            manager_->sum_actual_ += bytes - actual_;
        else
            manager_->sum_actual_ -= actual_ - bytes;
    }
    actual_ = bytes;
}

std::shared_ptr<SpillMemoryManager> SpillMemoryManager::create(MemoryTracker* query_tracker) {
    return std::shared_ptr<SpillMemoryManager>(new SpillMemoryManager(query_tracker));
}

SpillMemoryManager::SpillMemoryManager(MemoryTracker* query_tracker) : query_tracker_(query_tracker) {}

SpillMemoryManager::~SpillMemoryManager() = default;

std::unique_ptr<SpillMemoryState> SpillMemoryManager::createState() {
    auto state = std::unique_ptr<SpillMemoryState>(new SpillMemoryState(shared_from_this()));
    states_.push_back(state.get());
    scratch_.reserve(states_.size());
    rebalance();
    return state;
}

void SpillMemoryManager::removeState(SpillMemoryState* state) noexcept {
    states_.erase(std::remove(states_.begin(), states_.end(), state), states_.end());
    sum_actual_ -= std::min(sum_actual_, state->actual_);
}

uint64_t SpillMemoryManager::computeCapacity() const {
    uint64_t capacity = std::numeric_limits<uint64_t>::max();
    for (const MemoryTracker* tracker = query_tracker_; tracker != nullptr; tracker = tracker->parent().get()) {
        const uint64_t limit = tracker->limit();
        if (limit == 0)
            continue;
        const uint64_t used = tracker->used();
        const uint64_t other_used = used > sum_actual_ ? used - sum_actual_ : 0;
        const uint64_t level_capacity = limit > other_used ? limit - other_used : 0;
        capacity = std::min(capacity, level_capacity);
    }
    return capacity;
}

void SpillMemoryManager::rebalance() {
    if (states_.empty())
        return;
    const uint64_t capacity = computeCapacity();

    uint64_t total_requested = 0;
    bool overflow = false;
    for (const auto* state : states_) {
        if (state->requested_ > std::numeric_limits<uint64_t>::max() - total_requested) {
            overflow = true;
            break;
        }
        total_requested += state->requested_;
    }
    if (!overflow && total_requested <= capacity) {
        for (auto* state : states_)
            state->granted_ = state->requested_;
        return;
    }

    scratch_.clear();
    for (auto* state : states_) {
        state->granted_ = 0;
        if (state->requested_ > 0)
            scratch_.push_back(state);
    }
    std::sort(scratch_.begin(), scratch_.end(),
              [](const SpillMemoryState* a, const SpillMemoryState* b) { return a->requested_ < b->requested_; });

    uint64_t remaining = capacity;
    size_t i = 0;
    while (i < scratch_.size()) {
        const size_t pending = scratch_.size() - i;
        const uint64_t share = remaining / pending;
        if (scratch_[i]->requested_ > share)
            break;
        scratch_[i]->granted_ = scratch_[i]->requested_;
        remaining -= scratch_[i]->requested_;
        ++i;
    }
    if (i < scratch_.size()) {
        const size_t pending = scratch_.size() - i;
        const uint64_t share = remaining / pending;
        uint64_t extra = remaining % pending;
        for (; i < scratch_.size(); ++i) {
            scratch_[i]->granted_ = share + (extra > 0 ? 1 : 0);
            if (extra > 0)
                --extra;
        }
    }
}

} // namespace compute
} // namespace eugraph
