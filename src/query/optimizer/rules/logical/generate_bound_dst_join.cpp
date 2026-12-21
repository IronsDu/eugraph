#include "query/optimizer/rules/logical/generate_bound_dst_join.hpp"

#include "common/config/env_vars.hpp"
#include "query/catalog/catalog.hpp"
#include "query/optimizer/framework/log_prop.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/planner/bound_expression/bound_binary_op.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_variable_ref.hpp"
#include "query/planner/bound_type.hpp"
#include "query/planner/logical_plan/operator/bound_binary_join_op.hpp"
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
#include "query/planner/logical_plan/operator/join_type.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace eugraph {
namespace optimizer {
namespace {

struct SchemaColumn {
    std::string name;
    binder::BoundType type;
    binder::SlotId slot = binder::INVALID_SLOT_ID;
};

struct TempNames {
    std::string src;
    std::string dst;
    std::string edge;
    binder::SlotId src_slot = binder::INVALID_SLOT_ID;
    binder::SlotId dst_slot = binder::INVALID_SLOT_ID;
    binder::SlotId edge_slot = binder::INVALID_SLOT_ID;
};

binder::SlotId uniqueSlotForName(const Memo& memo, const std::string& name) {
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

int uniqueColumnByName(const std::vector<SchemaColumn>& columns, const std::string& name) {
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

int uniqueColumnBySlot(const std::vector<SchemaColumn>& columns, binder::SlotId slot) {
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

int resolveColumn(const std::vector<SchemaColumn>& columns, const std::string& name, binder::SlotId slot,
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

bool deriveOutputSchema(Memo& memo, GroupId gid, std::vector<SchemaColumn>& out, std::unordered_set<GroupId>& visiting);

bool deriveProjectSchema(Memo& memo, const binder::BoundProjectOp& project, GroupId child_gid,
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

bool deriveScanSchema(const Memo& memo, const std::string& variable, binder::SlotId slot,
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

bool deriveExpandSchema(Memo& memo, const binder::BoundExpandOp& expand, GroupId child_gid,
                        std::vector<SchemaColumn>& out, std::unordered_set<GroupId>& visiting) {
    std::vector<SchemaColumn> child;
    if (!deriveOutputSchema(memo, child_gid, child, visiting))
        return false;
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

bool derivePassThroughSchema(Memo& memo, GroupId child_gid, std::vector<SchemaColumn>& out,
                             std::unordered_set<GroupId>& visiting) {
    return deriveOutputSchema(memo, child_gid, out, visiting);
}

bool deriveOutputSchema(Memo& memo, GroupId gid, std::vector<SchemaColumn>& out,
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

bool normalizeLabels(std::vector<LabelId> labels, std::vector<LabelId>& out) {
    for (LabelId label : labels) {
        if (label == INVALID_LABEL_ID)
            return false;
    }
    std::sort(labels.begin(), labels.end());
    labels.erase(std::unique(labels.begin(), labels.end()), labels.end());
    out = std::move(labels);
    return true;
}

std::vector<LabelId> labelsForVariable(const LogProp& lp, const std::string& variable) {
    std::vector<LabelId> labels;
    for (const auto& column : lp.columns) {
        if (column.variable != variable)
            continue;
        for (LabelId label : column.label_ids) {
            if (label != INVALID_LABEL_ID)
                labels.push_back(label);
        }
    }
    std::sort(labels.begin(), labels.end());
    labels.erase(std::unique(labels.begin(), labels.end()), labels.end());
    return labels;
}

bool allocateTemps(const Memo& memo, GroupId group_id, const std::vector<SchemaColumn>& left,
                   const std::vector<binder::SlotId>& reserved, TempNames& temps) {
    const auto* semantics = memo.getSlotSemantics();
    const auto slotUsed = [&](binder::SlotId slot) {
        if (slot == binder::INVALID_SLOT_ID)
            return true;
        if (semantics != nullptr && semantics->find(slot) != semantics->end())
            return true;
        if (uniqueColumnBySlot(left, slot) >= 0)
            return true;
        return std::find(reserved.begin(), reserved.end(), slot) != reserved.end();
    };
    // Keep helper slots disjoint from user slots (all < 0x80000000), from the
    // fixed slots used by other optimizer rules, and from helper joins created
    // for other bound-dst groups in the same query. The block is derived from
    // the root group id so two helper joins can be reordered together safely.
    constexpr uint64_t kTempBase = 0xFFFF1000ULL;
    const uint64_t base64 = kTempBase + static_cast<uint64_t>(group_id) * 8ULL;
    if (base64 + 7ULL > static_cast<uint64_t>(std::numeric_limits<binder::SlotId>::max()))
        return false;
    const uint64_t block_end = base64 + 8ULL;
    uint64_t cursor = base64;
    auto nextSlot = [&]() -> binder::SlotId {
        while (cursor < block_end && slotUsed(static_cast<binder::SlotId>(cursor)))
            ++cursor;
        if (cursor >= block_end)
            return binder::INVALID_SLOT_ID;
        return static_cast<binder::SlotId>(cursor++);
    };
    temps.src_slot = nextSlot();
    temps.dst_slot = nextSlot();
    temps.edge_slot = nextSlot();
    if (temps.src_slot == binder::INVALID_SLOT_ID || temps.dst_slot == binder::INVALID_SLOT_ID ||
        temps.edge_slot == binder::INVALID_SLOT_ID)
        return false;

    const auto nameUsed = [&](const std::string& name) {
        if (uniqueColumnByName(left, name) >= 0)
            return true;
        if (semantics == nullptr)
            return false;
        for (const auto& [_, sem] : *semantics)
            if (sem.name == name)
                return true;
        return false;
    };
    auto uniqueName = [&](const std::string& base, binder::SlotId slot) {
        std::string name = base + std::to_string(slot);
        while (nameUsed(name))
            name += "_";
        return name;
    };
    temps.src = uniqueName("__bdj_src_", temps.src_slot);
    temps.dst = uniqueName("__bdj_dst_", temps.dst_slot);
    temps.edge = uniqueName("__bdj_edge_", temps.edge_slot);
    return true;
}

binder::BoundProjectOp::ProjectItem projectItem(binder::BoundExpression expr, std::string alias, binder::BoundType type,
                                                binder::SlotId slot) {
    binder::BoundProjectOp::ProjectItem item;
    item.expr = std::move(expr);
    item.alias = std::move(alias);
    item.result_type = std::move(type);
    item.slot = slot;
    return item;
}

binder::BoundExpression equality(binder::BoundColumnRef left, binder::BoundColumnRef right) {
    binder::BoundBinaryOp op;
    op.op = cypher::BinaryOperator::EQ;
    op.left = binder::BoundExpression(std::move(left));
    op.right = binder::BoundExpression(std::move(right));
    op.result_type = binder::BoundType::Bool();
    return binder::BoundExpression(std::make_unique<binder::BoundBinaryOp>(std::move(op)));
}

GroupId makeGroup(Memo& memo, binder::BoundLogicalOperator op, std::vector<GroupId> children) {
    GroupExpr* expr = memo.createGroupWithExpr(std::move(op), std::move(children));
    return expr != nullptr ? expr->group_id : INVALID_GROUP_ID;
}

cypher::RelationshipDirection reverseDirection(cypher::RelationshipDirection direction) {
    switch (direction) {
    case cypher::RelationshipDirection::LEFT_TO_RIGHT:
        return cypher::RelationshipDirection::RIGHT_TO_LEFT;
    case cypher::RelationshipDirection::RIGHT_TO_LEFT:
        return cypher::RelationshipDirection::LEFT_TO_RIGHT;
    case cypher::RelationshipDirection::UNDIRECTED:
        return cypher::RelationshipDirection::UNDIRECTED;
    }
    return cypher::RelationshipDirection::UNDIRECTED;
}

} // namespace

PatternNode GenerateBoundDstJoinRule::pattern() const {
    return {OptNodeType::Expand, {{}}};
}

std::vector<std::unique_ptr<GroupExpr>> GenerateBoundDstJoinRule::substitute(GroupExpr& expr, Memo& memo) const {
    if (std::getenv(config::kEnvBoundDstJoinOff) != nullptr || !memo.commuteSafe())
        return {};
    const catalog::Catalog* catalog = memo.getCatalog();
    if (catalog == nullptr || expr.child_groups.size() != 1)
        return {};
    const auto* expand_ptr = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(&expr.op);
    if (expand_ptr == nullptr || !*expand_ptr)
        return {};
    const binder::BoundExpandOp& expand = **expand_ptr;
    if (expand.src_variable.empty() || expand.dst_variable.empty() || expand.all_edge_labels ||
        expand.edge_label_ids.empty() || expand.direction == cypher::RelationshipDirection::UNDIRECTED)
        return {};

    std::vector<SchemaColumn> left;
    std::unordered_set<GroupId> visiting;
    const GroupId child_gid = expr.child_groups.front();
    if (!deriveOutputSchema(memo, child_gid, left, visiting) || left.empty())
        return {};
    const int src_index = resolveColumn(left, expand.src_variable, expand.src_slot_id, expand.src_column_index);
    const int dst_index = resolveColumn(left, expand.dst_variable, expand.dst_slot_id, expand.dst_column_index);
    if (src_index < 0 || dst_index < 0)
        return {};
    if (!expand.edge_variable.empty() &&
        (uniqueColumnByName(left, expand.edge_variable) >= 0 || uniqueColumnBySlot(left, expand.edge_slot_id) >= 0))
        return {};
    if (!expand.edge_variable.empty() && expand.edge_slot_id == binder::INVALID_SLOT_ID)
        return {};
    for (const auto& column : left) {
        if (column.name.empty() || column.slot == binder::INVALID_SLOT_ID)
            return {};
    }

    const LogProp& child_lp = memo.getGroup(child_gid).getLogProp(memo, catalog);
    std::vector<LabelId> src_labels = labelsForVariable(child_lp, expand.src_variable);
    std::vector<LabelId> left_dst_labels = labelsForVariable(child_lp, expand.dst_variable);
    std::vector<LabelId> pattern_dst_labels;
    if (!normalizeLabels(expand.dst_label_ids, pattern_dst_labels))
        return {};

    std::vector<LabelId> dst_scan_labels;
    if (!pattern_dst_labels.empty())
        dst_scan_labels = pattern_dst_labels;
    else if (!normalizeLabels(left_dst_labels, dst_scan_labels))
        return {};

    const bool can_scan_src = !src_labels.empty();
    const bool can_scan_dst = !dst_scan_labels.empty();
    if (!can_scan_src && !can_scan_dst)
        return {};

    TempNames temps;
    std::vector<binder::SlotId> reserved;
    if (expand.edge_slot_id != binder::INVALID_SLOT_ID)
        reserved.push_back(expand.edge_slot_id);
    if (!allocateTemps(memo, expr.group_id, left, reserved, temps))
        return {};

    std::vector<std::unique_ptr<GroupExpr>> result;

    auto build_candidate = [&](bool scan_src) -> bool {
        const std::vector<LabelId>& scan_labels = scan_src ? src_labels : dst_scan_labels;
        const std::string& scan_var = scan_src ? temps.src : temps.dst;
        const std::string& other_var = scan_src ? temps.dst : temps.src;
        const binder::SlotId scan_slot = scan_src ? temps.src_slot : temps.dst_slot;
        const binder::SlotId other_slot = scan_src ? temps.dst_slot : temps.src_slot;
        const cypher::RelationshipDirection direction =
            scan_src ? expand.direction : reverseDirection(expand.direction);

        binder::BoundLabelScanOp scan;
        scan.variable = scan_var;
        scan.column_index = 0;
        scan.slot_id = scan_slot;
        scan.label_ids = scan_labels;
        for (LabelId label : scan_labels) {
            const LabelDef* def = catalog->lookupLabel(label);
            scan.label_names.push_back(def != nullptr ? def->name : std::string{});
        }

        auto right_expand = std::make_unique<binder::BoundExpandOp>();
        right_expand->src_variable = scan_var;
        right_expand->src_column_index = 0;
        right_expand->src_slot_id = scan_slot;
        right_expand->edge_variable = temps.edge;
        right_expand->edge_column_index = 1;
        right_expand->edge_slot_id = temps.edge_slot;
        right_expand->dst_variable = other_var;
        right_expand->dst_column_index = 2;
        right_expand->dst_slot_id = other_slot;
        right_expand->edge_label_ids = expand.edge_label_ids;
        right_expand->direction = direction;
        if (scan_src) {
            right_expand->dst_label_ids = pattern_dst_labels;
            // The bound destination already carries labels on the left side.
            // Pushing a single such label into the independent edge scan is
            // redundant for correctness (the join still checks the vertex id)
            // but lets label-aware costing and execution skip other labels.
            if (pattern_dst_labels.empty() && left_dst_labels.size() == 1)
                right_expand->dst_label_ids = left_dst_labels;
        } else if (src_labels.size() == 1) {
            // Symmetric redundant label for the reverse scan's source side.
            right_expand->dst_label_ids = src_labels;
        }
        right_expand->child = binder::BoundLogicalOperator(std::move(scan));

        binder::BoundLogicalOperator right_tree(std::move(right_expand));
        const GroupId right_gid = memo.copyIn(right_tree);
        if (right_gid == INVALID_GROUP_ID)
            return false;

        binder::BoundColumnRef left_src(src_index, left[static_cast<size_t>(src_index)].type,
                                        left[static_cast<size_t>(src_index)].name,
                                        left[static_cast<size_t>(src_index)].slot);
        binder::BoundColumnRef left_dst(dst_index, left[static_cast<size_t>(dst_index)].type,
                                        left[static_cast<size_t>(dst_index)].name,
                                        left[static_cast<size_t>(dst_index)].slot);
        binder::BoundColumnRef right_src(scan_src ? 0u : 2u, binder::BoundType::VertexRef(), temps.src, temps.src_slot);
        binder::BoundColumnRef right_dst(scan_src ? 2u : 0u, binder::BoundType::VertexRef(), temps.dst, temps.dst_slot);

        auto join = std::make_unique<binder::BoundBinaryJoinOp>();
        join->join_type = binder::JoinType::Inner;
        join->allow_build_spill = true;
        join->join_conditions.push_back(equality(std::move(left_src), std::move(right_src)));
        join->join_conditions.push_back(equality(std::move(left_dst), std::move(right_dst)));
        const GroupId join_gid = makeGroup(memo, binder::BoundLogicalOperator(std::move(join)), {child_gid, right_gid});
        if (join_gid == INVALID_GROUP_ID)
            return false;

        binder::BoundProjectOp project;
        project.items.reserve(left.size() + (expand.edge_variable.empty() ? 0 : 1));
        for (size_t i = 0; i < left.size(); ++i) {
            const auto& column = left[i];
            project.items.push_back(projectItem(binder::BoundExpression(binder::BoundColumnRef(
                                                    static_cast<uint32_t>(i), column.type, column.name, column.slot)),
                                                column.name, column.type, column.slot));
        }
        if (!expand.edge_variable.empty()) {
            const uint32_t edge_column = static_cast<uint32_t>(left.size() + 1);
            project.items.push_back(
                projectItem(binder::BoundExpression(binder::BoundColumnRef(edge_column, binder::BoundType::EdgeKey(),
                                                                           temps.edge, temps.edge_slot)),
                            expand.edge_variable, binder::BoundType::EdgeKey(), expand.edge_slot_id));
        }

        auto candidate = std::make_unique<GroupExpr>(
            INVALID_EXPR_ID, expr.group_id,
            binder::BoundLogicalOperator(std::make_unique<binder::BoundProjectOp>(std::move(project))),
            std::vector<GroupId>{join_gid});
        result.push_back(std::move(candidate));
        return true;
    };

    if (can_scan_src)
        build_candidate(true);
    if (can_scan_dst)
        build_candidate(false);
    return result;
}

} // namespace optimizer
} // namespace eugraph
