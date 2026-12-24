#include "query/optimizer/analysis/fixed_path_count.hpp"

#include "common/config/path_count_cache.hpp"
#include "query/catalog/catalog.hpp"
#include "query/optimizer/framework/log_prop.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/logical_plan/operator/bound_index_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_index_probe_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_index_probe_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_varlen_expand_op.hpp"

#include <algorithm>
#include <cstdint>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>

namespace eugraph {
namespace optimizer {

namespace {

/// A labeled PathCount only pays off when the final hop's source and
/// destination label working sets fit the configured bounded degree/label
/// caches. A broad label (for example Comment at SF10: 21.8M vertices) would
/// force per-edge label misses; the ordinary Expand keeps its chunk-batched
/// label filter and is faster. The label membership cache also sees
/// non-matching neighbours of the final edge label, so this is a cache-fit
/// heuristic, not a guarantee; it is an eligibility guard, not a semantic
/// condition.
bool labeledEndpointCachesCanFit(Memo& memo, const binder::BoundExpandOp& final, GroupId prefix_group) {
    const catalog::Catalog* catalog = memo.getCatalog();
    if (catalog == nullptr)
        return false;
    const std::size_t cache_limit = config::pathCountCacheEntryLimit();
    if (cache_limit == 0)
        return false;

    uint64_t dst_rows = 0;
    for (LabelId label : final.dst_label_ids) {
        const uint64_t rows = catalog->getVertexCount(label);
        if (rows == 0)
            return false;
        dst_rows += rows;
    }
    if (dst_rows == 0 || dst_rows > cache_limit)
        return false;

    const LogProp& prefix_lp = memo.getGroup(prefix_group).getLogProp(memo, memo.getCatalog());
    const auto src_col = std::find_if(prefix_lp.columns.begin(), prefix_lp.columns.end(),
                                      [&](const ColumnInfo& column) { return column.variable == final.src_variable; });
    if (src_col == prefix_lp.columns.end() || src_col->label_ids.empty())
        return false;
    uint64_t src_rows = 0;
    for (LabelId label : src_col->label_ids) {
        const uint64_t rows = catalog->getVertexCount(label);
        if (rows == 0)
            return false;
        src_rows += rows;
    }
    return src_rows > 0 && src_rows <= cache_limit;
}

/// Every previous edge of the pattern must be bound by an explicit label set
/// disjoint from the final edge labels. A memo group is an OR over
/// alternatives; each expression is an AND over its child groups. The proof
/// therefore checks every alternative: a target edge must be produced by a
/// known edge-producing operator with a safe label set, or forwarded through a
/// child/Projection. Unknown producers are rejected instead of assuming all
/// alternatives preserve the label constraint.
class PreviousEdgeLabelProof {
public:
    PreviousEdgeLabelProof(Memo& memo, const std::unordered_set<EdgeLabelId>& final_labels)
        : memo_(memo), final_labels_(final_labels) {}

    bool prove(GroupId prefix_group, const std::string& target) {
        return groupSafe(prefix_group, target);
    }

private:
    bool labelsExplicitAndDisjoint(const std::vector<EdgeLabelId>& labels, bool all_edge_labels = false) const {
        if (all_edge_labels || labels.empty())
            return false;
        for (EdgeLabelId label : labels) {
            if (final_labels_.count(label) != 0)
                return false;
        }
        return true;
    }

    bool groupOutputs(GroupId group_id, const std::string& target) {
        const LogProp& lp = memo_.getGroup(group_id).getLogProp(memo_, memo_.getCatalog());
        return std::any_of(lp.columns.begin(), lp.columns.end(),
                           [&](const ColumnInfo& column) { return column.variable == target; });
    }

    bool projectForwardsTarget(const binder::BoundProjectOp& project, const std::string& target) const {
        for (const auto& item : project.items) {
            if (item.alias != target)
                continue;
            const auto* ref = std::get_if<binder::BoundColumnRef>(&item.expr);
            if (ref == nullptr || ref->name != target)
                return false;
            if (ref->slot_id != binder::INVALID_SLOT_ID && item.slot != binder::INVALID_SLOT_ID &&
                ref->slot_id != item.slot)
                return false;
            return true;
        }
        return false;
    }

    bool exprSafe(GroupExpr& expr, const std::string& target) {
        bool direct = false;
        bool direct_safe = true;
        std::visit(
            [&](const auto& value) {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                    if (!value || value->edge_variable != target)
                        return;
                    direct = true;
                    direct_safe = labelsExplicitAndDisjoint(value->edge_label_ids, value->all_edge_labels);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeOp>>) {
                    if (!value || value->edge_variable != target)
                        return;
                    direct = true;
                    direct_safe = labelsExplicitAndDisjoint(value->edge_label_ids);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeJoinOp>>) {
                    if (!value || value->probe.edge_variable != target)
                        return;
                    direct = true;
                    direct_safe = labelsExplicitAndDisjoint(value->probe.edge_label_ids);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexJoinOp>>) {
                    if (!value)
                        return;
                    for (const auto& step : value->chain) {
                        if (step.edge_variable != target)
                            continue;
                        direct = true;
                        direct_safe = direct_safe && labelsExplicitAndDisjoint(step.edge_label_ids);
                    }
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                    if (!value || value->edge_variable != target)
                        return;
                    direct = true;
                    // A VLE edge variable may be a multi-hop/list value; keep the
                    // regular Expand/Filter plan rather than risk an unchecked label.
                    direct_safe = false;
                }
            },
            expr.op);
        if (direct && !direct_safe)
            return false;

        const auto* project = std::get_if<std::unique_ptr<binder::BoundProjectOp>>(&expr.op);
        if (project != nullptr && *project && !projectForwardsTarget(**project, target))
            return false;

        bool saw_child = false;
        for (GroupId child : expr.child_groups) {
            if (!groupOutputs(child, target))
                continue;
            saw_child = true;
            if (!groupSafe(child, target))
                return false;
        }
        if (direct)
            return true;
        return saw_child;
    }

    bool groupSafe(GroupId group_id, const std::string& target) {
        auto& states = states_[group_id];
        auto state = states.find(target);
        if (state != states.end())
            return state->second == 2;
        if (!groupOutputs(group_id, target)) {
            states[target] = 3;
            return false;
        }
        states[target] = 1;
        Group& group = memo_.getGroup(group_id);
        bool safe = !group.logical_exprs.empty();
        for (ExprId expr_id : group.logical_exprs) {
            if (!exprSafe(memo_.getExpr(expr_id), target)) {
                safe = false;
                break;
            }
        }
        states[target] = safe ? 2 : 3;
        return safe;
    }

    Memo& memo_;
    const std::unordered_set<EdgeLabelId>& final_labels_;
    // 1 = visiting, 2 = safe, 3 = unsafe. Visiting is treated as unsafe so a
    // cyclic memo graph falls back to the regular plan.
    std::unordered_map<GroupId, std::unordered_map<std::string, uint8_t>> states_;
};

} // namespace

bool isTransparentPathCountProjection(const binder::BoundProjectOp& project) {
    for (const auto& item : project.items) {
        const auto* ref = std::get_if<binder::BoundColumnRef>(&item.expr);
        if (ref == nullptr || item.alias != ref->name)
            return false;
        if (ref->slot_id != binder::INVALID_SLOT_ID && item.slot != binder::INVALID_SLOT_ID &&
            ref->slot_id != item.slot)
            return false;
    }
    return true;
}

std::optional<FixedPathCountFact> analyzeFixedPathCount(Memo& memo, GroupExpr& final_expand_expr,
                                                        const std::vector<std::string>& edge_variables) {
    const auto* holder = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(&final_expand_expr.op);
    if (holder == nullptr || !*holder || final_expand_expr.child_groups.size() != 1)
        return std::nullopt;
    const binder::BoundExpandOp& final = **holder;
    if (final.edge_variable.empty() || edge_variables.size() < 2)
        return std::nullopt;
    if (final.direction != cypher::RelationshipDirection::LEFT_TO_RIGHT &&
        final.direction != cypher::RelationshipDirection::RIGHT_TO_LEFT)
        return std::nullopt;
    const bool reverse = final.direction == cypher::RelationshipDirection::RIGHT_TO_LEFT;
    if (reverse) {
        // The first increment supports a reversed 2-hop chain. Longer reversed
        // chains need their prefix-uniqueness filters reversed as well; keep
        // that shape on the regular plan.
        if (edge_variables.size() != 2 ||
            (edge_variables[0] != final.edge_variable && edge_variables[1] != final.edge_variable))
            return std::nullopt;
        if (final.dst_label_ids.empty())
            return std::nullopt;
    } else if (edge_variables.back() != final.edge_variable) {
        return std::nullopt;
    }

    std::vector<std::string> previous_edge_variables;
    for (const auto& name : edge_variables) {
        if (name != final.edge_variable)
            previous_edge_variables.push_back(name);
    }
    if (previous_edge_variables.empty() || previous_edge_variables.size() + 1 != edge_variables.size())
        return std::nullopt;

    // The pre-existing PathCount shape (no destination label constraint) is
    // always eligible; PathCountPhysicalOp subtracts reused previous edges.
    if (final.dst_label_ids.empty()) {
        FixedPathCountFact fact;
        fact.final_expand = &final;
        fact.prefix_group = final_expand_expr.child_groups.front();
        fact.previous_edge_variables = std::move(previous_edge_variables);
        fact.final_edge_label_ids = final.edge_label_ids;
        fact.final_direction = final.direction;
        return fact;
    }

    // A labeled final hop needs a proof that no previous edge can be reused:
    // the final edge-label set must be explicit and disjoint from every
    // previous hop's edge-label set.
    if (final.all_edge_labels || final.edge_label_ids.empty())
        return std::nullopt;
    if (!labeledEndpointCachesCanFit(memo, final, final_expand_expr.child_groups.front()))
        return std::nullopt;

    const std::unordered_set<EdgeLabelId> final_labels(final.edge_label_ids.begin(), final.edge_label_ids.end());
    PreviousEdgeLabelProof proof(memo, final_labels);
    for (const auto& name : previous_edge_variables) {
        if (!proof.prove(final_expand_expr.child_groups.front(), name))
            return std::nullopt;
    }

    FixedPathCountFact fact;
    fact.final_expand = &final;
    fact.prefix_group = final_expand_expr.child_groups.front();
    fact.previous_edge_variables = std::move(previous_edge_variables);
    fact.final_dst_label_ids = final.dst_label_ids;
    fact.final_edge_label_ids = final.edge_label_ids;
    fact.final_direction = final.direction;
    fact.edge_reuse_impossible = true;
    return fact;
}

} // namespace optimizer
} // namespace eugraph
