#pragma once

#include "common/types/graph_types.hpp"
#include "query/planner/bound_expression/bound_expression_fwd.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"
#include "query/planner/slot_id.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace eugraph {
namespace binder {

struct BoundSetOp {
    enum class ItemKind {
        SET_PROPERTY,
        SET_PROPERTIES,
        SET_LABELS
    };
    struct SetItem {
        ItemKind kind;
        std::string target_variable;
        /// Binder-assigned SlotId of the target binding. Mutating operators are
        /// the last name-only consumers; the identity is the slot, the name is
        /// presentation. INVALID = legacy/unknown, resolve by name.
        SlotId target_slot = INVALID_SLOT_ID;
        std::string prop_name;
        std::string label;
        std::optional<uint16_t> prop_id;
        std::optional<BoundExpression> value_expr;
        std::optional<LabelId> label_id;
        bool strong_mode = false;
        bool is_add_assign = false;
    };
    std::vector<SetItem> items;
    BoundLogicalOperator child;
};

} // namespace binder
} // namespace eugraph
