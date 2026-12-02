#include "query/optimizer/extraction/slot_resolution.hpp"

#include "query/planner/bound_logical_plan.hpp"

#include <string>
#include <unordered_map>

namespace eugraph {
namespace optimizer {

namespace {

/// Extract the source variable name when a Project item's expression is a
/// bare forward (`WITH n` or `WITH n AS m`). Returns empty string for
/// derived expressions (`n.age + 1`, `count(*)`, etc.).
std::string forwardRefName(const binder::BoundExpression& expr) {
    if (auto* vr = std::get_if<binder::BoundVariableRef>(&expr))
        return vr->name;
    if (auto* cr = std::get_if<binder::BoundColumnRef>(&expr))
        return cr->name;
    return "";
}

/// Look up the slot for a variable name. The caller guarantees the name was
/// registered by the binder, so this never invents an id.
binder::SlotId slotForName(const NameSlotMap& name_to_slot, const std::string& name) {
    if (name.empty())
        return binder::INVALID_SLOT_ID;
    auto it = name_to_slot.find(name);
    return it != name_to_slot.end() ? it->second : binder::INVALID_SLOT_ID;
}

void collectAliasSlotMapOp(const binder::BoundLogicalOperator& op, AliasSlotMap& alias_map,
                           const NameSlotMap& name_to_slot) {
    std::visit(
        [&](const auto& v) {
            using T = std::decay_t<decltype(v)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                if (v) {
                    for (const auto& item : v->items) {
                        // A rename `X AS Y` establishes alias_slot -> source
                        // slot. Both sides are binder-owned now: `item.slot` is
                        // the new binding, the expression carries the source
                        // variable (bind-time slot is scope stable).
                        if (item.slot == binder::INVALID_SLOT_ID)
                            continue; // lowering-appended internal column
                        binder::SlotId src = binder::INVALID_SLOT_ID;
                        if (auto* cref = std::get_if<binder::BoundColumnRef>(&item.expr);
                            cref != nullptr && cref->slot_id != binder::INVALID_SLOT_ID)
                            src = cref->slot_id;
                        else {
                            const std::string src_name = forwardRefName(item.expr);
                            if (!src_name.empty())
                                src = slotForName(name_to_slot, src_name);
                        }
                        if (src == binder::INVALID_SLOT_ID || src == item.slot)
                            continue;
                        alias_map.emplace(item.slot, src);
                    }
                    collectAliasSlotMapOp(v->child, alias_map, name_to_slot);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundPathBuildOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundPathCountOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSkipOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundLimitOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundDistinctOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundRemoveOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>>) {
                if (v)
                    collectAliasSlotMapOp(v->child, alias_map, name_to_slot);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>>) {
                if (v && v->child)
                    collectAliasSlotMapOp(*v->child, alias_map, name_to_slot);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>>) {
                if (v) {
                    collectAliasSlotMapOp(v->child, alias_map, name_to_slot);
                    collectAliasSlotMapOp(v->body, alias_map, name_to_slot);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSemiJoinOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundUnionOp>>) {
                if (v) {
                    collectAliasSlotMapOp(v->left, alias_map, name_to_slot);
                    collectAliasSlotMapOp(v->right, alias_map, name_to_slot);
                }
            }
        },
        op);
}

} // namespace

/// Extract a variable name from an object expression (BoundVariableRef or
/// BoundColumnRef). Also unwraps BoundLabelCast and startNode/endNode
/// function calls. Returns empty string if not extractable.
std::string varNameFromObject(const binder::BoundExpression& obj) {
    if (auto* vref = std::get_if<binder::BoundVariableRef>(&obj))
        return vref->name;
    if (auto* cref = std::get_if<binder::BoundColumnRef>(&obj))
        return cref->name;
    if (auto* lc = std::get_if<std::unique_ptr<binder::BoundLabelCast>>(&obj)) {
        if (*lc)
            return varNameFromObject((*lc)->object);
    }
    if (auto* fc = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&obj)) {
        if (*fc && ((*fc)->func_def && ((*fc)->func_def->name == "startNode" || (*fc)->func_def->name == "endNode")) &&
            !(*fc)->args.empty())
            return varNameFromObject((*fc)->args[0]);
    }
    return "";
}

AliasSlotMap collectAliasSlotMap(const binder::BoundLogicalOperator& root, const NameSlotMap& name_to_slot) {
    AliasSlotMap alias_map;
    collectAliasSlotMapOp(root, alias_map, name_to_slot);
    return alias_map;
}

binder::SlotId getCanonicalSlot(const AliasSlotMap& alias_map, binder::SlotId slot) {
    if (slot == binder::INVALID_SLOT_ID)
        return slot;
    binder::SlotId cur = slot;
    for (size_t hop = 0; hop < 64; ++hop) {
        auto it = alias_map.find(cur);
        if (it == alias_map.end())
            return cur;
        cur = it->second;
        if (cur == slot) // cycle — defensive; should not happen
            return slot;
    }
    return cur;
}

} // namespace optimizer
} // namespace eugraph
