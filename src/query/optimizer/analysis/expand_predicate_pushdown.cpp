#include "query/optimizer/analysis/expand_predicate_pushdown.hpp"

#include "common/config/env_vars.hpp"
#include "query/catalog/catalog.hpp"
#include "query/optimizer/analysis/logical_plan_walk.hpp"
#include "query/planner/bound_expression/bound_binary_op.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_literal.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/bound_expression/bound_variable_ref.hpp"
#include "query/planner/bound_logical_plan.hpp"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace eugraph {
namespace optimizer {

namespace {

/// Below this estimated Expand output a per-edge destination property read is
/// pure overhead: the rows saved downstream are noise and Phase 1 still keeps
/// the upper Filter. Statistics-free plans skip the gate (unknown), and the
/// operator's runtime guard covers the remaining risk.
constexpr double kMinEstimatedExpandRows = 256.0;

bool envSwitchOn(const char* name) {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0')
        return false;
    return std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0 || std::strcmp(value, "TRUE") == 0;
}

bool planHasLeftJoin(const binder::BoundLogicalOperator& op) {
    if (std::holds_alternative<std::unique_ptr<binder::BoundLeftJoinOp>>(op))
        return true;
    bool found = false;
    forEachLogicalChild(op, [&](const binder::BoundLogicalOperator& child) {
        if (!found)
            found = planHasLeftJoin(child);
    });
    return found;
}

bool matchesBinding(const std::string& name, binder::SlotId slot, const std::string& candidate_name,
                    binder::SlotId candidate_slot) {
    // Slot identity is authoritative when both sides carry one (VariableId =
    // SlotId): a presentation name can be shadowed by a different binding.
    if (slot != binder::INVALID_SLOT_ID && candidate_slot != binder::INVALID_SLOT_ID)
        return slot == candidate_slot;
    return !name.empty() && name == candidate_name;
}

std::optional<PropertyValue> literalPropertyValue(const binder::BoundLiteral& literal) {
    if (const auto* v = std::get_if<bool>(&literal.value))
        return PropertyValue{*v};
    if (const auto* v = std::get_if<int64_t>(&literal.value))
        return PropertyValue{*v};
    if (const auto* v = std::get_if<double>(&literal.value))
        return PropertyValue{*v};
    return std::nullopt;
}

std::optional<PredicateCompare> predicateCompare(cypher::BinaryOperator op) {
    switch (op) {
    case cypher::BinaryOperator::EQ:
        return PredicateCompare::EQ;
    case cypher::BinaryOperator::LT:
        return PredicateCompare::LT;
    case cypher::BinaryOperator::LTE:
        return PredicateCompare::LTE;
    case cypher::BinaryOperator::GT:
        return PredicateCompare::GT;
    case cypher::BinaryOperator::GTE:
        return PredicateCompare::GTE;
    default:
        return std::nullopt;
    }
}

std::optional<cypher::BinaryOperator> reverseComparison(cypher::BinaryOperator op) {
    switch (op) {
    case cypher::BinaryOperator::EQ:
        return cypher::BinaryOperator::EQ;
    case cypher::BinaryOperator::LT:
        return cypher::BinaryOperator::GT;
    case cypher::BinaryOperator::LTE:
        return cypher::BinaryOperator::GTE;
    case cypher::BinaryOperator::GT:
        return cypher::BinaryOperator::LT;
    case cypher::BinaryOperator::GTE:
        return cypher::BinaryOperator::LTE;
    default:
        return std::nullopt;
    }
}

/// Scalar property kinds the operator knows how to compare. Temporal/string
/// values are deliberately excluded from Phase 1 (the descriptor carries only
/// int64/double/bool literals).
bool scalarComparableKind(binder::BoundTypeKind kind) {
    return kind == binder::BoundTypeKind::BOOL || kind == binder::BoundTypeKind::INT64 ||
           kind == binder::BoundTypeKind::DOUBLE;
}

bool literalMatchesKind(binder::BoundTypeKind kind, const PropertyValue& literal) {
    if (kind == binder::BoundTypeKind::BOOL)
        return std::holds_alternative<bool>(literal);
    if (kind == binder::BoundTypeKind::INT64 || kind == binder::BoundTypeKind::DOUBLE)
        return std::holds_alternative<int64_t>(literal) || std::holds_alternative<double>(literal);
    return false;
}

std::string objectVariable(const binder::BoundExpression& object, binder::SlotId* slot) {
    if (const auto* ref = std::get_if<binder::BoundColumnRef>(&object)) {
        *slot = ref->slot_id;
        return ref->name;
    }
    if (const auto* ref = std::get_if<binder::BoundVariableRef>(&object)) {
        *slot = binder::INVALID_SLOT_ID;
        return ref->name;
    }
    return {};
}

const binder::BoundPropertyRef* propertyRef(const binder::BoundExpression& expr) {
    const auto* ref = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&expr);
    if (ref == nullptr || !*ref)
        return nullptr;
    return ref->get();
}

struct PredicateGroup {
    std::string variable;
    binder::SlotId slot = binder::INVALID_SLOT_ID;
    std::string property_name;
    std::vector<std::pair<LabelId, uint16_t>> candidates;
    std::vector<PushedComparison> comparisons;
};

void addComparison(PredicateGroup& group, const PushedComparison& comparison) {
    if (std::find(group.comparisons.begin(), group.comparisons.end(), comparison) == group.comparisons.end())
        group.comparisons.push_back(comparison);
}

/// Parse one conjunct. Returns false for anything that is not exactly
/// `dst.property <comparison> literal` with scalar, type-consistent candidates.
bool parseConjunct(const binder::BoundExpression& conjunct, PredicateGroup& group) {
    const auto* bin = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&conjunct);
    if (bin == nullptr || !*bin)
        return false;

    cypher::BinaryOperator op = (*bin)->op;
    const binder::BoundPropertyRef* property = propertyRef((*bin)->left);
    const auto* literal = std::get_if<binder::BoundLiteral>(&(*bin)->right);
    if (property == nullptr || literal == nullptr) {
        // Accept `literal <op> property` too; the binder may keep the written
        // operand order, and the comparison is symmetric under reversal.
        property = propertyRef((*bin)->right);
        literal = std::get_if<binder::BoundLiteral>(&(*bin)->left);
        if (property == nullptr || literal == nullptr)
            return false;
        auto reversed = reverseComparison(op);
        if (!reversed)
            return false;
        op = *reversed;
    }

    auto comparison = predicateCompare(op);
    auto value = literalPropertyValue(*literal);
    if (!comparison || !value)
        return false;

    if (property->candidates.empty())
        return false;
    if (property->result_type.kind == binder::BoundTypeKind::ANY ||
        property->result_type.kind == binder::BoundTypeKind::NULL_TYPE)
        return false;

    const binder::BoundTypeKind kind = property->candidates.front().type.kind;
    if (!scalarComparableKind(kind) || !literalMatchesKind(kind, *value))
        return false;

    std::vector<std::pair<LabelId, uint16_t>> candidates;
    candidates.reserve(property->candidates.size());
    for (const auto& candidate : property->candidates) {
        if (candidate.type.kind != kind)
            return false;
        candidates.emplace_back(candidate.label_id, candidate.prop_id);
    }
    std::sort(candidates.begin(), candidates.end());
    candidates.erase(std::unique(candidates.begin(), candidates.end()), candidates.end());

    binder::SlotId slot = binder::INVALID_SLOT_ID;
    std::string variable = objectVariable(property->object, &slot);
    if (variable.empty())
        return false;

    group.variable = std::move(variable);
    group.slot = slot;
    group.property_name = property->property_name;
    group.candidates = std::move(candidates);
    group.comparisons.push_back(PushedComparison{*comparison, std::move(*value)});
    return true;
}

void splitAnd(const binder::BoundExpression& expr, std::vector<const binder::BoundExpression*>& conjuncts) {
    const auto* bin = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&expr);
    if (bin != nullptr && *bin && (*bin)->op == cypher::BinaryOperator::AND) {
        splitAnd((*bin)->left, conjuncts);
        splitAnd((*bin)->right, conjuncts);
        return;
    }
    conjuncts.push_back(&expr);
}

std::vector<PredicateGroup> parsePredicate(const binder::BoundExpression& predicate) {
    std::vector<const binder::BoundExpression*> conjuncts;
    splitAnd(predicate, conjuncts);

    std::vector<PredicateGroup> groups;
    for (const binder::BoundExpression* conjunct : conjuncts) {
        PredicateGroup parsed;
        if (!parseConjunct(*conjunct, parsed))
            continue;

        auto it = std::find_if(groups.begin(), groups.end(), [&](const PredicateGroup& existing) {
            return existing.variable == parsed.variable && existing.slot == parsed.slot &&
                   existing.candidates == parsed.candidates;
        });
        if (it == groups.end()) {
            groups.push_back(std::move(parsed));
        } else {
            for (const auto& comparison : parsed.comparisons)
                addComparison(*it, comparison);
        }
    }
    return groups;
}

/// A Project between the Filter and the Expand is safe only when it forwards
/// the binding unchanged (possibly under an alias). A computed column that
/// happens to share the Expand destination's name must not be treated as the
/// vertex.
std::optional<std::pair<std::string, binder::SlotId>> forwardedBinding(const binder::BoundProjectOp& project,
                                                                       const std::string& name, binder::SlotId slot) {
    for (const auto& item : project.items) {
        if (item.alias != name)
            continue;
        if (slot != binder::INVALID_SLOT_ID && item.slot != binder::INVALID_SLOT_ID && item.slot != slot)
            continue;
        if (const auto* ref = std::get_if<binder::BoundColumnRef>(&item.expr))
            return std::make_pair(ref->name, ref->slot_id);
        if (const auto* ref = std::get_if<binder::BoundVariableRef>(&item.expr))
            return std::make_pair(ref->name, binder::INVALID_SLOT_ID);
        return std::nullopt;
    }
    return std::nullopt;
}

/// Walk the only chain that preserves row multiplicity/semantics from a Filter
/// down to the first Expand: Filter, Sort, Distinct, and pure-forwarding
/// Project. Limit/Skip/Aggregate/joins/Apply/writes stop the walk.
const binder::BoundExpandOp* findExpandForBinding(const binder::BoundLogicalOperator& op, const std::string& name,
                                                  binder::SlotId slot) {
    if (const auto* expand = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(&op); expand != nullptr && *expand) {
        if (matchesBinding(name, slot, (*expand)->dst_variable, (*expand)->dst_slot_id))
            return expand->get();
        return nullptr;
    }
    if (const auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&op); filter != nullptr && *filter) {
        return findExpandForBinding((*filter)->child, name, slot);
    }
    if (const auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&op); sort != nullptr && *sort)
        return findExpandForBinding((*sort)->child, name, slot);
    if (const auto* distinct = std::get_if<std::unique_ptr<binder::BoundDistinctOp>>(&op);
        distinct != nullptr && *distinct) {
        return findExpandForBinding((*distinct)->child, name, slot);
    }
    if (const auto* project = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&op);
        project != nullptr && *project) {
        auto forwarded = forwardedBinding(**project, name, slot);
        if (!forwarded)
            return nullptr;
        return findExpandForBinding((*project)->child, forwarded->first, forwarded->second);
    }
    return nullptr;
}

/// Conservative output-binding test: true when the subtree can expose `name` /
/// `slot` to its parent. False positives only cost a missed pushdown; a false
/// negative would wrongly treat a bound destination as freshly introduced.
bool subtreeBinds(const binder::BoundLogicalOperator& op, const std::string& name, binder::SlotId slot) {
    bool found = false;
    std::visit(
        [&](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, binder::BoundScanOp> || std::is_same_v<T, binder::BoundLabelScanOp>) {
                found = matchesBinding(name, slot, value.variable, value.slot_id);
            } else if constexpr (std::is_same_v<T, binder::BoundCorrelatedSourceOp>) {
                for (size_t i = 0; i < value.variables.size() && !found; ++i) {
                    const binder::SlotId candidate_slot =
                        i < value.slot_ids.size() ? value.slot_ids[i] : binder::INVALID_SLOT_ID;
                    found = matchesBinding(name, slot, value.variables[i], candidate_slot);
                }
            } else if constexpr (std::is_same_v<T, binder::BoundUnwindOp>) {
                found = matchesBinding(name, slot, value.variable, value.variable_slot_id);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                if (value) {
                    found = matchesBinding(name, slot, value->dst_variable, value->dst_slot_id) ||
                            matchesBinding(name, slot, value->edge_variable, value->edge_slot_id);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                if (value) {
                    found = matchesBinding(name, slot, value->dst_variable, value->dst_slot_id) ||
                            matchesBinding(name, slot, value->edge_variable, value->edge_slot_id) ||
                            matchesBinding(name, slot, value->path_variable, value->path_slot_id);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                if (value) {
                    for (const auto& item : value->items) {
                        if (matchesBinding(name, slot, item.alias, item.slot)) {
                            found = true;
                            break;
                        }
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>>) {
                if (value) {
                    for (const auto& output : value->output_names) {
                        if (!name.empty() && output == name) {
                            found = true;
                            break;
                        }
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPathBuildOp>>) {
                if (value)
                    found = !name.empty() && value->path_variable == name;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexJoinOp>>) {
                if (value) {
                    found = !name.empty() && value->target_variable == name;
                    for (const auto& step : value->chain) {
                        if (found)
                            break;
                        found = (!name.empty() && (step.dst_variable == name || step.edge_variable == name));
                    }
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeJoinOp>>) {
                if (value) {
                    found = matchesBinding(name, slot, value->probe.target_variable, binder::INVALID_SLOT_ID) ||
                            matchesBinding(name, slot, value->probe.edge_variable, binder::INVALID_SLOT_ID);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeOp>>) {
                if (value) {
                    found = matchesBinding(name, slot, value->target_variable, binder::INVALID_SLOT_ID) ||
                            matchesBinding(name, slot, value->edge_variable, binder::INVALID_SLOT_ID);
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCallOp>>) {
                if (value) {
                    for (const auto& output : value->output_names) {
                        if (!name.empty() && output == name) {
                            found = true;
                            break;
                        }
                    }
                }
            }
        },
        op);
    if (found)
        return true;
    forEachLogicalChild(op, [&](const binder::BoundLogicalOperator& child) {
        if (!found)
            found = subtreeBinds(child, name, slot);
    });
    return found;
}

/// Coarse source cardinality from the logical subtree, used only for the
/// small-expansion gate. Returns 0 when the shape/catalog cannot answer.
double estimateSourceRows(const binder::BoundLogicalOperator& op, const catalog::Catalog& catalog) {
    if (const auto* scan = std::get_if<binder::BoundLabelScanOp>(&op)) {
        if (scan->label_ids.empty())
            return 0.0;
        double rows = 0.0;
        for (LabelId label : scan->label_ids) {
            const uint64_t count = catalog.getVertexCount(label);
            if (count == 0)
                return 0.0;
            rows += static_cast<double>(count);
        }
        return rows;
    }
    if (const auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&op); filter != nullptr && *filter)
        return estimateSourceRows((*filter)->child, catalog);
    if (const auto* project = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&op);
        project != nullptr && *project) {
        return estimateSourceRows((*project)->child, catalog);
    }
    if (const auto* sort = std::get_if<std::unique_ptr<binder::BoundSortOp>>(&op); sort != nullptr && *sort)
        return estimateSourceRows((*sort)->child, catalog);
    if (const auto* distinct = std::get_if<std::unique_ptr<binder::BoundDistinctOp>>(&op);
        distinct != nullptr && *distinct) {
        return estimateSourceRows((*distinct)->child, catalog);
    }
    return 0.0;
}

/// Estimate Expand output as source rows x average out-degree of the scanned
/// edge labels. 0 = unknown. Direction is ignored: the gate only needs an
/// order-of-magnitude minimum.
double estimateExpandRows(const binder::BoundExpandOp& expand, const catalog::Catalog& catalog) {
    const double source_rows = estimateSourceRows(expand.child, catalog);
    if (source_rows <= 0.0 || expand.edge_label_ids.empty())
        return 0.0;
    double degree = 0.0;
    for (EdgeLabelId label : expand.edge_label_ids) {
        const double avg = catalog.getAvgOutDegree(label);
        if (avg <= 0.0)
            return 0.0;
        degree += avg;
    }
    if (degree <= 0.0)
        return 0.0;
    return source_rows * degree;
}

bool strongerGroup(const PredicateGroup& candidate, const PredicateGroup& existing) {
    if (candidate.comparisons.size() != existing.comparisons.size())
        return candidate.comparisons.size() > existing.comparisons.size();
    return candidate.property_name < existing.property_name;
}

void mergeGroup(ExpandPushedPredicateMap& out, const binder::BoundExpandOp& expand, const PredicateGroup& group) {
    auto [it, inserted] = out.try_emplace(&expand);
    ExpandPushedPredicate& descriptor = it->second;
    if (inserted) {
        descriptor.dst_slot = expand.dst_slot_id;
        descriptor.property_name = group.property_name;
        descriptor.candidates = group.candidates;
        descriptor.comparisons = group.comparisons;
        return;
    }

    if (descriptor.candidates == group.candidates) {
        for (const auto& comparison : group.comparisons) {
            if (std::find(descriptor.comparisons.begin(), descriptor.comparisons.end(), comparison) ==
                descriptor.comparisons.end()) {
                descriptor.comparisons.push_back(comparison);
            }
        }
        return;
    }

    // Phase 1 keeps one property per Expand. Pick the more constrained
    // property deterministically; both choices are redundant with the Filter.
    PredicateGroup existing;
    existing.property_name = descriptor.property_name;
    existing.comparisons = descriptor.comparisons;
    if (strongerGroup(group, existing)) {
        descriptor.property_name = group.property_name;
        descriptor.candidates = group.candidates;
        descriptor.comparisons = group.comparisons;
    }
}

bool collectFilterGroups(const binder::BoundFilterOp& filter, ExpandPushedPredicateMap& out) {
    const std::vector<PredicateGroup> groups = parsePredicate(filter.predicate);
    if (groups.empty())
        return false;

    // One Filter may mention several destination properties. Choose one
    // descriptor per Expand (Phase 1 has a single candidate list), merging
    // comparisons that target the same property.
    std::unordered_map<const binder::BoundExpandOp*, PredicateGroup> per_expand;
    for (const auto& group : groups) {
        const binder::BoundExpandOp* expand = findExpandForBinding(filter.child, group.variable, group.slot);
        if (expand == nullptr)
            continue;
        // A destination already bound by the child is not the fresh endpoint
        // this strategy reads properties for.
        if (subtreeBinds(expand->child, expand->dst_variable, expand->dst_slot_id))
            continue;

        auto [it, inserted] = per_expand.try_emplace(expand, group);
        if (inserted)
            continue;
        if (it->second.candidates == group.candidates) {
            for (const auto& comparison : group.comparisons)
                addComparison(it->second, comparison);
        } else if (strongerGroup(group, it->second)) {
            it->second = group;
        }
    }

    for (const auto& [expand, group] : per_expand)
        mergeGroup(out, *expand, group);
    return !per_expand.empty();
}

} // namespace

ExpandPushedPredicateMap analyzeExpandPredicatePushdown(const binder::BoundLogicalOperator& root, bool read_only,
                                                        const catalog::Catalog* catalog) {
    ExpandPushedPredicateMap out;
    if (!read_only)
        return out;
    if (envSwitchOn(config::kEnvExpandPredicatePushdownOff))
        return out;
    // Optional/left joins change null-extension semantics. Be conservative for
    // the whole statement in Phase 1.
    if (planHasLeftJoin(root))
        return out;

    std::function<void(const binder::BoundLogicalOperator&)> visit = [&](const binder::BoundLogicalOperator& op) {
        if (const auto* filter = std::get_if<std::unique_ptr<binder::BoundFilterOp>>(&op);
            filter != nullptr && *filter) {
            collectFilterGroups(**filter, out);
        }
        forEachLogicalChild(op, visit);
    };
    visit(root);

    if (catalog != nullptr) {
        for (auto it = out.begin(); it != out.end();) {
            const double estimated_rows = estimateExpandRows(*it->first, *catalog);
            if (estimated_rows > 0.0 && estimated_rows < kMinEstimatedExpandRows)
                it = out.erase(it);
            else
                ++it;
        }
    }
    return out;
}

} // namespace optimizer
} // namespace eugraph
