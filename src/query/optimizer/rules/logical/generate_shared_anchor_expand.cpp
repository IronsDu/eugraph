#include "query/optimizer/rules/logical/generate_shared_anchor_expand.hpp"
#include "query/planner/bound_logical_plan.hpp"

#include "common/config/env_vars.hpp"
#include "query/optimizer/framework/memo.hpp"
#include "query/optimizer/rules/logical/plan_schema.hpp"
#include "query/planner/binder/bind_binary_op.hpp"
#include "query/planner/binder/join_equality.hpp"
#include "query/planner/bound_expression/bound_binary_op.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_dynamic_property_ref.hpp"
#include "query/planner/bound_expression/bound_expression_walk.hpp"
#include "query/planner/bound_expression/bound_function_call.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/bound_type.hpp"
#include "query/planner/logical_plan/operator/bound_binary_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_expand_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_limit_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_skip_op.hpp"
#include "query/planner/logical_plan/operator/bound_sort_op.hpp"
#include "query/planner/logical_plan/operator/join_type.hpp"

#include <cstdlib>
#include <limits>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

namespace eugraph {
namespace optimizer {
namespace {

struct ExpandNode {
    const binder::BoundExpandOp* op = nullptr;
    GroupId group = INVALID_GROUP_ID;
    GroupExpr* expr = nullptr;
};

bool usableExpand(const binder::BoundExpandOp& expand) {
    if (expand.src_variable.empty() || expand.dst_variable.empty() || expand.edge_variable.empty())
        return false;
    if (expand.all_edge_labels || expand.edge_label_ids.empty())
        return false;
    if (expand.direction == cypher::RelationshipDirection::UNDIRECTED)
        return false;
    // A probe descriptor is a batch-correlation strategy; the reordered chain
    // changes which endpoint is bound, so do not carry it across the rewrite.
    if (expand.probe_bound_dst)
        return false;
    return true;
}

bool hasUniqueSchema(const std::vector<SchemaColumn>& columns) {
    for (size_t i = 0; i < columns.size(); ++i) {
        if (columns[i].name.empty() || columns[i].slot == binder::INVALID_SLOT_ID)
            return false;
        if (uniqueColumnByName(columns, columns[i].name) != static_cast<int>(i))
            return false;
        if (uniqueColumnBySlot(columns, columns[i].slot) != static_cast<int>(i))
            return false;
    }
    return true;
}

binder::BoundExpandOp cloneExpand(const binder::BoundExpandOp& src) {
    binder::BoundExpandOp out;
    out.src_variable = src.src_variable;
    out.src_column_index = src.src_column_index;
    out.src_slot_id = src.src_slot_id;
    out.edge_variable = src.edge_variable;
    out.edge_column_index = src.edge_column_index;
    out.edge_slot_id = src.edge_slot_id;
    out.dst_variable = src.dst_variable;
    out.dst_column_index = src.dst_column_index;
    out.dst_slot_id = src.dst_slot_id;
    out.edge_label_ids = src.edge_label_ids;
    out.all_edge_labels = src.all_edge_labels;
    out.direction = src.direction;
    out.dst_label_ids = src.dst_label_ids;
    out.probe_bound_dst = false;
    return out;
}

binder::BoundExpression equalityExpr(binder::BoundColumnRef left, binder::BoundColumnRef right) {
    const binder::BoundTypeKind left_kind = left.type.kind;
    const binder::BoundTypeKind right_kind = right.type.kind;
    auto op = std::make_unique<binder::BoundBinaryOp>();
    op->op = cypher::BinaryOperator::EQ;
    op->left = binder::BoundExpression(std::move(left));
    op->right = binder::BoundExpression(std::move(right));
    op->result_type = binder::BoundType::Bool();
    op->fallback_fn = binder::resolveBinaryFallbackFn(cypher::BinaryOperator::EQ, left_kind, right_kind);
    return binder::BoundExpression(std::move(op));
}

binder::BoundProjectOp::ProjectItem projectItem(binder::BoundColumnRef ref, const SchemaColumn& column) {
    binder::BoundProjectOp::ProjectItem item;
    item.expr = binder::BoundExpression(std::move(ref));
    item.alias = column.name;
    item.result_type = column.type;
    item.slot = column.slot;
    return item;
}

bool expressionHasVolatileFunction(const binder::BoundExpression& expr) {
    bool found = false;
    auto walk = [&](auto&& self, const binder::BoundExpression& node) -> void {
        if (found)
            return;
        std::visit(
            [&](const auto& val) {
                using T = std::decay_t<decltype(val)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFunctionCall>>) {
                    if (!val)
                        return;
                    if (val->func_def && val->func_def->is_volatile)
                        found = true;
                    for (const auto& arg : val->args)
                        self(self, arg);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                    if (val)
                        self(self, val->object);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>>) {
                    if (val)
                        self(self, val->object);
                } else {
                    binder::forEachSubExpr(node, [&](const binder::BoundExpression& child) { self(self, child); });
                }
            },
            node);
    };
    walk(walk, expr);
    return found;
}

/// The join candidate evaluates the anchor subtree in two branches. Volatile
/// expressions (e.g. rand()) would observe independent states on each side and
/// make the equi-join keys disagree, so only deterministic anchors are eligible.
bool groupSubtreeHasVolatileFunction(Memo& memo, GroupId gid, std::unordered_set<GroupId>& seen) {
    if (!seen.insert(gid).second)
        return false;
    Group& group = memo.getGroup(gid);
    for (ExprId eid : group.logical_exprs) {
        GroupExpr& expr = memo.getExpr(eid);
        if (const auto* project = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&expr.op); project && *project) {
            for (const auto& item : (*project)->items)
                if (expressionHasVolatileFunction(item.expr))
                    return true;
        } else if (const auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&expr.op);
                   filter && *filter) {
            if (expressionHasVolatileFunction((*filter)->predicate))
                return true;
        } else if (const auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&expr.op); sort && *sort) {
            for (const auto& item : (*sort)->items)
                if (expressionHasVolatileFunction(item.expr))
                    return true;
        } else if (const auto* limit = std::get_if<std::unique_ptr<binder::BoundLimitOp>>(&expr.op);
                   limit && *limit && (*limit)->expr) {
            if (expressionHasVolatileFunction(*(*limit)->expr))
                return true;
        } else if (const auto* skip = std::get_if<std::unique_ptr<binder::BoundSkipOp>>(&expr.op);
                   skip && *skip && (*skip)->expr) {
            if (expressionHasVolatileFunction(*(*skip)->expr))
                return true;
        }
        for (GroupId child : expr.child_groups)
            if (groupSubtreeHasVolatileFunction(memo, child, seen))
                return true;
    }
    return false;
}

struct JoinKeyColumn {
    size_t left_index = 0;
    SchemaColumn left;
    size_t right_index = 0;
    SchemaColumn right;
    binder::SlotId left_slot = binder::INVALID_SLOT_ID;
    binder::SlotId right_slot = binder::INVALID_SLOT_ID;
    std::string left_name;
    std::string right_name;
};

/// Internal helper slots for the join-key copies. They live in a range disjoint
/// from user slots and from the fixed helper slots of other rules; they are
/// only used inside the generated candidate groups.
bool allocateJoinKeySlots(const Memo& memo, GroupId group_id, const std::vector<SchemaColumn>& left_schema,
                          const std::vector<SchemaColumn>& right_schema, std::vector<JoinKeyColumn>& keys) {
    if (keys.empty() || keys.size() > 4)
        return false;
    constexpr uint64_t kTempBase = 0xE0000000ULL;
    constexpr uint64_t kSlotsPerGroup = 8ULL;
    const uint64_t base = kTempBase + static_cast<uint64_t>(group_id) * kSlotsPerGroup;
    const uint64_t limit = base + kSlotsPerGroup;
    if (limit > static_cast<uint64_t>(std::numeric_limits<binder::SlotId>::max()) + 1ULL)
        return false;
    const auto* semantics = memo.getSlotSemantics();
    const auto slotUsed = [&](binder::SlotId slot) {
        if (semantics != nullptr && semantics->find(slot) != semantics->end())
            return true;
        if (uniqueColumnBySlot(left_schema, slot) >= 0)
            return true;
        return uniqueColumnBySlot(right_schema, slot) >= 0;
    };
    const auto nameUsed = [&](const std::string& name) {
        if (uniqueColumnByName(left_schema, name) >= 0 || uniqueColumnByName(right_schema, name) >= 0)
            return true;
        if (semantics == nullptr)
            return false;
        for (const auto& [_, sem] : *semantics)
            if (sem.name == name)
                return true;
        return false;
    };
    uint64_t cursor = base;
    for (auto& key : keys) {
        while (cursor < limit && slotUsed(static_cast<binder::SlotId>(cursor)))
            ++cursor;
        if (cursor >= limit)
            return false;
        key.left_slot = static_cast<binder::SlotId>(cursor++);
        key.left_name = "__sa_left_key_" + std::to_string(key.left_slot);
        if (nameUsed(key.left_name))
            return false;
        while (cursor < limit && slotUsed(static_cast<binder::SlotId>(cursor)))
            ++cursor;
        if (cursor >= limit)
            return false;
        key.right_slot = static_cast<binder::SlotId>(cursor++);
        key.right_name = "__sa_right_key_" + std::to_string(key.right_slot);
        if (nameUsed(key.right_name))
            return false;
    }
    return true;
}

const binder::BoundExpandOp* expandOf(const GroupExpr& expr) {
    const auto* expand = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(&expr.op);
    if (expand == nullptr || !*expand || expr.child_groups.size() != 1)
        return nullptr;
    return expand->get();
}

bool findExpandAlternative(Memo& memo, GroupId gid, ExpandNode& out) {
    if (gid == INVALID_GROUP_ID)
        return false;
    Group& group = memo.getGroup(gid);
    for (ExprId eid : group.logical_exprs) {
        GroupExpr& expr = memo.getExpr(eid);
        const auto* expand = expandOf(expr);
        if (expand == nullptr || !usableExpand(*expand))
            continue;
        out = ExpandNode{expand, gid, &expr};
        return true;
    }
    return false;
}

bool collectChain(Memo& memo, GroupExpr& expr, ExpandNode& e3, ExpandNode& e2, ExpandNode& e1, GroupId& anchor_gid) {
    const auto* outer = expandOf(expr);
    if (outer == nullptr || !usableExpand(*outer))
        return false;
    e3 = ExpandNode{outer, expr.group_id, &expr};

    ExpandNode middle;
    if (!findExpandAlternative(memo, expr.child_groups.front(), middle))
        return false;
    if (!findExpandAlternative(memo, middle.expr->child_groups.front(), e1))
        return false;
    e2 = middle;
    anchor_gid = e1.expr->child_groups.front();
    return true;
}

} // namespace

PatternNode GenerateSharedAnchorExpandRule::pattern() const {
    return {OptNodeType::Expand, {{}}};
}

std::vector<std::unique_ptr<GroupExpr>> GenerateSharedAnchorExpandRule::substitute(GroupExpr& expr, Memo& memo) const {
    if (std::getenv(config::kEnvSharedAnchorExpandOff) != nullptr || !memo.commuteSafe())
        return {};

    ExpandNode e3;
    ExpandNode e2;
    ExpandNode e1;
    GroupId anchor_gid = INVALID_GROUP_ID;
    if (!collectChain(memo, expr, e3, e2, e1, anchor_gid))
        return {};

    const binder::BoundExpandOp& outer = *e3.op;
    const binder::BoundExpandOp& middle = *e2.op;
    const binder::BoundExpandOp& inner = *e1.op;

    // The middle branch must only depend on the shared anchor, not on the
    // destination produced by the inner branch.
    if (middle.src_variable != inner.src_variable)
        return {};
    if (outer.src_variable != middle.dst_variable)
        return {};
    if (outer.dst_variable != inner.dst_variable)
        return {};
    if (outer.edge_variable == middle.edge_variable || outer.edge_variable == inner.edge_variable ||
        middle.edge_variable == inner.edge_variable)
        return {};

    std::vector<SchemaColumn> anchor_schema;
    std::unordered_set<GroupId> visiting;
    if (!deriveOutputSchema(memo, anchor_gid, anchor_schema, visiting) || anchor_schema.empty())
        return {};
    if (!hasUniqueSchema(anchor_schema))
        return {};
    if (uniqueColumnByName(anchor_schema, inner.src_variable) < 0)
        return {};
    if (uniqueColumnByName(anchor_schema, inner.dst_variable) >= 0 ||
        uniqueColumnByName(anchor_schema, middle.dst_variable) >= 0)
        return {};
    if (uniqueColumnByName(anchor_schema, inner.edge_variable) >= 0 ||
        uniqueColumnByName(anchor_schema, middle.edge_variable) >= 0 ||
        uniqueColumnByName(anchor_schema, outer.edge_variable) >= 0)
        return {};

    // Original output schema: inner -> middle -> outer.
    std::vector<SchemaColumn> after_inner;
    std::vector<SchemaColumn> after_middle;
    std::vector<SchemaColumn> original_schema;
    if (!applyExpandSchema(memo, inner, anchor_schema, after_inner) ||
        !applyExpandSchema(memo, middle, after_inner, after_middle) ||
        !applyExpandSchema(memo, outer, after_middle, original_schema))
        return {};
    if (!hasUniqueSchema(after_inner) || !hasUniqueSchema(original_schema))
        return {};
    if (uniqueColumnByName(original_schema, outer.dst_variable) < 0 ||
        uniqueColumnByName(original_schema, outer.edge_variable) < 0)
        return {};

    // Candidate output schema: middle -> outer (now binds the shared endpoint) -> inner (bound).
    std::vector<SchemaColumn> candidate_middle_schema;
    std::vector<SchemaColumn> candidate_outer_schema;
    std::vector<SchemaColumn> candidate_schema;
    if (!applyExpandSchema(memo, middle, anchor_schema, candidate_middle_schema) ||
        !applyExpandSchema(memo, outer, candidate_middle_schema, candidate_outer_schema) ||
        !applyExpandSchema(memo, inner, candidate_outer_schema, candidate_schema))
        return {};
    if (!hasUniqueSchema(candidate_schema))
        return {};
    if (candidate_schema.size() != original_schema.size())
        return {};

    std::vector<binder::BoundProjectOp::ProjectItem> project_items;
    project_items.reserve(original_schema.size());
    for (const auto& column : original_schema) {
        const int index = uniqueColumnByName(candidate_schema, column.name);
        if (index < 0 || candidate_schema[static_cast<size_t>(index)].slot != column.slot)
            return {};
        project_items.push_back(projectItem(
            binder::BoundColumnRef(static_cast<uint32_t>(index), column.type, column.name, column.slot), column));
    }

    auto middle_op = std::make_unique<binder::BoundExpandOp>(cloneExpand(middle));
    middle_op->src_column_index = static_cast<uint32_t>(uniqueColumnByName(anchor_schema, middle.src_variable));
    middle_op->edge_column_index =
        static_cast<uint32_t>(uniqueColumnByName(candidate_middle_schema, middle.edge_variable));
    middle_op->dst_column_index =
        static_cast<uint32_t>(uniqueColumnByName(candidate_middle_schema, middle.dst_variable));
    GroupExpr* middle_group =
        memo.createGroupWithExpr(binder::BoundLogicalOperator(std::move(middle_op)), {anchor_gid});
    if (middle_group == nullptr)
        return {};

    auto outer_op = std::make_unique<binder::BoundExpandOp>(cloneExpand(outer));
    outer_op->src_column_index = static_cast<uint32_t>(uniqueColumnByName(candidate_middle_schema, outer.src_variable));
    outer_op->edge_column_index =
        static_cast<uint32_t>(uniqueColumnByName(candidate_outer_schema, outer.edge_variable));
    outer_op->dst_column_index = static_cast<uint32_t>(uniqueColumnByName(candidate_outer_schema, outer.dst_variable));
    GroupExpr* outer_group =
        memo.createGroupWithExpr(binder::BoundLogicalOperator(std::move(outer_op)), {middle_group->group_id});
    if (outer_group == nullptr)
        return {};

    auto inner_op = std::make_unique<binder::BoundExpandOp>(cloneExpand(inner));
    inner_op->src_column_index = static_cast<uint32_t>(uniqueColumnByName(candidate_outer_schema, inner.src_variable));
    inner_op->edge_column_index = static_cast<uint32_t>(uniqueColumnByName(candidate_schema, inner.edge_variable));
    inner_op->dst_column_index = static_cast<uint32_t>(uniqueColumnByName(candidate_outer_schema, inner.dst_variable));
    GroupExpr* inner_group =
        memo.createGroupWithExpr(binder::BoundLogicalOperator(std::move(inner_op)), {outer_group->group_id});
    if (inner_group == nullptr)
        return {};

    binder::BoundProjectOp project;
    project.items = std::move(project_items);
    std::vector<std::unique_ptr<GroupExpr>> results;
    results.push_back(std::make_unique<GroupExpr>(
        INVALID_EXPR_ID, expr.group_id,
        binder::BoundLogicalOperator(std::make_unique<binder::BoundProjectOp>(std::move(project))),
        std::vector<GroupId>{inner_group->group_id}));

    // Also offer the shared-anchor branches as a HashJoin candidate: branch A
    // (inner, now unbound) and branch B (middle -> outer, now unbound) both
    // depend only on the anchor, so CBO can choose a join instead of a nested
    // loop over the reordered chain. Join keys are copied to internal helper
    // slots so the two sides stay distinguishable to lowering; a residual
    // Filter keeps the RBO fallback (CrossProduct + Filter) semantically
    // correct even when the CBO winner is unavailable.
    std::unordered_set<GroupId> volatile_seen;
    if (groupSubtreeHasVolatileFunction(memo, anchor_gid, volatile_seen))
        return results;

    std::vector<JoinKeyColumn> keys;
    for (size_t i = 0; i < after_inner.size(); ++i) {
        const int right_index = uniqueColumnByName(candidate_outer_schema, after_inner[i].name);
        if (right_index < 0)
            continue;
        const SchemaColumn& right_col = candidate_outer_schema[static_cast<size_t>(right_index)];
        if (right_col.slot != after_inner[i].slot)
            return results;
        keys.push_back(JoinKeyColumn{i, after_inner[i], static_cast<size_t>(right_index), right_col});
    }
    if (keys.empty() || !allocateJoinKeySlots(memo, expr.group_id, after_inner, candidate_outer_schema, keys))
        return results;

    const size_t lhs_schema_size = after_inner.size() + keys.size();
    const size_t rhs_schema_size = candidate_outer_schema.size() + keys.size();

    std::vector<binder::BoundProjectOp::ProjectItem> lhs_items;
    lhs_items.reserve(lhs_schema_size);
    for (size_t i = 0; i < after_inner.size(); ++i) {
        const auto& column = after_inner[i];
        lhs_items.push_back(projectItem(
            binder::BoundColumnRef(static_cast<uint32_t>(i), column.type, column.name, column.slot), column));
    }
    for (const auto& key : keys) {
        binder::BoundProjectOp::ProjectItem item;
        item.expr = binder::BoundExpression(
            binder::BoundColumnRef(static_cast<uint32_t>(key.left_index), key.left.type, key.left.name, key.left.slot));
        item.alias = key.left_name;
        item.result_type = key.left.type;
        item.slot = key.left_slot;
        lhs_items.push_back(std::move(item));
    }
    std::vector<binder::BoundProjectOp::ProjectItem> rhs_items;
    rhs_items.reserve(rhs_schema_size);
    for (size_t i = 0; i < candidate_outer_schema.size(); ++i) {
        const auto& column = candidate_outer_schema[i];
        rhs_items.push_back(projectItem(
            binder::BoundColumnRef(static_cast<uint32_t>(i), column.type, column.name, column.slot), column));
    }
    for (const auto& key : keys) {
        binder::BoundProjectOp::ProjectItem item;
        item.expr = binder::BoundExpression(binder::BoundColumnRef(static_cast<uint32_t>(key.right_index),
                                                                   key.right.type, key.right.name, key.right.slot));
        item.alias = key.right_name;
        item.result_type = key.right.type;
        item.slot = key.right_slot;
        rhs_items.push_back(std::move(item));
    }

    auto join = std::make_unique<binder::BoundBinaryJoinOp>();
    join->join_type = binder::JoinType::Inner;
    binder::BoundExpression residual;
    bool first_residual = true;
    for (size_t k = 0; k < keys.size(); ++k) {
        const auto& key = keys[k];
        const uint32_t lhs_key_index = static_cast<uint32_t>(after_inner.size() + k);
        const uint32_t rhs_key_index = static_cast<uint32_t>(candidate_outer_schema.size() + k);
        join->join_conditions.push_back(
            equalityExpr(binder::BoundColumnRef(lhs_key_index, key.left.type, key.left_name, key.left_slot),
                         binder::BoundColumnRef(rhs_key_index, key.right.type, key.right_name, key.right_slot)));

        const uint32_t join_lhs_index = lhs_key_index;
        const uint32_t join_rhs_index = static_cast<uint32_t>(lhs_schema_size + rhs_key_index);
        binder::BoundExpression equality = equalityExpr(
            binder::BoundColumnRef(join_lhs_index, key.left.type,
                                   std::string(binder::kJoinEqualityLeft) + key.left_name, key.left_slot),
            binder::BoundColumnRef(join_rhs_index, key.right.type,
                                   std::string(binder::kJoinEqualityRight) + key.right_name, key.right_slot));
        if (first_residual) {
            residual = std::move(equality);
            first_residual = false;
        } else {
            auto and_op = std::make_unique<binder::BoundBinaryOp>();
            and_op->op = cypher::BinaryOperator::AND;
            and_op->left = std::move(residual);
            and_op->right = std::move(equality);
            and_op->result_type = binder::BoundType::Bool();
            and_op->fallback_fn = binder::resolveBinaryFallbackFn(
                cypher::BinaryOperator::AND, binder::BoundTypeKind::BOOL, binder::BoundTypeKind::BOOL);
            residual = binder::BoundExpression(std::move(and_op));
        }
    }

    std::vector<binder::BoundProjectOp::ProjectItem> join_project_items;
    join_project_items.reserve(original_schema.size());
    for (const auto& column : original_schema) {
        int left_index = uniqueColumnByName(after_inner, column.name);
        if (left_index >= 0 && after_inner[static_cast<size_t>(left_index)].slot == column.slot) {
            join_project_items.push_back(projectItem(
                binder::BoundColumnRef(static_cast<uint32_t>(left_index), column.type, column.name, column.slot),
                column));
            continue;
        }
        left_index = uniqueColumnByName(candidate_outer_schema, column.name);
        if (left_index < 0 || candidate_outer_schema[static_cast<size_t>(left_index)].slot != column.slot)
            return results;
        join_project_items.push_back(
            projectItem(binder::BoundColumnRef(static_cast<uint32_t>(lhs_schema_size + left_index), column.type,
                                               column.name, column.slot),
                        column));
    }

    auto branch_a_op = std::make_unique<binder::BoundExpandOp>(cloneExpand(inner));
    branch_a_op->src_column_index = static_cast<uint32_t>(uniqueColumnByName(anchor_schema, inner.src_variable));
    branch_a_op->edge_column_index = static_cast<uint32_t>(uniqueColumnByName(after_inner, inner.edge_variable));
    branch_a_op->dst_column_index = static_cast<uint32_t>(uniqueColumnByName(after_inner, inner.dst_variable));
    GroupExpr* branch_a_group =
        memo.createGroupWithExpr(binder::BoundLogicalOperator(std::move(branch_a_op)), {anchor_gid});
    if (branch_a_group == nullptr)
        return results;

    binder::BoundProjectOp lhs_project;
    lhs_project.items = std::move(lhs_items);
    GroupExpr* lhs_key_group = memo.createGroupWithExpr(
        binder::BoundLogicalOperator(std::make_unique<binder::BoundProjectOp>(std::move(lhs_project))),
        {branch_a_group->group_id});
    if (lhs_key_group == nullptr)
        return results;
    binder::BoundProjectOp rhs_project;
    rhs_project.items = std::move(rhs_items);
    GroupExpr* rhs_key_group = memo.createGroupWithExpr(
        binder::BoundLogicalOperator(std::make_unique<binder::BoundProjectOp>(std::move(rhs_project))),
        {outer_group->group_id});
    if (rhs_key_group == nullptr)
        return results;

    GroupExpr* join_group = memo.createGroupWithExpr(binder::BoundLogicalOperator(std::move(join)),
                                                     {lhs_key_group->group_id, rhs_key_group->group_id});
    if (join_group == nullptr)
        return results;
    auto residual_filter = std::make_unique<binder::BoundFilterOp>();
    residual_filter->predicate = std::move(residual);
    GroupExpr* filter_group =
        memo.createGroupWithExpr(binder::BoundLogicalOperator(std::move(residual_filter)), {join_group->group_id});
    if (filter_group == nullptr)
        return results;

    binder::BoundProjectOp join_project;
    join_project.items = std::move(join_project_items);
    results.push_back(std::make_unique<GroupExpr>(
        INVALID_EXPR_ID, expr.group_id,
        binder::BoundLogicalOperator(std::make_unique<binder::BoundProjectOp>(std::move(join_project))),
        std::vector<GroupId>{filter_group->group_id}));
    return results;
}

} // namespace optimizer
} // namespace eugraph
