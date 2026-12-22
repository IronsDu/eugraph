#pragma once

#include "query/optimizer/framework/memo.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_variable_ref.hpp"
#include "query/planner/bound_type.hpp"
#include "query/planner/logical_plan/operator/bound_distinct_op.hpp"
#include "query/planner/logical_plan/operator/bound_expand_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_limit_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_singleton_op.hpp"
#include "query/planner/logical_plan/operator/bound_skip_op.hpp"
#include "query/planner/logical_plan/operator/bound_sort_op.hpp"

#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace eugraph {
namespace optimizer {

/// Output column view used by logical candidate rules. Slot ids are
/// binder-owned; rules only copy them into new GroupExprs and never allocate
/// user slots.
struct SchemaColumn {
    std::string name;
    binder::BoundType type;
    binder::SlotId slot = binder::INVALID_SLOT_ID;
};

inline binder::SlotId uniqueSlotForName(const Memo& memo, const std::string& name) {
    if (name.empty())
        return binder::INVALID_SLOT_ID;
    const auto* semantics = memo.getSlotSemantics();
    if (semantics == nullptr)
        return binder::INVALID_SLOT_ID;
    binder::SlotId found = binder::INVALID_SLOT_ID;
    for (const auto& [slot, sem] : *semantics) {
        if (sem.name != name)
            continue;
        if (found != binder::INVALID_SLOT_ID)
            return binder::INVALID_SLOT_ID;
        found = slot;
    }
    return found;
}

inline int uniqueColumnByName(const std::vector<SchemaColumn>& columns, const std::string& name) {
    if (name.empty())
        return -1;
    int found = -1;
    for (size_t i = 0; i < columns.size(); ++i) {
        if (columns[i].name != name)
            continue;
        if (found >= 0)
            return -1;
        found = static_cast<int>(i);
    }
    return found;
}

inline int uniqueColumnBySlot(const std::vector<SchemaColumn>& columns, binder::SlotId slot) {
    if (slot == binder::INVALID_SLOT_ID)
        return -1;
    int found = -1;
    for (size_t i = 0; i < columns.size(); ++i) {
        if (columns[i].slot != slot)
            continue;
        if (found >= 0)
            return -1;
        found = static_cast<int>(i);
    }
    return found;
}

inline int resolveColumn(const std::vector<SchemaColumn>& columns, const std::string& name, binder::SlotId slot,
                         uint32_t column_index) {
    int found = uniqueColumnBySlot(columns, slot);
    if (found >= 0)
        return found;
    found = uniqueColumnByName(columns, name);
    if (found >= 0)
        return found;
    if (column_index < columns.size())
        return static_cast<int>(column_index);
    return -1;
}

inline bool deriveOutputSchema(Memo& memo, GroupId gid, std::vector<SchemaColumn>& out,
                               std::unordered_set<GroupId>& visiting);

inline bool deriveProjectSchema(Memo& memo, const binder::BoundProjectOp& project, GroupId child_gid,
                                std::vector<SchemaColumn>& out, std::unordered_set<GroupId>& visiting) {
    std::vector<SchemaColumn> child;
    if (!deriveOutputSchema(memo, child_gid, child, visiting))
        return false;
    std::vector<SchemaColumn> result;
    result.reserve(project.items.size());
    for (const auto& item : project.items) {
        if (item.alias.empty())
            return false;
        SchemaColumn column;
        column.name = item.alias;
        column.slot = item.slot != binder::INVALID_SLOT_ID ? item.slot : uniqueSlotForName(memo, item.alias);
        if (column.slot == binder::INVALID_SLOT_ID)
            return false;
        if (const auto* ref = std::get_if<binder::BoundColumnRef>(&item.expr)) {
            const int index = resolveColumn(child, ref->name, ref->slot_id, ref->column_index);
            if (index < 0)
                return false;
            column.type = child[static_cast<size_t>(index)].type;
        } else if (const auto* var = std::get_if<binder::BoundVariableRef>(&item.expr)) {
            const int index = uniqueColumnByName(child, var->name);
            if (index < 0)
                return false;
            column.type = child[static_cast<size_t>(index)].type;
        } else {
            const auto kind = item.result_type.kind;
            if (binder::isSemanticGraphKind(kind) || binder::isTopologyKind(kind))
                return false;
            column.type = item.result_type;
        }
        result.push_back(std::move(column));
    }
    out = std::move(result);
    return true;
}

inline bool deriveScanSchema(const Memo& memo, const std::string& variable, binder::SlotId slot,
                             std::vector<SchemaColumn>& out) {
    out.clear();
    if (variable.empty())
        return true;
    binder::SlotId resolved = slot != binder::INVALID_SLOT_ID ? slot : uniqueSlotForName(memo, variable);
    if (resolved == binder::INVALID_SLOT_ID)
        return false;
    out.push_back(SchemaColumn{variable, binder::BoundType::VertexRef(), resolved});
    return true;
}

/// Append the edge/destination columns an Expand introduces to `child`.
inline bool applyExpandSchema(const Memo& memo, const binder::BoundExpandOp& expand,
                              const std::vector<SchemaColumn>& child, std::vector<SchemaColumn>& out) {
    const auto childHas = [&](const std::string& name) {
        return !name.empty() && uniqueColumnByName(child, name) >= 0;
    };
    out = child;
    if (!expand.edge_variable.empty() && !childHas(expand.edge_variable)) {
        binder::SlotId slot = expand.edge_slot_id != binder::INVALID_SLOT_ID
                                  ? expand.edge_slot_id
                                  : uniqueSlotForName(memo, expand.edge_variable);
        if (slot == binder::INVALID_SLOT_ID)
            return false;
        out.push_back(SchemaColumn{expand.edge_variable, binder::BoundType::EdgeKey(), slot});
    }
    if (!expand.dst_variable.empty() && !childHas(expand.dst_variable)) {
        binder::SlotId slot = expand.dst_slot_id != binder::INVALID_SLOT_ID
                                  ? expand.dst_slot_id
                                  : uniqueSlotForName(memo, expand.dst_variable);
        if (slot == binder::INVALID_SLOT_ID)
            return false;
        out.push_back(SchemaColumn{expand.dst_variable, binder::BoundType::VertexRef(), slot});
    }
    return true;
}

inline bool deriveExpandSchema(Memo& memo, const binder::BoundExpandOp& expand, GroupId child_gid,
                               std::vector<SchemaColumn>& out, std::unordered_set<GroupId>& visiting) {
    std::vector<SchemaColumn> child;
    if (!deriveOutputSchema(memo, child_gid, child, visiting))
        return false;
    return applyExpandSchema(memo, expand, child, out);
}

inline bool derivePassThroughSchema(Memo& memo, GroupId child_gid, std::vector<SchemaColumn>& out,
                                    std::unordered_set<GroupId>& visiting) {
    return deriveOutputSchema(memo, child_gid, out, visiting);
}

inline bool deriveOutputSchema(Memo& memo, GroupId gid, std::vector<SchemaColumn>& out,
                               std::unordered_set<GroupId>& visiting) {
    if (!visiting.insert(gid).second)
        return false;
    struct VisitGuard {
        std::unordered_set<GroupId>& set;
        GroupId id;
        ~VisitGuard() {
            set.erase(id);
        }
    } guard{visiting, gid};

    Group& group = memo.getGroup(gid);
    if (group.logical_exprs.empty())
        return false;
    GroupExpr& expr = memo.getExpr(group.logical_exprs.front());

    if (const auto* scan = std::get_if<binder::BoundLabelScanOp>(&expr.op))
        return deriveScanSchema(memo, scan->variable, scan->slot_id, out);
    if (const auto* scan = std::get_if<binder::BoundScanOp>(&expr.op))
        return deriveScanSchema(memo, scan->variable, scan->slot_id, out);
    if (const auto* singleton = std::get_if<binder::BoundSingletonOp>(&expr.op)) {
        (void)singleton;
        out.clear();
        return true;
    }

    if (const auto* expand = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(&expr.op)) {
        if (!expand || !*expand || expr.child_groups.size() != 1)
            return false;
        return deriveExpandSchema(memo, **expand, expr.child_groups.front(), out, visiting);
    }
    if (const auto* project = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&expr.op)) {
        if (!project || !*project || expr.child_groups.size() != 1)
            return false;
        return deriveProjectSchema(memo, **project, expr.child_groups.front(), out, visiting);
    }
    if (const auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&expr.op)) {
        if (!filter || !*filter || expr.child_groups.size() != 1)
            return false;
        return derivePassThroughSchema(memo, expr.child_groups.front(), out, visiting);
    }
    if (const auto* distinct = std::get_if<std::unique_ptr<binder::BoundDistinctOp>>(&expr.op)) {
        if (!distinct || !*distinct || expr.child_groups.size() != 1)
            return false;
        return derivePassThroughSchema(memo, expr.child_groups.front(), out, visiting);
    }
    if (const auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&expr.op)) {
        if (!sort || !*sort || expr.child_groups.size() != 1)
            return false;
        return derivePassThroughSchema(memo, expr.child_groups.front(), out, visiting);
    }
    if (const auto* limit = std::get_if<std::unique_ptr<binder::BoundLimitOp>>(&expr.op)) {
        if (!limit || !*limit || expr.child_groups.size() != 1)
            return false;
        return derivePassThroughSchema(memo, expr.child_groups.front(), out, visiting);
    }
    if (const auto* skip = std::get_if<std::unique_ptr<binder::BoundSkipOp>>(&expr.op)) {
        if (!skip || !*skip || expr.child_groups.size() != 1)
            return false;
        return derivePassThroughSchema(memo, expr.child_groups.front(), out, visiting);
    }
    return false;
}

} // namespace optimizer
} // namespace eugraph
