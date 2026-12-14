#pragma once

#include <cstdint>
#include <limits>
#include <memory>
#include <vector>

namespace eugraph {
namespace compute {

class MemoryTracker;
class SpillMemoryManager;

/// One spillable operator's requested/granted spill reservation.
///
/// `requested` is the memory the state would like to keep resident; `granted` is
/// the fair-share cap assigned by its manager. `actual` must mirror the bytes
/// already charged to the statement MemoryTracker (the manager uses it to avoid
/// double-counting those bytes when computing the available budget).
class SpillMemoryState {
public:
    ~SpillMemoryState();

    SpillMemoryState(const SpillMemoryState&) = delete;
    SpillMemoryState& operator=(const SpillMemoryState&) = delete;

    void setRequested(uint64_t bytes);
    void setActual(uint64_t bytes) noexcept;

    uint64_t requested() const noexcept {
        return requested_;
    }
    uint64_t granted() const noexcept {
        return granted_;
    }
    uint64_t actual() const noexcept {
        return actual_;
    }

private:
    friend class SpillMemoryManager;
    explicit SpillMemoryState(std::shared_ptr<SpillMemoryManager> manager);

    std::shared_ptr<SpillMemoryManager> manager_;
    uint64_t requested_ = 0;
    uint64_t granted_ = 0;
    uint64_t actual_ = 0;
};

/// Per-statement fair-share allocator for spillable operators.
///
/// The manager only assigns caps; actual bytes are still reserved through the
/// statement/process MemoryTracker. Available capacity is computed from every
/// ancestor tracker as `limit - (used - sum(actual of this manager's states))`,
/// so bytes owned by other operators/queries reduce the grant pool without the
/// spill states being counted twice.
class SpillMemoryManager : public std::enable_shared_from_this<SpillMemoryManager> {
public:
    static std::shared_ptr<SpillMemoryManager> create(MemoryTracker* query_tracker);
    ~SpillMemoryManager();

    SpillMemoryManager(const SpillMemoryManager&) = delete;
    SpillMemoryManager& operator=(const SpillMemoryManager&) = delete;

    std::unique_ptr<SpillMemoryState> createState();

private:
    friend class SpillMemoryState;
    explicit SpillMemoryManager(MemoryTracker* query_tracker);

    void removeState(SpillMemoryState* state) noexcept;
    void rebalance();
    uint64_t computeCapacity() const;

    MemoryTracker* query_tracker_ = nullptr;
    std::vector<SpillMemoryState*> states_;
    std::vector<SpillMemoryState*> scratch_;
    uint64_t sum_actual_ = 0;
};

} // namespace compute
} // namespace eugraph
