#pragma once

#include "query/optimizer/framework/cbo.hpp"
#include "query/optimizer/framework/log_prop.hpp"
#include "query/optimizer/framework/physical_expr.hpp"
#include "query/optimizer/framework/physical_op_descriptor.hpp"

#include <vector>

namespace eugraph {
namespace optimizer {

class Memo;
struct ChosenPlan;

/// Physical-property contract of physical operators (Columbia:
/// PHYS_OP::InputReqdProp / FindPhysProp). Lives in `optimizer/physical_model/`
/// and is wired into `PhysicalOpDescriptor` by `physical_op_registry.cpp`.
class PhysicalProperties {
public:
    /// Property required of input `input_no` when the operator must provide
    /// `required` (order dimension and schema-possibility check).
    static InputPropResult inputReqdProp(const PhysicalExpr& phys, const PhysProp& required, int input_no,
                                         const LogProp& input_lp, const Memo& memo);

    /// Property the operator actually provides, given its inputs' properties.
    static PhysProp findPhysProp(const PhysicalExpr& phys, const std::vector<const PhysProp*>& input_props,
                                 const Memo& memo);

    /// Post-extract hook for Sort: when CBO selected the Full Sort candidate
    /// (e.g. a weak property key unresolved at cost time) whose chosen child
    /// already provides the exact or prefix order, upgrade SortPayload::mode.
    static void applyPostExtractSortFallback(ChosenPlan& plan, const Memo& memo);

    /// Return the TopN capacity for a PrefixStreaming Sort candidate, or 0.0
    /// if the physical expression is not a PrefixStreaming TopN Sort.
    static double topNCapacity(const PhysicalExpr& phys);
};

} // namespace optimizer
} // namespace eugraph
