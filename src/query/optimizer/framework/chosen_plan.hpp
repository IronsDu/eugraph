#pragma once

#include "query/optimizer/analysis/exists_probe.hpp"
#include "query/optimizer/analysis/materialization_req.hpp"
#include "query/optimizer/framework/cost_model.hpp"
#include "query/optimizer/framework/order_key.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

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
    ChosenPlan();
    ~ChosenPlan();
    ChosenPlan(ChosenPlan&&) noexcept;
    ChosenPlan& operator=(ChosenPlan&&) noexcept;
    ChosenPlan(const ChosenPlan&) = delete;
    ChosenPlan& operator=(const ChosenPlan&) = delete;

    PhysicalOpTag tag = PhysicalOpTag::NodeScan;
    /// HashJoin only: build side chosen by the optimizer (cost/memory model).
    bool build_left = false;
    /// VarLenExpand only: bounded shortestPath batch strategy chosen by the
    /// Impl rule (see PhysicalExpr::batch_shortest_path). Lowering forwards it.
    bool batch_shortest_path = false;
    /// ExistsProbe only: descriptor chosen by ImplExistsProbeRule.
    std::optional<ExistsProbeDesc> exists_probe;
    /// Order this physical plan already provides (index cursor order or Sort
    /// output). Empty = no order guarantee. Consumed by the Sort enforcer:
    /// a Sort whose child provides its keys does not need to sort/materialise.
    std::vector<OrderKey> provided_order;
    /// Sort only: the child already provides the requested keys, so lowering
    /// implements the Sort as a streaming window (or pass-through) instead of
    /// a heap/full sort. Computed by Memo::extractChosen from the child
    /// winner, never inferred in physical lowering.
    bool input_ordered = false;
    /// Sort only: child provides a prefix of the sort keys and lowering may
    /// stop it at the TopN heap boundary. Distinct from input_ordered (full
    /// order, streaming window).
    bool input_ordered_prefix = false;
    binder::BoundLogicalOperator op;
    std::vector<std::unique_ptr<ChosenPlan>> children;

    std::string enrich_variable;
    VarRequirements enrich_output;
};

} // namespace optimizer
} // namespace eugraph
