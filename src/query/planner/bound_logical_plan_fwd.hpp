#pragma once

#include "query/planner/logical_plan/operator/bound_call_op.hpp"
#include "query/planner/logical_plan/operator/bound_correlated_source_op.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_singleton_op.hpp"

#include <memory>
#include <variant>

namespace eugraph {
namespace binder {

struct BoundExpandOp;
struct BoundFilterOp;
struct BoundProjectOp;
struct BoundAggregateOp;
struct BoundSortOp;
struct BoundSkipOp;
struct BoundLimitOp;
struct BoundDistinctOp;
struct BoundCreateNodeOp;
struct BoundCreateEdgeOp;
struct BoundSetOp;
struct BoundRemoveOp;
struct BoundDeleteOp;
struct BoundPathBuildOp;
struct BoundVarLenExpandOp;
struct BoundBinaryJoinOp;
struct BoundLeftJoinOp;
struct BoundSemiJoinOp;
struct BoundUnwindOp;
struct BoundForeachOp;
struct BoundMergeOp;
struct BoundUnionOp;
struct BoundPatternComprehensionApplyOp;
struct BoundCallOp;
struct BoundPathCountOp;
struct BoundIndexJoinOp;
struct BoundIndexProbeOp;
struct BoundIndexProbeJoinOp;
struct BoundPatternComprehensionForkOp;

using BoundLogicalOperator =
    std::variant<BoundSingletonOp, BoundCorrelatedSourceOp, BoundScanOp, BoundLabelScanOp,
                 std::unique_ptr<BoundExpandOp>, std::unique_ptr<BoundFilterOp>, std::unique_ptr<BoundProjectOp>,
                 std::unique_ptr<BoundAggregateOp>, std::unique_ptr<BoundSortOp>, std::unique_ptr<BoundSkipOp>,
                 std::unique_ptr<BoundLimitOp>, std::unique_ptr<BoundDistinctOp>, std::unique_ptr<BoundCreateNodeOp>,
                 std::unique_ptr<BoundCreateEdgeOp>, std::unique_ptr<BoundSetOp>, std::unique_ptr<BoundRemoveOp>,
                 std::unique_ptr<BoundDeleteOp>, std::unique_ptr<BoundPathBuildOp>,
                 std::unique_ptr<BoundVarLenExpandOp>, std::unique_ptr<BoundBinaryJoinOp>,
                 std::unique_ptr<BoundLeftJoinOp>, std::unique_ptr<BoundSemiJoinOp>, std::unique_ptr<BoundUnwindOp>,
                 std::unique_ptr<BoundUnionOp>, std::unique_ptr<BoundMergeOp>,
                 std::unique_ptr<BoundPatternComprehensionApplyOp>, std::unique_ptr<BoundCallOp>,
                 // Appended last on purpose: the optimizer maps variant index to OptNodeType
                 // variant index -> OptNodeType positionally, so inserting an operator
                 // anywhere but the end silently shifts every later entry.
                 std::unique_ptr<BoundForeachOp>, std::unique_ptr<BoundPathCountOp>, std::unique_ptr<BoundIndexJoinOp>,
                 std::unique_ptr<BoundIndexProbeOp>, std::unique_ptr<BoundIndexProbeJoinOp>,
                 // Optimizer-produced shared-prefix fork (binder never creates it).
                 std::unique_ptr<BoundPatternComprehensionForkOp>>;

struct BoundLogicalPlan;

} // namespace binder
} // namespace eugraph
