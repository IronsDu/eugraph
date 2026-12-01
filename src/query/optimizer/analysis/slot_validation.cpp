#include "query/optimizer/analysis/slot_validation.hpp"

#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/optimizer/analysis/slot_refs.hpp"

#include <functional>
#include <unordered_set>

namespace eugraph {
namespace optimizer {

std::string SlotAudit::describe() const {
    std::string out;
    if (!missing_project_slots.empty()) {
        out += "Project items without a binder slot:";
        for (const auto& name : missing_project_slots) {
            out += " ";
            out += name.empty() ? "<anon>" : name;
        }
    }
    if (!post_binding_user_slots.empty()) {
        if (!out.empty())
            out += "; ";
        out += "user slots allocated after binding finished:";
        for (binder::SlotId slot : post_binding_user_slots)
            out += " " + std::to_string(slot);
    }
    return out;
}

SlotAudit auditUserSlots(const binder::BoundLogicalOperator& root, binder::SlotId user_slot_high_water) {
    SlotAudit audit;

    // Project output identities: assigned by the binder, must all be present.
    std::function<void(const binder::BoundLogicalOperator&)> walk = [&](const binder::BoundLogicalOperator& op) {
        if (const auto* project = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&op); project && *project) {
            for (const auto& item : (*project)->items) {
                if (item.slot == binder::INVALID_SLOT_ID)
                    audit.missing_project_slots.push_back(item.alias);
            }
        }
        forEachLogicalChild(op, [&](const binder::BoundLogicalOperator& child) { walk(child); });
    };
    walk(root);

    if (user_slot_high_water == binder::INVALID_SLOT_ID)
        return audit;

    // No layer after binding may hand out a user SlotId: everything the plan
    // reads must sit at or below the binder's high-water mark.
    std::unordered_set<binder::SlotId> referenced;
    bool has_write = false;
    collectOpSlots(root, referenced, has_write);
    for (binder::SlotId slot : referenced) {
        if (!binder::isUserSlot(slot))
            continue; // internal PE columns are a lowering concern
        if (slot > user_slot_high_water)
            audit.post_binding_user_slots.push_back(slot);
    }
    return audit;
}

} // namespace optimizer
} // namespace eugraph
