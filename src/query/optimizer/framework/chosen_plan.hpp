#pragma once

#include "query/optimizer/analysis/exists_probe.hpp"
#include "query/optimizer/analysis/materialization_req.hpp"
#include "query/optimizer/framework/cost_model.hpp"
// Full bound_logical_plan.hpp needed because ChosenPlan holds BoundLogicalOperator
// by value, which requires complete operator alternative types.
#include "query/planner/bound_logical_plan.hpp"

#include <memory>
#include <string>
#include <vector>

namespace eugraph {
namespace optimizer {

// ============================================================
// ChosenPlan — the CBO's chosen physical plan tree
//
// Produced by Memo::copyOut when the winner is a physical GroupExpr.
// Each node carries the PhysicalOpTag and the source logical operator
// data (cloned). Consumed by PhysicalPlanner::planChosen to build
// the executable PhysicalOperator tree.
//
// A null QueryOptimizer::optimize() result means CBO didn't produce a
// physical winner (e.g. no implementation rules fired for some group);
// the executor falls back to plan.root → planBound.
//
// Phase B additions for Enricher enforcers:
//   enrich_variable — non-empty when tag is VertexEnrich/EdgeEnrich/
//                     PathEnrich; names the variable being upgraded.
//   enrich_output   — the materializations the enforcer provides.
// ============================================================
struct ChosenPlan {
    PhysicalOpTag tag = PhysicalOpTag::NodeScan;
    /// HashJoin only: build side chosen by the optimizer (cost/memory model).
    bool build_left = false;
    /// VarLenExpand only: bounded shortestPath batch strategy chosen by the
    /// Impl rule (see PhysicalExpr::batch_shortest_path). Lowering forwards it.
    bool batch_shortest_path = false;
    /// ExistsProbe only: descriptor chosen by ImplExistsProbeRule.
    std::optional<ExistsProbeDesc> exists_probe;
    binder::BoundLogicalOperator op;
    std::vector<std::unique_ptr<ChosenPlan>> children;

    std::string enrich_variable;
    VarRequirements enrich_output;
};

} // namespace optimizer
} // namespace eugraph
