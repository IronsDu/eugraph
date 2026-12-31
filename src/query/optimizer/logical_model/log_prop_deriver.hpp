#pragma once

#include "common/types/graph_types.hpp"
#include "query/catalog/catalog.hpp"
#include "query/optimizer/framework/log_prop.hpp"
#include "query/parser/ast.hpp"
#include "query/planner/bound_expression/bound_expression_fwd.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"
#include "query/planner/bound_type.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_apply_op.hpp"

#include <string>
#include <vector>

namespace eugraph {
namespace optimizer {

// ============================================================
// LogPropDeriver — derives LogProp from a BoundLogicalOperator
//
// Concrete logical-model implementation backing
// LogicalOpDescriptor::derive_log_prop and derive_candidate_cardinality.
// ============================================================
class LogPropDeriver {
public:
    explicit LogPropDeriver(const catalog::Catalog* catalog) : catalog_(catalog) {}

    LogProp derive(const binder::BoundLogicalOperator& op, const std::vector<LogProp>& input_lps);

    /// Cardinality of a physical candidate: same operator semantics as
    /// derive(), but input cardinalities come from already-costed child
    /// winners (plan-dependent) instead of plan-independent group LogProps.
    double deriveCandidateCardinality(const binder::BoundLogicalOperator& op, const LogProp& group_lp,
                                      const std::vector<double>& input_cards) const;

    // Default constants used when catalog stats are unavailable (value 0)
    static constexpr double kDefaultVertexCount = 1000.0;
    static constexpr double kDefaultAvgOutDegree = 10.0;
    static constexpr double kDefaultSelectivity = 0.1;
    static constexpr double kIndexedSelectivity = 0.01;
    static constexpr double kIndexRangeSelectivity = 0.10;
    static constexpr double kRangeSelectivity = 0.3;
    static constexpr double kUnknownSelectivity = 0.5;

private:
    const catalog::Catalog* catalog_;

    LogProp deriveLabelScan(const binder::BoundLabelScanOp& op) const;
    LogProp deriveScan(const binder::BoundScanOp& op) const;
    LogProp deriveSingleton() const;
    LogProp deriveCorrelatedSource(const binder::BoundCorrelatedSourceOp& op) const;
    LogProp deriveExpand(const binder::BoundExpandOp& op, const LogProp& input) const;
    double estimateAvgOutDegree(const std::vector<EdgeLabelId>& edge_labels, const LogProp& input,
                                const std::string& src_var) const;
    double expandDegree(const std::vector<EdgeLabelId>& edge_labels, const LogProp& input,
                        const std::string& src_var) const;
    LogProp deriveVarLenExpand(const binder::BoundVarLenExpandOp& op, const LogProp& input) const;
    double estimateAnchoredVarLenRows(const binder::BoundVarLenExpandOp& op, double input_card,
                                      const LogProp& columns_source) const;
    LogProp deriveFilter(const binder::BoundFilterOp& op, const LogProp& input) const;
    LogProp deriveProject(const binder::BoundProjectOp& op, const LogProp& input) const;
    LogProp deriveAggregate(const binder::BoundAggregateOp& op, const LogProp& input) const;
    LogProp deriveSort(const binder::BoundSortOp& op, const LogProp& input) const;
    LogProp deriveLimit(const binder::BoundLimitOp& op, const LogProp& input) const;
    LogProp deriveSkip(const binder::BoundSkipOp& op, const LogProp& input) const;
    LogProp deriveDistinct(const LogProp& input) const;
    LogProp derivePathBuild(const binder::BoundPathBuildOp& op, const LogProp& input) const;
    LogProp deriveUnwind(const binder::BoundUnwindOp& op, const LogProp& input) const;
    LogProp deriveCall(const binder::BoundCallOp& op) const;
    LogProp deriveBinaryJoin(const binder::BoundBinaryJoinOp& op, const LogProp& left, const LogProp& right) const;
    LogProp deriveLeftJoin(const binder::BoundLeftJoinOp& op, const LogProp& left, const LogProp& right) const;
    LogProp deriveSemiJoin(const binder::BoundSemiJoinOp& op, const LogProp& left, const LogProp& right) const;
    LogProp derivePatternComprehensionApply(const binder::BoundPatternComprehensionApplyOp& op, const LogProp& left,
                                            const LogProp& /*right*/) const;
    LogProp deriveUnion(const binder::BoundUnionOp& op, const LogProp& left, const LogProp& right) const;
    LogProp deriveIndexProbe(const binder::BoundIndexProbeOp& op) const;
    LogProp deriveIndexJoin(const binder::BoundIndexJoinOp& op, const LogProp& left) const;
    LogProp deriveIndexProbeJoin(const binder::BoundIndexProbeJoinOp& op, const LogProp& anchor,
                                 const LogProp& probe_input) const;
    double estimateIndexProbeJoinRows(const binder::BoundIndexProbeJoinOp& op, const LogProp& columns_lp,
                                      double anchor_card, double probe_card) const;
    LogProp derivePassthrough(const LogProp& input) const;

    double estimateSelectivity(const binder::BoundExpression& pred, const LogProp& input) const;
    double estimatePropertyRefSelectivity(const binder::BoundPropertyRef& pref, const LogProp& input,
                                          bool equality) const;
};

} // namespace optimizer
} // namespace eugraph
