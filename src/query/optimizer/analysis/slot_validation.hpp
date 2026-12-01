#pragma once

#include "query/planner/bound_logical_plan.hpp"
#include "query/planner/slot_id.hpp"

#include <string>
#include <unordered_map>
#include <vector>

namespace eugraph {
namespace optimizer {

/// Result of the user-slot audit (P1.1 acceptance mechanism).
///
/// Every user SlotId is supposed to exist before planning: the binder assigns
/// it, and every layer after that only reads it. This audit proves the claim on
/// a concrete plan instead of trusting convention:
///   - every Project output binding carries a SlotId,
///   - every user slot referenced by the plan was registered by the binder.
struct SlotAudit {
    /// Project items whose `slot` is unset (binder did not assign an identity).
    std::vector<std::string> missing_project_slots;
    /// User slots referenced by the plan that were never handed out before
    /// planning finished (i.e. invented by a later layer).
    std::vector<binder::SlotId> post_binding_user_slots;

    bool ok() const {
        return missing_project_slots.empty() && post_binding_user_slots.empty();
    }
    std::string describe() const;
};

/// Read-only audit of the user-slot invariant over a bound plan.
///
/// `user_slot_high_water` is the binder's allocator value when binding finished
/// (`SlotAllocator::current()`). Every legitimate user SlotId is <= it, including
/// slots from nested scopes that never reach the final symbol table (pattern
/// comprehension sub-plans, reduce/list-comprehension scopes). A user slot above
/// the mark can only have been invented after binding — the violation.
/// Pass INVALID_SLOT_ID to skip that check (callers that do not track it).
SlotAudit auditUserSlots(const binder::BoundLogicalOperator& root, binder::SlotId user_slot_high_water);

} // namespace optimizer
} // namespace eugraph
