#pragma once

#include "query/optimizer/framework/physical_op_descriptor.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

#include <cstdint>

namespace eugraph {
namespace optimizer {

// ============================================================
// PhysicalExpr — physical operator descriptor in the Memo
//
// Carries the PhysicalOpTag (which physical operator to use), a typed
// PhysicalOpPayload for operator-specific physical strategies (e.g.
// HashBuildPayload, SortPayload, VarLenExpandPayload, ExistsProbeDesc),
// and a clone of the source logical operator (for logical data: label_ids,
// predicates, etc.).
//
// Implementation rules (rules/physical/*.cpp) produce GroupExprs whose
// phys_op_ field holds a PhysicalExpr. At extraction time, the winner's
// PhysicalExpr tree is extracted as a ChosenPlan.
// ============================================================
struct PhysicalExpr {
    PhysicalExpr();
    ~PhysicalExpr();
    PhysicalExpr(PhysicalExpr&&) noexcept;
    PhysicalExpr& operator=(PhysicalExpr&&) noexcept;
    PhysicalExpr(const PhysicalExpr&) = delete;
    PhysicalExpr& operator=(const PhysicalExpr&) = delete;

    PhysicalOpTag tag = PhysicalOpTag::NodeScan;
    PhysicalOpPayload payload;
    binder::BoundLogicalOperator source;

    template <typename T> const T* payloadAs() const noexcept {
        return std::get_if<T>(&payload);
    }
    template <typename T> T* payloadAs() noexcept {
        return std::get_if<T>(&payload);
    }
};

uint64_t hashPhysicalPayload(const PhysicalOpPayload& payload);
uint64_t hashPhysicalExpr(const PhysicalExpr& phys);
bool equalPhysicalExpr(const PhysicalExpr& a, const PhysicalExpr& b);
PhysicalExpr clonePhysicalExpr(const PhysicalExpr& src);

} // namespace optimizer
} // namespace eugraph
