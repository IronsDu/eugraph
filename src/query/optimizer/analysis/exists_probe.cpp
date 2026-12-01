#include "query/optimizer/analysis/exists_probe.hpp"

#include "query/planner/logical_plan/operator/bound_correlated_source_op.hpp"
#include "query/planner/logical_plan/operator/bound_expand_op.hpp"

#include <algorithm>

namespace eugraph {
namespace optimizer {

std::optional<ExistsProbeDesc> analyzeExistsProbe(const binder::BoundSemiJoinOp& semi_join,
                                                  const binder::BoundLogicalOperator& right,
                                                  const binder::BoundLogicalOperator& right_child) {
    if (semi_join.correlation.size() != 1)
        return std::nullopt;

    const auto* expand_ptr = std::get_if<std::unique_ptr<binder::BoundExpandOp>>(&right);
    if (expand_ptr == nullptr || !*expand_ptr)
        return std::nullopt;
    const auto& expand = **expand_ptr;

    const bool anonymous_edge = expand.edge_variable.empty() || expand.edge_variable.starts_with("__anon_");
    const bool anonymous_dst = expand.dst_variable.empty() || expand.dst_variable.starts_with("__anon_");
    const auto* correlated_source = std::get_if<binder::BoundCorrelatedSourceOp>(&right_child);
    const bool src_is_correlated = correlated_source != nullptr &&
                                   std::find(correlated_source->variables.begin(), correlated_source->variables.end(),
                                             expand.src_variable) != correlated_source->variables.end();

    if (expand.edge_label_ids.size() != 1 || expand.all_edge_labels || expand.dst_label_ids.empty() ||
        expand.probe_bound_dst || !anonymous_edge || !anonymous_dst || !src_is_correlated) {
        return std::nullopt;
    }

    ExistsProbeDesc desc;
    desc.edge_label = expand.edge_label_ids.front();
    desc.dst_labels = expand.dst_label_ids;
    desc.direction = expand.direction;
    return desc;
}

} // namespace optimizer
} // namespace eugraph
