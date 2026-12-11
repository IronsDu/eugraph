#include "query/optimizer/analysis/varlen_or_conditions.hpp"

#include "query/catalog/catalog.hpp"
#include "query/optimizer/analysis/index_condition.hpp"
#include "query/planner/bound_expression/bound_binary_op.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/bound_expression/bound_variable_ref.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_varlen_expand_op.hpp"
#include "query/planner/slot_semantics.hpp"

namespace eugraph {
namespace optimizer {

namespace {

/// Variable name read from a property access object. Handles both the
/// binder-era ColumnRef and the not-yet-resolved VariableRef.
std::string objectVariable(const binder::BoundExpression& object) {
    if (const auto* ref = std::get_if<binder::BoundColumnRef>(&object))
        return ref->name;
    if (const auto* var = std::get_if<binder::BoundVariableRef>(&object))
        return var->name;
    return {};
}

const binder::BoundExpression* propertySide(const binder::BoundExpression& side) {
    if (std::holds_alternative<std::unique_ptr<binder::BoundPropertyRef>>(side))
        return &side;
    if (std::holds_alternative<binder::BoundColumnRef>(side))
        return &side;
    return nullptr;
}

/// Slot of the endpoint variable. Prefer the slot carried by the property
/// access object, then the binder's slot semantics. Never allocates.
binder::SlotId endpointSlot(const binder::BoundExpression* property_expr, const std::string& variable,
                            const binder::SlotSemanticMap* semantics) {
    if (property_expr != nullptr) {
        if (const auto* pref = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(property_expr);
            pref != nullptr && *pref) {
            if (const auto* ref = std::get_if<binder::BoundColumnRef>(&(*pref)->object);
                ref != nullptr && ref->slot_id != binder::INVALID_SLOT_ID)
                return ref->slot_id;
        }
        if (const auto* ref = std::get_if<binder::BoundColumnRef>(property_expr);
            ref != nullptr && ref->slot_id != binder::INVALID_SLOT_ID)
            return ref->slot_id;
    }
    if (semantics != nullptr) {
        for (const auto& [slot, entry] : *semantics) {
            if (entry.name == variable &&
                (entry.kind == binder::SlotSemanticKind::Vertex || entry.kind == binder::SlotSemanticKind::Edge))
                return slot;
        }
    }
    return binder::INVALID_SLOT_ID;
}

uint32_t findUsableIndex(const catalog::Catalog& catalog, LabelId label, const std::string& property_name) {
    auto it = catalog.allLabels().find(label);
    if (it == catalog.allLabels().end())
        return 0;
    for (const auto& index : it->second.indexes) {
        if (index.index_id == 0 || index.state != IndexState::PUBLIC || index.encoding_version != 2 ||
            !indexUsableByAscOptimizer(index))
            continue;
        for (const auto& accessor : index.accessors) {
            if (accessor.property_name == property_name)
                return index.index_id;
        }
    }
    return 0;
}

} // namespace

cypher::RelationshipDirection reverseVarlenDirection(cypher::RelationshipDirection direction) {
    switch (direction) {
    case cypher::RelationshipDirection::LEFT_TO_RIGHT:
        return cypher::RelationshipDirection::RIGHT_TO_LEFT;
    case cypher::RelationshipDirection::RIGHT_TO_LEFT:
        return cypher::RelationshipDirection::LEFT_TO_RIGHT;
    default:
        return cypher::RelationshipDirection::UNDIRECTED;
    }
}

std::optional<VarlenOrConditionsFact> analyzeVarlenOrConditions(const binder::BoundFilterOp& filter,
                                                                const binder::BoundLogicalOperator& vle_op,
                                                                const binder::BoundLogicalOperator& scan_op,
                                                                const catalog::Catalog& catalog,
                                                                const binder::SlotSemanticMap* slot_semantics) {
    const auto* vle = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&vle_op);
    const auto* scan = std::get_if<binder::BoundLabelScanOp>(&scan_op);
    if (vle == nullptr || !*vle || scan == nullptr || scan->label_ids.size() != 1)
        return std::nullopt;
    // The reversed branch needs a concrete source label and destination label.
    if ((*vle)->dst_label_ids.size() != 1)
        return std::nullopt;
    // A reversed VLE can only describe the same endpoint rows when the path and
    // edge outputs are absent (their direction would be reversed otherwise).
    if (!(*vle)->edge_variable.empty() || !(*vle)->path_variable.empty() || (*vle)->bound_edge_list ||
        !(*vle)->prev_edge_var.empty())
        return std::nullopt;

    const auto* or_op = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&filter.predicate);
    if (or_op == nullptr || !*or_op || (*or_op)->op != cypher::BinaryOperator::OR)
        return std::nullopt;

    auto resolver = slotSemanticColumnResolver(slot_semantics);
    auto side_fact = [&](const binder::BoundExpression& side) -> std::optional<VarlenOrSideFact> {
        const auto* comparison = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&side);
        if (comparison == nullptr || !*comparison || (*comparison)->op != cypher::BinaryOperator::EQ)
            return std::nullopt;
        auto condition = extractNormalizedIndexableCondition(**comparison, INVALID_LABEL_ID, resolver);
        if (!condition || condition->property_name.empty() || condition->variable.empty())
            return std::nullopt;

        const binder::BoundExpression* prop = propertySide((*comparison)->left);
        const binder::BoundExpression* value = &(*comparison)->right;
        if (prop == nullptr) {
            prop = propertySide((*comparison)->right);
            value = &(*comparison)->left;
        }
        if (prop == nullptr)
            return std::nullopt;

        VarlenOrSideFact fact;
        fact.variable = condition->variable;
        fact.property_name = condition->property_name;
        fact.prop_id = condition->prop_id;
        fact.value = condition->value;
        fact.property_ref = prop;
        fact.value_expr = value;
        return fact;
    };

    auto left = side_fact((*or_op)->left);
    auto right = side_fact((*or_op)->right);
    if (!left || !right)
        return std::nullopt;

    VarlenOrSideFact src_fact;
    VarlenOrSideFact dst_fact;
    if (left->variable == (*vle)->src_variable && right->variable == (*vle)->dst_variable) {
        src_fact = std::move(*left);
        dst_fact = std::move(*right);
    } else if (right->variable == (*vle)->src_variable && left->variable == (*vle)->dst_variable) {
        src_fact = std::move(*right);
        dst_fact = std::move(*left);
    } else {
        return std::nullopt;
    }

    src_fact.label = scan->label_ids.front();
    dst_fact.label = (*vle)->dst_label_ids.front();
    src_fact.index_id = findUsableIndex(catalog, src_fact.label, src_fact.property_name);
    dst_fact.index_id = findUsableIndex(catalog, dst_fact.label, dst_fact.property_name);
    if (src_fact.index_id == 0 || dst_fact.index_id == 0)
        return std::nullopt;
    src_fact.slot = endpointSlot(src_fact.property_ref, src_fact.variable, slot_semantics);
    dst_fact.slot = endpointSlot(dst_fact.property_ref, dst_fact.variable, slot_semantics);
    if (src_fact.slot == binder::INVALID_SLOT_ID || dst_fact.slot == binder::INVALID_SLOT_ID)
        return std::nullopt;

    VarlenOrConditionsFact fact;
    fact.vle = vle->get();
    fact.src_scan = scan;
    fact.src = std::move(src_fact);
    fact.dst = std::move(dst_fact);
    return fact;
}

} // namespace optimizer
} // namespace eugraph
