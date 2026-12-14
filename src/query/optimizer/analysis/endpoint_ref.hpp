#pragma once

#include "common/types/graph_types.hpp"
#include "query/catalog/catalog.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"
#include "query/planner/bound_type.hpp"
#include "query/planner/slot_id.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace eugraph {
namespace optimizer {

struct EndpointCallInfo {
    bool start = true;
    std::string edge_variable;
    binder::SlotId edge_slot = binder::INVALID_SLOT_ID;
    binder::BoundType edge_type;
    std::shared_ptr<binder::BoundExpression> list_expr;
    std::shared_ptr<binder::BoundExpression> index_expr;
};

/// Match `startNode(r)` / `endNode(r)` and extract the edge argument.
bool endpointCallInfo(const binder::BoundExpression& expr, EndpointCallInfo& out);

/// One endpoint vertex property referenced as `startNode(r).p` /
/// `endNode(r).p`. Pure analysis fact: no slot is allocated here.
struct EndpointRefPropertyFact {
    bool start = true;
    bool dynamic = false;
    std::string property_name;
    /// All labels declaring the property. One entry -> flat LoadVertexProp;
    /// multiple -> LoadVertexPropCoalesce (same as ordinary weak properties).
    std::vector<std::pair<LabelId, uint16_t>> candidates;
    binder::BoundType type;
    /// Output column allocated by the endpoint pass itself (not the generic
    /// PE builder), so the load works across correlated-subplan boundaries.
    binder::SlotId prop_slot = binder::INVALID_SLOT_ID;
};

/// Endpoint references in one consumer's expressions.
///
/// Phase 1 covers Filter and Project consumers. A consumer may use one edge
/// variable; mixed edge variables fall back to the old prefetch path (the fact
/// is marked invalid) until a later phase adds per-edge grouping.
struct EndpointRefFact {
    const binder::BoundLogicalOperator* consumer = nullptr;
    std::string edge_variable;
    binder::SlotId edge_slot = binder::INVALID_SLOT_ID;
    binder::BoundType edge_type;
    std::shared_ptr<binder::BoundExpression> start_list_expr;
    std::shared_ptr<binder::BoundExpression> start_index_expr;
    std::shared_ptr<binder::BoundExpression> end_list_expr;
    std::shared_ptr<binder::BoundExpression> end_index_expr;
    std::vector<EndpointRefPropertyFact> properties;
    bool valid = true;
};

/// Collect pure endpoint-ref facts from Filter/Project expressions.
std::vector<EndpointRefFact> collectEndpointRefFacts(const binder::BoundLogicalOperator& root,
                                                     const catalog::Catalog* catalog);

} // namespace optimizer
} // namespace eugraph
