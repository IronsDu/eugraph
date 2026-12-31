#include "query/optimizer/rules/logical/generate_fixed_chain_destination_anchor.hpp"
#include "query/planner/bound_logical_plan.hpp"

#include "common/config/env_vars.hpp"
#include "query/catalog/catalog.hpp"
#include "query/optimizer/analysis/fixed_chain_direction.hpp"
#include "query/optimizer/rules/logical/plan_schema.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"

#include <cstdlib>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace eugraph {
namespace optimizer {

namespace {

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

std::optional<cypher::RelationshipDirection> reverseDirection(cypher::RelationshipDirection direction) {
    switch (direction) {
    case cypher::RelationshipDirection::LEFT_TO_RIGHT:
        return cypher::RelationshipDirection::RIGHT_TO_LEFT;
    case cypher::RelationshipDirection::RIGHT_TO_LEFT:
        return cypher::RelationshipDirection::LEFT_TO_RIGHT;
    default:
        return std::nullopt;
    }
}

binder::BoundProjectOp::ProjectItem projectItem(binder::BoundColumnRef ref, const SchemaColumn& column) {
    binder::BoundProjectOp::ProjectItem item;
    item.expr = binder::BoundExpression(std::move(ref));
    item.alias = column.name;
    item.result_type = column.type;
    item.slot = column.slot;
    return item;
}

std::vector<SchemaColumn> applyForwardSchema(Memo& memo, const FixedChainDirectionFact& fact) {
    std::vector<SchemaColumn> schema;
    if (!deriveScanSchema(memo, fact.source_variable, fact.source_slot, schema))
        return {};
    // The fact stores outermost -> innermost; forward binding applies the
    // innermost Expand first.
    for (auto it = fact.expands.rbegin(); it != fact.expands.rend(); ++it) {
        std::vector<SchemaColumn> next;
        if (!applyExpandSchema(memo, **it, schema, next))
            return {};
        schema = std::move(next);
    }
    return schema;
}

} // namespace

PatternNode GenerateFixedChainDestinationAnchorRule::pattern() const {
    return {OptNodeType::Expand, {{}}};
}

bool GenerateFixedChainDestinationAnchorRule::condition(GroupExpr& /*expr*/, Memo& memo) const {
    return std::getenv(config::kEnvFixedChainAnchorOff) == nullptr && memo.commuteSafe();
}

std::vector<std::unique_ptr<GroupExpr>> GenerateFixedChainDestinationAnchorRule::substitute(GroupExpr& expr,
                                                                                            Memo& memo) const {
    if (std::getenv(config::kEnvFixedChainAnchorOff) != nullptr || !memo.commuteSafe())
        return {};
    auto fact = analyzeFixedChainDirection(memo, expr);
    if (!fact)
        return {};

    std::vector<SchemaColumn> original_schema = applyForwardSchema(memo, *fact);
    if (original_schema.empty() || !hasUniqueSchema(original_schema))
        return {};

    const binder::BoundExpandOp& outer = *fact->expands.front();
    const catalog::Catalog* catalog = memo.getCatalog();

    // The source label of every original node is known: the plain scan binds
    // the chain's source, and each Expand binds its destination label.
    std::unordered_map<std::string, LabelId> node_labels;
    node_labels.emplace(fact->source_variable, fact->source_label);
    for (const binder::BoundExpandOp* expand : fact->expands) {
        if (expand->dst_label_ids.size() != 1)
            return {};
        const auto [it, inserted] = node_labels.emplace(expand->dst_variable, expand->dst_label_ids.front());
        if (!inserted && it->second != expand->dst_label_ids.front())
            return {};
    }

    // Destination-anchored LabelScan. The access path (index / label scan) is
    // still owned by the existing access-path rules in this new group.
    binder::BoundLabelScanOp anchor_scan;
    anchor_scan.variable = outer.dst_variable;
    anchor_scan.column_index = 0;
    anchor_scan.slot_id = outer.dst_slot_id;
    anchor_scan.label_ids = {outer.dst_label_ids.front()};
    if (catalog != nullptr) {
        auto it = catalog->allLabels().find(outer.dst_label_ids.front());
        if (it != catalog->allLabels().end())
            anchor_scan.label_names = {it->second.name};
    }

    std::vector<SchemaColumn> candidate_schema{
        SchemaColumn{anchor_scan.variable, binder::BoundType::VertexRef(), anchor_scan.slot_id}};

    std::vector<std::unique_ptr<binder::BoundExpandOp>> reversed_ops;
    reversed_ops.reserve(fact->expands.size());
    for (const binder::BoundExpandOp* forward : fact->expands) {
        const auto direction = reverseDirection(forward->direction);
        if (!direction)
            return {};
        auto it = node_labels.find(forward->src_variable);
        if (it == node_labels.end())
            return {};

        const int src_index = uniqueColumnByName(candidate_schema, forward->dst_variable);
        if (src_index < 0)
            return {};

        auto reverse = std::make_unique<binder::BoundExpandOp>();
        reverse->src_variable = forward->dst_variable;
        reverse->src_slot_id = forward->dst_slot_id;
        reverse->src_column_index = static_cast<uint32_t>(src_index);
        reverse->edge_variable = forward->edge_variable;
        reverse->edge_slot_id = forward->edge_slot_id;
        reverse->edge_column_index = static_cast<uint32_t>(candidate_schema.size());
        reverse->dst_variable = forward->src_variable;
        reverse->dst_slot_id = forward->src_slot_id;
        reverse->dst_column_index = static_cast<uint32_t>(candidate_schema.size() + 1);
        reverse->edge_label_ids = forward->edge_label_ids;
        reverse->all_edge_labels = false;
        reverse->direction = *direction;
        reverse->dst_label_ids = {it->second};
        reverse->probe_bound_dst = false;

        std::vector<SchemaColumn> next_schema;
        if (!applyExpandSchema(memo, *reverse, candidate_schema, next_schema))
            return {};
        candidate_schema = std::move(next_schema);
        reversed_ops.push_back(std::move(reverse));
    }

    if (candidate_schema.size() != original_schema.size() || !hasUniqueSchema(candidate_schema))
        return {};

    // Restore the binder's original output column order and slots; parent
    // groups and RBO fallback keep their binder positions.
    std::vector<binder::BoundProjectOp::ProjectItem> project_items;
    project_items.reserve(original_schema.size());
    for (const auto& column : original_schema) {
        const int index = uniqueColumnByName(candidate_schema, column.name);
        if (index < 0 || candidate_schema[static_cast<size_t>(index)].slot != column.slot)
            return {};
        project_items.push_back(projectItem(
            binder::BoundColumnRef(static_cast<uint32_t>(index), column.type, column.name, column.slot), column));
    }

    binder::BoundLogicalOperator anchor_root(std::move(anchor_scan));
    GroupId current_gid = memo.copyIn(anchor_root);
    for (auto& op : reversed_ops) {
        GroupExpr* reverse_group = memo.createGroupWithExpr(binder::BoundLogicalOperator(std::move(op)), {current_gid});
        if (reverse_group == nullptr)
            return {};
        current_gid = reverse_group->group_id;
    }

    binder::BoundProjectOp project;
    project.items = std::move(project_items);
    std::vector<std::unique_ptr<GroupExpr>> result;
    result.push_back(std::make_unique<GroupExpr>(
        INVALID_EXPR_ID, expr.group_id,
        binder::BoundLogicalOperator(std::make_unique<binder::BoundProjectOp>(std::move(project))),
        std::vector<GroupId>{current_gid}));
    return result;
}

} // namespace optimizer
} // namespace eugraph
