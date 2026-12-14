#include "query/physical_plan/operator/synthesized_endpoint_read_physical_op.hpp"

#include "common/types/graph_types.hpp"
#include "query/evaluator/expression_evaluator.hpp"
#include "query/function/scalar/endpoint_ref_function.hpp"
#include "query/physical_plan/expression_compiler.hpp"
#include "query/physical_plan/operator/property_value_convert.hpp"

#include <unordered_map>
#include <unordered_set>

namespace eugraph {
namespace compute {

namespace {

bool endpointVertexId(const Value& value, bool start, VertexId& out) {
    if (std::holds_alternative<EdgeKey>(value)) {
        const auto& edge = std::get<EdgeKey>(value);
        out = start ? edge.src_id : edge.dst_id;
        return out != INVALID_VERTEX_ID;
    }
    if (std::holds_alternative<EdgeValuePtr>(value) && std::get<EdgeValuePtr>(value)) {
        const auto& edge = *std::get<EdgeValuePtr>(value);
        out = start ? edge.src_id : edge.dst_id;
        return out != INVALID_VERTEX_ID;
    }
    return false;
}

} // namespace

SynthesizedEndpointReadPhysicalOp::SynthesizedEndpointReadPhysicalOp(
    std::vector<Spec> specs, IAsyncGraphDataStore& store, Schema input_schema,
    std::vector<binder::BoundType> input_types, TupleSlotLayout input_layout, Schema output_schema,
    std::vector<binder::BoundType> output_types, TupleSlotLayout output_layout, std::unique_ptr<PhysicalOperator> child)
    : specs_(std::move(specs)), store_(store), input_schema_(std::move(input_schema)),
      input_types_(std::move(input_types)), input_layout_(std::move(input_layout)),
      output_schema_(std::move(output_schema)), output_types_(std::move(output_types)),
      output_layout_(std::move(output_layout)), child_(std::move(child)) {}

void SynthesizedEndpointReadPhysicalOp::compileExpressions(const TupleSlotLayout& input_layout) {
    ExpressionCompiler compiler(input_layout);
    for (auto& spec : specs_) {
        compiler.compile(spec.list_expr);
        compiler.compile(spec.index_expr);
    }
    input_layout_ = input_layout;
}

std::string SynthesizedEndpointReadPhysicalOp::toString() const {
    std::string s = "SynthesizedEndpointRead([";
    for (size_t i = 0; i < specs_.size(); ++i) {
        if (i)
            s += ",";
        s += specs_[i].property_name;
    }
    return s + "])";
}

folly::coro::AsyncGenerator<DataChunk> SynthesizedEndpointReadPhysicalOp::executeChunk() {
    auto child_gen = cancellable(child_->executeChunkTraced());
    ExpressionEvaluator evaluator(eval_ctx_);

    while (auto chunk = co_await child_gen.next()) {
        const size_t rows = chunk->numRows();
        evaluator.resetForChunk();

        DataChunk output;
        output.columns.reserve(input_schema_.size() + specs_.size());
        for (size_t c = 0; c < input_schema_.size(); ++c) {
            const Column& src = chunk->columns[c];
            if (src.isConstant()) {
                output.columns.push_back(Column::constant(src.getValue(0)));
                continue;
            }
            Column col = Column::flat(input_types_[c].kind, rows);
            for (size_t r = 0; r < rows; ++r)
                col.setValue(r, src.getValue(r));
            output.columns.push_back(std::move(col));
        }

        std::vector<Column> spec_values;
        spec_values.reserve(specs_.size());
        for (size_t s = 0; s < specs_.size(); ++s) {
            const auto& spec = specs_[s];
            Column list_col;
            Column index_col;
            evaluator.evaluate(spec.list_expr, *chunk, list_col);
            evaluator.evaluate(spec.index_expr, *chunk, index_col);

            std::vector<VertexId> row_ids(rows, INVALID_VERTEX_ID);
            std::vector<VertexId> ids;
            ids.reserve(rows);
            for (size_t r = 0; r < rows; ++r) {
                Value list_value = list_col.getValue(r);
                Value index_value = index_col.getValue(r);
                if (!std::holds_alternative<ListValuePtr>(list_value) || !std::holds_alternative<int64_t>(index_value))
                    continue;
                const auto& list = *std::get<ListValuePtr>(list_value);
                int64_t idx = std::get<int64_t>(index_value);
                if (idx < 0)
                    idx += static_cast<int64_t>(list.elements.size());
                if (idx < 0 || static_cast<size_t>(idx) >= list.elements.size())
                    continue;
                VertexId vid = INVALID_VERTEX_ID;
                if (endpointVertexId(list.elements[static_cast<size_t>(idx)].value, spec.start, vid)) {
                    row_ids[r] = vid;
                    ids.push_back(vid);
                }
            }

            std::sort(ids.begin(), ids.end());
            ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
            std::unordered_map<VertexId, ISyncGraphDataStore::VertexDataBatchEntry> data;
            if (!ids.empty()) {
                auto batch = co_await store_.batchGetVertexData(ids);
                for (size_t i = 0; i < ids.size() && i < batch.size(); ++i)
                    data.emplace(ids[i], std::move(batch[i]));
            }

            Column out = Column::flat(spec.output_type.kind, rows);
            for (size_t r = 0; r < rows; ++r) {
                const VertexId vid = row_ids[r];
                if (vid == INVALID_VERTEX_ID) {
                    out.setNull(r);
                    continue;
                }
                auto it = data.find(vid);
                if (it == data.end()) {
                    out.setNull(r);
                    continue;
                }
                bool found = false;
                Value value;
                for (const auto& [lid, pid] : spec.candidates) {
                    auto props_it = it->second.properties.find(lid);
                    if (props_it == it->second.properties.end() || pid >= props_it->second.size() ||
                        !props_it->second[pid].has_value())
                        continue;
                    value = propertyValueToValue(*props_it->second[pid]);
                    found = true;
                    break;
                }
                if (found)
                    out.setValue(r, value);
                else
                    out.setNull(r);
            }
            spec_values.push_back(std::move(out));
        }

        for (auto& col : spec_values)
            output.columns.push_back(std::move(col));
        output.count = rows;
        co_yield std::move(output);
    }
}

} // namespace compute
} // namespace eugraph
