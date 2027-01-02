#pragma once

#include "query/optimizer/framework/order_key.hpp"
#include "query/optimizer/framework/physical_op_descriptor.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

#include <memory>
#include <vector>

namespace eugraph {
namespace optimizer {

// ============================================================
// ChosenPlan — the CBO's chosen physical plan tree
//
// Produced by Memo::extractChosen when the winner is a physical GroupExpr.
// Each node carries the PhysicalOpTag, the typed PhysicalOpPayload (chosen
// strategy descriptor), the provided sort order, and the source logical
// operator data (cloned). Consumed by PhysicalPlanner::planChosen to build
// the executable PhysicalOperator tree.
//
// A null QueryOptimizer::optimize() result means CBO didn't produce a
// physical winner (e.g. no implementation rules fired for some group);
// the executor falls back to plan.root → planBound.
// ============================================================
struct ChosenPlan {
    ChosenPlan();
    ~ChosenPlan();
    ChosenPlan(ChosenPlan&&) noexcept;
    ChosenPlan& operator=(ChosenPlan&&) noexcept;
    ChosenPlan(const ChosenPlan&) = delete;
    ChosenPlan& operator=(const ChosenPlan&) = delete;

    PhysicalOpTag tag = PhysicalOpTag::NodeScan;
    PhysicalOpPayload payload;
    /// Order this physical plan already provides (index cursor order or Sort
    /// output). Empty = no order guarantee.
    std::vector<OrderKey> provided_order;
    binder::BoundLogicalOperator op;
    std::vector<std::unique_ptr<ChosenPlan>> children;

    template <typename T> const T* payloadAs() const noexcept {
        return std::get_if<T>(&payload);
    }
    template <typename T> T* payloadAs() noexcept {
        return std::get_if<T>(&payload);
    }
};

} // namespace optimizer
} // namespace eugraph
