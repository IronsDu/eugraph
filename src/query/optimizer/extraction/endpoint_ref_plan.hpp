#pragma once

#include "query/optimizer/analysis/endpoint_ref.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"
#include "query/planner/slot_id.hpp"

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace eugraph {
namespace optimizer {

struct EndpointRefPlan {
    const binder::BoundLogicalOperator* consumer = nullptr;
    std::string edge_variable;
    binder::SlotId edge_slot = binder::INVALID_SLOT_ID;
    binder::BoundType edge_type;
    std::shared_ptr<binder::BoundExpression> start_list_expr;
    std::shared_ptr<binder::BoundExpression> start_index_expr;
    std::shared_ptr<binder::BoundExpression> end_list_expr;
    std::shared_ptr<binder::BoundExpression> end_index_expr;
    std::vector<EndpointRefPropertyFact> properties;

    binder::SlotId start_ref_slot = binder::INVALID_SLOT_ID;
    binder::SlotId end_ref_slot = binder::INVALID_SLOT_ID;
    std::string start_ref_name;
    std::string end_ref_name;
};

using EndpointRefPlans = std::unordered_map<const binder::BoundLogicalOperator*, EndpointRefPlan>;

/// Allocate internal slots for endpoint vertex/id columns. No plan shape is
/// changed here; lowering inserts the Project/ProjectionExtract pair.
EndpointRefPlans buildEndpointRefPlans(std::vector<EndpointRefFact> facts, binder::SlotAllocator& alloc);

/// Rewrite `startNode(r).p` / `endNode(r).p` to a property reference on the
/// internal endpoint column, and `startNode(r).id` / `endNode(r).id` to an
/// internal endpoint-id column. Must run before requirement collection so the
/// endpoint property becomes a normal PE demand.
void rewriteEndpointRefs(binder::BoundLogicalOperator& root, const EndpointRefPlans& plans);

} // namespace optimizer
} // namespace eugraph
