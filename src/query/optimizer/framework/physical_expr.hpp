#pragma once

#include "query/optimizer/analysis/exists_probe.hpp"
#include "query/optimizer/analysis/materialization_req.hpp"
#include "query/optimizer/framework/cost_model.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace eugraph {
namespace optimizer {

// ============================================================
// PhysicalExpr — physical operator descriptor in the Memo
//
// A lightweight sibling to BoundLogicalOperator. Carries the
// PhysicalOpTag (which physical operator to use) and a clone of the
// source logical operator (for data: label_ids, predicates, etc.).
//
// Fields specific to the topology/semantic split:
//   enrich_variable     — for Enricher ops, the variable being upgraded
//                         (e.g. VertexEnrich over variable "n"). Empty for
//                         all other tags.
//   output_mat          — materializations this operator PROVIDES in its
//                         output PhysProp (Enrichers declare theirs here).
//                         Used by O_INPUTS to assemble each input's
//                         provided PhysProp.
//   required_input_mat  — per-input materializations this operator
//                         REQUIRES from its child subplans. Each entry
//                         is indexed by child position (0, 1, ...) and
//                         compared against each child winner's output.
//                         Example: a Filter referencing n.name demands
//                         need_props[Person]={name} from its single input.
//
// Implementation rules (rules/impl/*.cpp) produce GroupExprs whose
// phys_op_ field holds a PhysicalExpr. At copyOut time, the winner's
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
    /// HashJoin only: which child feeds the hash table (build side). The
    /// optimizer picks it as part of the candidate (cost/memory), so lowering
    /// must not choose again.
    bool build_left = false;
    /// VarLenExpand only: shortestPath shares one forward BFS among rows that
    /// start at the same vertex (`batch` strategy). This is a physical
    /// descriptor, not a logical property: the Impl rule offers it for bounded
    /// shortest-path searches and lowering only forwards it. Pricing it against
    /// per-row bidirectional search needs source-NDV / degree statistics, so the
    /// second candidate and the cost comparison arrive with the P3 statistics.
    bool batch_shortest_path = false;
    /// Sort only: child must provide the Sort's order, so the operator is a
    /// streaming enforcer (no heap/full sort, local cost 0). The normal Sort
    /// candidate keeps this false and sorts an "any"-ordered child.
    bool sort_streaming = false;
    /// Sort only: child provides a prefix of the sort keys and the window is a
    /// TopN. The heap still sorts within the boundary, but may stop the ordered
    /// child once the incoming first key is strictly worse than the heap top.
    bool sort_prefix_streaming = false;
    /// Prefix-streaming candidate whose ordered child is guaranteed by an
    /// optimizer rule descriptor (ordered probe join forced to stream its
    /// probe). No second order-context search is needed.
    bool sort_prefix_unchecked = false;
    /// ExistsProbe only: edge/destination descriptor produced by the analysis
    /// and selected by ImplExistsProbeRule. Lowering forwards it; it must not
    /// re-derive it from the source shape.
    std::optional<ExistsProbeDesc> exists_probe;
    binder::BoundLogicalOperator source;

    // Enricher-only: target variable name.
    std::string enrich_variable;

    // Output materializations (what this op provides).
    VarRequirements output_mat;

    // Per-input required materializations. Index = child position.
    // Empty for leaf operators (no inputs).
    std::vector<VarRequirements> required_input_mat;
};

uint64_t hashPhysicalExpr(const PhysicalExpr& phys);
bool equalPhysicalExpr(const PhysicalExpr& a, const PhysicalExpr& b);
PhysicalExpr clonePhysicalExpr(const PhysicalExpr& src);

} // namespace optimizer
} // namespace eugraph
