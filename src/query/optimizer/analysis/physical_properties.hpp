#pragma once

#include "query/optimizer/framework/cbo.hpp"
#include "query/optimizer/framework/log_prop.hpp"
#include "query/optimizer/framework/physical_expr.hpp"
#include "query/planner/slot_semantics.hpp"

#include <vector>

namespace eugraph {
namespace optimizer {

class Memo;
struct ChosenPlan;

struct InputPropResult {
    std::vector<OrderKey> order;
    bool possible = true;
};

/// Physical-property contract of one physical expression. Mirrors Columbia's
/// PHYS_OP::InputReqdProp / FindPhysProp, split out so lowering never has to
/// re-derive order semantics.
class PhysicalProperties {
public:
    /// Property required of input `input_no` when the operator must provide
    /// `required`. Materializations are merged by O_INPUTS separately; this
    /// covers the order dimension and its schema-possibility check.
    static InputPropResult inputReqdProp(const PhysicalExpr& phys, const PhysProp& required, int input_no,
                                         const LogProp& input_lp, const Memo& memo);

    /// Property the operator actually provides, given its inputs' properties.
    static PhysProp findPhysProp(const PhysicalExpr& phys, const std::vector<const PhysProp*>& input_props,
                                 const Memo& memo);

    /// Lowering-safe fallback after CBO extraction: when CBO selected the normal
    /// Sort candidate (e.g. a weak property key unresolved at cost time) whose
    /// chosen child already provides the exact or prefix order, mark it streaming.
    static void applyPostExtractSortFallback(ChosenPlan& plan, const Memo& memo);

    /// Return the TopN capacity for a prefix-streaming Sort candidate, or 0.0
    /// if the physical expression is not a TopN Sort.
    static double topNCapacity(const PhysicalExpr& phys);
};

} // namespace optimizer
} // namespace eugraph
