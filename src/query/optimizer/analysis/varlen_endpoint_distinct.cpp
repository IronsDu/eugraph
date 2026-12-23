#include "query/optimizer/analysis/varlen_endpoint_distinct.hpp"

#include "query/catalog/catalog.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/bound_expression/bound_variable_ref.hpp"
#include "query/planner/logical_plan/operator/bound_aggregate_op.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_varlen_expand_op.hpp"

#include <algorithm>
#include <string>
#include <unordered_set>

namespace eugraph {
namespace optimizer {

namespace {

struct VariableCoordinate {
    std::string name;
    binder::SlotId slot = binder::INVALID_SLOT_ID;
    bool valid = false;
};

VariableCoordinate expressionVariable(const binder::BoundExpression& expr) {
    if (const auto* ref = std::get_if<binder::BoundColumnRef>(&expr))
        return {ref->name, ref->slot_id, !ref->name.empty()};
    if (const auto* ref = std::get_if<binder::BoundVariableRef>(&expr))
        return {ref->name, binder::INVALID_SLOT_ID, !ref->name.empty()};
    return {};
}

bool variableMatches(const VariableCoordinate& coordinate, const std::string& name, binder::SlotId slot) {
    if (!coordinate.valid || coordinate.name != name)
        return false;
    if (coordinate.slot != binder::INVALID_SLOT_ID && slot != binder::INVALID_SLOT_ID && coordinate.slot != slot)
        return false;
    return true;
}

bool groupKeyProperty(const binder::BoundExpression& expr, VariableCoordinate& variable, std::string& property_name) {
    const auto* property = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&expr);
    if (property == nullptr || !*property || (*property)->property_name.empty())
        return false;
    variable = expressionVariable((*property)->object);
    if (!variable.valid)
        return false;
    property_name = (*property)->property_name;
    return true;
}

bool expressionIsVariable(const binder::BoundExpression& expr, const std::string& name, binder::SlotId slot) {
    return variableMatches(expressionVariable(expr), name, slot);
}

bool isPlainRowUniqueScan(const binder::BoundLabelScanOp& scan, const binder::BoundVarLenExpandOp& vle) {
    if (scan.variable != vle.src_variable)
        return false;
    if (scan.slot_id != binder::INVALID_SLOT_ID && vle.src_slot_id != binder::INVALID_SLOT_ID &&
        scan.slot_id != vle.src_slot_id)
        return false;
    // A plain label scan returns each matching vertex once. Index-value
    // variants can multiply a vertex when the provided value list repeats, so
    // this proof only accepts the binder's plain scan.
    return !scan.index_scan && !scan.index_scan_values && scan.index_id == 0 && scan.index_prop_ids.empty() &&
           scan.index_eq_values.empty() && !scan.index_lower && !scan.index_upper && scan.cost_cardinality_hint < 0.0;
}

bool uniqueIndexKeyIsNonNull(const LabelDef& label, const std::string& property_name) {
    for (const auto& property : label.properties) {
        if (property.name != property_name)
            continue;
        if (property.required)
            return true;
        return std::find(label.pk_prop_ids.begin(), label.pk_prop_ids.end(), property.id) != label.pk_prop_ids.end();
    }
    return false;
}

/// True when the group keys contain every column of a PUBLIC UNIQUE index on
/// `label_id` and each of those columns is guaranteed non-null (a required
/// property or a declared primary-key column).
bool groupKeysDetermineLabelViaNonNullUniqueIndex(const catalog::Catalog& catalog, LabelId label_id,
                                                  const std::unordered_set<std::string>& group_properties) {
    if (group_properties.empty())
        return false;
    const LabelDef* label = catalog.lookupLabel(label_id);
    if (label == nullptr)
        return false;
    for (const auto& index : label->indexes) {
        if (index.index_id == 0 || !index.unique || index.state != IndexState::PUBLIC ||
            !indexEncodingSupported(index) || index.accessors.empty())
            continue;
        bool covered = true;
        for (const auto& accessor : index.accessors) {
            if (group_properties.count(accessor.property_name) == 0 ||
                !uniqueIndexKeyIsNonNull(*label, accessor.property_name)) {
                covered = false;
                break;
            }
        }
        if (covered)
            return true;
    }
    return false;
}

} // namespace

std::optional<VarlenEndpointDistinctFact> analyzeVarlenEndpointDistinct(const binder::BoundAggregateOp& aggregate,
                                                                        const catalog::Catalog& catalog) {
    const auto* vle_holder = std::get_if<std::unique_ptr<binder::BoundVarLenExpandOp>>(&aggregate.child);
    if (vle_holder == nullptr || !*vle_holder)
        return std::nullopt;
    const binder::BoundVarLenExpandOp& vle = **vle_holder;
    if (!vle.prune_unique_endpoints || vle.src_variable.empty() || vle.dst_variable.empty() ||
        vle.src_variable == vle.dst_variable)
        return std::nullopt;
    const auto* scan = std::get_if<binder::BoundLabelScanOp>(&vle.child);
    if (scan == nullptr || !isPlainRowUniqueScan(*scan, vle))
        return std::nullopt;

    std::unordered_set<std::string> src_group_properties;
    std::unordered_set<std::string> dst_group_properties;
    for (const auto& group_key : aggregate.group_keys) {
        VariableCoordinate variable;
        std::string property_name;
        if (!groupKeyProperty(group_key, variable, property_name))
            continue;
        if (variableMatches(variable, vle.src_variable, vle.src_slot_id))
            src_group_properties.insert(property_name);
        else if (variableMatches(variable, vle.dst_variable, vle.dst_slot_id))
            dst_group_properties.insert(property_name);
    }

    const bool src_group_unique =
        scan->label_ids.size() == 1 &&
        groupKeysDetermineLabelViaNonNullUniqueIndex(catalog, scan->label_ids.front(), src_group_properties);
    const bool dst_group_unique =
        vle.dst_label_ids.size() == 1 &&
        groupKeysDetermineLabelViaNonNullUniqueIndex(catalog, vle.dst_label_ids.front(), dst_group_properties);
    if (!src_group_unique && !dst_group_unique)
        return std::nullopt;

    VarlenEndpointDistinctFact fact;
    for (size_t i = 0; i < aggregate.aggregates.size(); ++i) {
        const auto& item = aggregate.aggregates[i];
        if (!item.distinct || item.is_internal || item.arguments.size() != 1 || item.function_name != "count")
            continue;
        // Pruning replaces duplicate endpoint paths only per VLE input row.
        // One side being fixed by the group key, the other side is therefore
        // unique inside the group. Only the non-fixed (counted) side qualifies.
        if (expressionIsVariable(item.arguments[0], vle.src_variable, vle.src_slot_id) && dst_group_unique)
            fact.redundant_aggregate_indices.push_back(i);
        else if (expressionIsVariable(item.arguments[0], vle.dst_variable, vle.dst_slot_id) && src_group_unique)
            fact.redundant_aggregate_indices.push_back(i);
    }
    if (fact.redundant_aggregate_indices.empty())
        return std::nullopt;
    return fact;
}

} // namespace optimizer
} // namespace eugraph
