#pragma once

#include "query/evaluator/columnar_kernels.hpp"

#include <cstdint>
#include <string>
#include <utility>
#include <variant>

namespace eugraph {
namespace compute {

/// Runtime state shared by one `TopN -> ... -> producer` pair decided by
/// `optimizer::analyzeTopNBoundaryPushdown`.
///
/// The TopN publishes the current k-th best first sort-key value after it has
/// retained `capacity` rows; the producer drops rows whose first key is
/// *strictly worse* than that value. Equal keys are always kept (the remaining
/// sort keys may still change the ranking), so pruning cannot lose a row that
/// belongs to the final Top-N.
///
/// Execution is one coroutine chain per query: the TopN updates the value only
/// between child chunks (the producer is suspended), so plain fields are safe.
/// If per-query parallelism is introduced this needs a lock/atomic re-review.
class TopNBoundaryState {
public:
    TopNBoundaryState(bool ascending, std::string label) : ascending_(ascending), label_(std::move(label)) {}

    /// Publish the k-th best first key. `monostate` (NULL) disables pruning:
    /// comparisons against a NULL boundary are not used for pruning.
    void setBoundary(const Value& key) {
        if (std::holds_alternative<std::monostate>(key)) {
            valid_ = false;
            return;
        }
        boundary_ = key;
        valid_ = true;
        ++updates_;
    }

    /// True when `property` is strictly worse than the current boundary under
    /// the sort direction, i.e. it can never enter the Top-N. NULL values, an
    /// invalid boundary, and a guard-disabled state never prune.
    ///
    /// Also runs the low-rejection guard: a boundary that rejects < 1% of the
    /// rows it has seen (after a warm-up) is not worth a comparison per row;
    /// disable pruning (results are unaffected) and record it for PROFILE.
    bool observe(const Value& property) {
        if (!valid_ || guard_disabled_ || std::holds_alternative<std::monostate>(property))
            return false;
        ++seen_;
        const int cmp = cypherCompareValues(property, boundary_);
        const bool reject = ascending_ ? cmp > 0 : cmp < 0;
        if (reject)
            ++rejected_;
        if (seen_ >= kGuardMinSeen && rejected_ * 100 < seen_ * kGuardMaxRejectedPercent)
            guard_disabled_ = true;
        return reject;
    }

    bool valid() const {
        return valid_;
    }

    bool ascending() const {
        return ascending_;
    }

    const Value& boundary() const {
        return boundary_;
    }

    const std::string& label() const {
        return label_;
    }

    bool guardDisabled() const {
        return guard_disabled_;
    }

    uint64_t updates() const {
        return updates_;
    }

    uint64_t seenRows() const {
        return seen_;
    }

    uint64_t rejectedRows() const {
        return rejected_;
    }

private:
    static constexpr uint64_t kGuardMinSeen = 4096;
    static constexpr uint64_t kGuardMaxRejectedPercent = 1;

    bool ascending_ = false;
    std::string label_;
    bool valid_ = false;
    bool guard_disabled_ = false;
    Value boundary_;
    uint64_t updates_ = 0;
    uint64_t seen_ = 0;
    uint64_t rejected_ = 0;
};

} // namespace compute
} // namespace eugraph
