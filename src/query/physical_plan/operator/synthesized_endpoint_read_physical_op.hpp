#pragma once

#include "query/dataset/data_chunk.hpp"
#include "query/physical_plan/physical_operator_base.hpp"
#include "query/planner/bound_expression/bound_expression_fwd.hpp"
#include "query/planner/bound_type.hpp"
#include "query/planner/slot_id.hpp"
#include "storage/data/i_async_graph_data_store.hpp"

#include <folly/coro/AsyncGenerator.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace eugraph {
namespace compute {

/// Dedicated synthesized-entity load for `startNode(rels[i]).p` /
/// `endNode(rels[i]).p`: evaluates the list and index expressions itself and
/// loads the endpoint property. This avoids routing the subscript through a
/// generic function argument, which currently delivers the whole list.
class SynthesizedEndpointReadPhysicalOp : public PhysicalOperator {
public:
    struct Spec {
        binder::BoundExpression list_expr;
        binder::BoundExpression index_expr;
        bool start = true;
        std::vector<std::pair<LabelId, uint16_t>> candidates;
        std::string property_name;
        binder::BoundType output_type;
        std::string output_name;
        binder::SlotId output_slot = binder::INVALID_SLOT_ID;
    };

    SynthesizedEndpointReadPhysicalOp(std::vector<Spec> specs, IAsyncGraphDataStore& store, Schema input_schema,
                                      std::vector<binder::BoundType> input_types, TupleSlotLayout input_layout,
                                      Schema output_schema, std::vector<binder::BoundType> output_types,
                                      TupleSlotLayout output_layout, std::unique_ptr<PhysicalOperator> child);

    folly::coro::AsyncGenerator<DataChunk> executeChunk() override;
    void compileExpressions(const TupleSlotLayout& input_layout) override;
    std::string toString() const override;
    std::vector<const PhysicalOperator*> children() const override {
        return {child_.get()};
    }

private:
    std::vector<Spec> specs_;
    IAsyncGraphDataStore& store_;
    Schema input_schema_;
    std::vector<binder::BoundType> input_types_;
    TupleSlotLayout input_layout_;
    Schema output_schema_;
    std::vector<binder::BoundType> output_types_;
    TupleSlotLayout output_layout_;
    std::unique_ptr<PhysicalOperator> child_;
};

} // namespace compute
} // namespace eugraph
