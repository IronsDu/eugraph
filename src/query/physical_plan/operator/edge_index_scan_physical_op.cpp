#include "query/physical_plan/operator/edge_index_scan_physical_op.hpp"
#include "common/types/constants.hpp"
#include "common/types/graph_types.hpp"
#include "query/dataset/data_chunk.hpp"

#include <stdexcept>

namespace eugraph {
namespace compute {

// Single-property constructor
EdgeIndexScanPhysicalOp::EdgeIndexScanPhysicalOp(std::string src_var, std::string dst_var, std::string edge_var,
                                                 EdgeLabelId label_id, uint16_t prop_id, ScanMode mode,
                                                 PropertyValue search_value, std::optional<PropertyValue> range_end,
                                                 std::vector<binder::BoundType> output_types,
                                                 IAsyncGraphDataStore& store, std::shared_ptr<const GraphSchema> schema,
                                                 uint32_t index_id)
    : src_var_(std::move(src_var)), dst_var_(std::move(dst_var)), edge_var_(std::move(edge_var)), label_id_(label_id),
      prop_ids_({prop_id}), mode_(mode), eq_values_(), range_start_(std::nullopt), range_end_(std::nullopt),
      output_types_(std::move(output_types)), store_(store), schema_(std::move(schema)), index_id_(index_id) {
    if (mode == ScanMode::EQUALITY) {
        eq_values_.push_back(std::move(search_value));
    } else {
        range_start_ = std::vector<PropertyValue>{std::move(search_value)};
        if (range_end.has_value())
            range_end_ = std::vector<PropertyValue>{std::move(*range_end)};
    }
    resolveDirections();
}

// Composite constructor
EdgeIndexScanPhysicalOp::EdgeIndexScanPhysicalOp(std::string src_var, std::string dst_var, std::string edge_var,
                                                 EdgeLabelId label_id, std::vector<uint16_t> prop_ids, ScanMode mode,
                                                 std::vector<PropertyValue> eq_values,
                                                 std::optional<std::vector<PropertyValue>> range_start,
                                                 std::optional<std::vector<PropertyValue>> range_end,
                                                 std::vector<binder::BoundType> output_types,
                                                 IAsyncGraphDataStore& store, std::shared_ptr<const GraphSchema> schema,
                                                 uint32_t index_id)
    : src_var_(std::move(src_var)), dst_var_(std::move(dst_var)), edge_var_(std::move(edge_var)), label_id_(label_id),
      prop_ids_(std::move(prop_ids)), mode_(mode), eq_values_(std::move(eq_values)),
      range_start_(std::move(range_start)), range_end_(std::move(range_end)), output_types_(std::move(output_types)),
      store_(store), schema_(std::move(schema)), index_id_(index_id) {
    resolveDirections();
}

void EdgeIndexScanPhysicalOp::resolveDirections() {
    if (index_id_ == 0 || !schema_)
        return;
    for (const auto& [elid, elabel] : schema_->edge_labels) {
        (void)elid;
        for (const auto& idx : elabel.indexes) {
            if (idx.index_id != index_id_)
                continue;
            directions_.clear();
            directions_.reserve(idx.accessors.size());
            for (const auto& acc : idx.accessors)
                directions_.push_back(acc.ascending);
            return;
        }
    }
}

folly::coro::AsyncGenerator<DataChunk> EdgeIndexScanPhysicalOp::executeChunk() {
    if (index_id_ != 0) {
        if (auto* registry = store_.indexRegistry()) {
            read_handle_ = registry->acquireRead(index_id_);
            if (!read_handle_)
                throw std::runtime_error("edge index is being dropped (read admission failed)");
        }
    }
    std::vector<EdgeIndexScanEntry> scan_batch;
    folly::coro::AsyncGenerator<std::span<const EdgeIndexScanEntry>> gen;
    const bool single_ascending = directions_.empty() || directions_.front();
    if (mode_ == ScanMode::EQUALITY) {
        if (prop_ids_.size() == 1) {
            gen = cancellable(
                store_.scanEdgesByIndex(label_id_, prop_ids_[0], eq_values_[0], scan_batch, single_ascending));
        } else {
            gen = cancellable(
                store_.scanEdgesByIndexComposite(label_id_, prop_ids_, eq_values_, scan_batch, directions_));
        }
    } else {
        if (prop_ids_.size() == 1) {
            std::optional<PropertyValue> start;
            std::optional<PropertyValue> end;
            if (range_start_.has_value())
                start = (*range_start_)[0];
            if (range_end_.has_value())
                end = (*range_end_)[0];
            gen = cancellable(
                store_.scanEdgesByIndexRange(label_id_, prop_ids_[0], start, end, scan_batch, single_ascending));
        } else {
            gen = cancellable(store_.scanEdgesByIndexRangeComposite(label_id_, prop_ids_, range_start_, range_end_,
                                                                    scan_batch, directions_));
        }
    }

    while (auto batch = co_await gen.next()) {
        DataChunk chunk;
        chunk.setSchema(output_types_);
        chunk.reserve(batch->size());

        // The output columns are decided at plan time: the planner pushes the bound
        // variables in the order src? -> dst? -> edge?, skipping the unbound ones, so a
        // variable's column index shifts when an earlier one is absent (dst alone lands
        // in column 0). Which variables are bound is constant for the whole run, so the
        // dispatch below happens once per batch and no row loop carries a branch.
        //
        // Every output column comes from setSchema(), i.e. Column::flat with the kind the
        // planner gave the variable, so the typed write always applies.
        //
        // The column objects are re-read after every co_yield: `columns` is moved into
        // the yielded chunk, so pointers and references taken earlier must not be reused.
        if (!src_var_.empty() && !dst_var_.empty() && !edge_var_.empty()) {
            for (const auto& entry : *batch) {
                chunk.columns[0].setVertexRef(chunk.count, VertexRef{entry.src_id});
                chunk.columns[1].setVertexRef(chunk.count, VertexRef{entry.dst_id});
                chunk.columns[2].setEdgeKey(chunk.count,
                                            EdgeKey{entry.edge_id, entry.src_id, entry.dst_id, entry.label_id});
                ++chunk.count;
            }
        } else if (!src_var_.empty() && !dst_var_.empty()) {
            for (const auto& entry : *batch) {
                chunk.columns[0].setVertexRef(chunk.count, VertexRef{entry.src_id});
                chunk.columns[1].setVertexRef(chunk.count, VertexRef{entry.dst_id});
                ++chunk.count;
            }
        } else if (!src_var_.empty() && !edge_var_.empty()) {
            for (const auto& entry : *batch) {
                chunk.columns[0].setVertexRef(chunk.count, VertexRef{entry.src_id});
                chunk.columns[1].setEdgeKey(chunk.count,
                                            EdgeKey{entry.edge_id, entry.src_id, entry.dst_id, entry.label_id});
                ++chunk.count;
            }
        } else if (!dst_var_.empty() && !edge_var_.empty()) {
            for (const auto& entry : *batch) {
                chunk.columns[0].setVertexRef(chunk.count, VertexRef{entry.dst_id});
                chunk.columns[1].setEdgeKey(chunk.count,
                                            EdgeKey{entry.edge_id, entry.src_id, entry.dst_id, entry.label_id});
                ++chunk.count;
            }
        } else if (!src_var_.empty()) {
            for (const auto& entry : *batch) {
                chunk.columns[0].setVertexRef(chunk.count, VertexRef{entry.src_id});
                ++chunk.count;
            }
        } else if (!dst_var_.empty()) {
            for (const auto& entry : *batch) {
                chunk.columns[0].setVertexRef(chunk.count, VertexRef{entry.dst_id});
                ++chunk.count;
            }
        } else if (!edge_var_.empty()) {
            for (const auto& entry : *batch) {
                chunk.columns[0].setEdgeKey(chunk.count,
                                            EdgeKey{entry.edge_id, entry.src_id, entry.dst_id, entry.label_id});
                ++chunk.count;
            }
        }
        // No variable bound: nothing to write, the planner never produces this shape.
        if (chunk.count > 0) {
            co_yield std::move(chunk);
        }
    }
}

std::string EdgeIndexScanPhysicalOp::toString() const {
    std::string label_name = std::to_string(label_id_);
    auto it = schema_->labels.find(label_id_);
    if (it != schema_->labels.end()) {
        label_name = it->second.name;
    }
    std::string prop_list;
    if (it != schema_->labels.end()) {
        for (size_t i = 0; i < prop_ids_.size(); ++i) {
            if (i > 0)
                prop_list += ", ";
            bool found = false;
            for (const auto& pd : it->second.properties) {
                if (pd.id == prop_ids_[i]) {
                    prop_list += pd.name;
                    found = true;
                    break;
                }
            }
            if (!found)
                prop_list += std::to_string(prop_ids_[i]);
        }
    }
    return "EdgeIndexScan(src=" + src_var_ + ", dst=" + dst_var_ + ", edge=" + edge_var_ + ", label=" + label_name +
           ", props=[" + prop_list + "], " + (mode_ == ScanMode::EQUALITY ? "EQ" : "RANGE") + ")";
}

} // namespace compute
} // namespace eugraph

namespace eugraph {
namespace compute {

void EdgeIndexScanPhysicalOp::explain(ExplainNode& node, const ExplainContext& ctx) const {
    ExplainContext local = ctx;
    if (schema_ != nullptr)
        local.schema = schema_.get();
    node.operator_name = "EdgeIndexScan";
    node.details.push_back("src=" + explainVariableName(src_var_));
    node.details.push_back("dst=" + explainVariableName(dst_var_));
    if (!edge_var_.empty())
        node.details.push_back("edge=" + explainVariableName(edge_var_));
    node.details.push_back("label=" + explainEdgeLabelName(label_id_, local));
    if (!prop_ids_.empty())
        node.details.push_back("properties=[" + explainEdgePropertyList(label_id_, prop_ids_, local) + "]");
    node.details.push_back(std::string("mode=") + (mode_ == ScanMode::EQUALITY ? "eq" : "range"));
    if (schema_ != nullptr && label_id_ != INVALID_EDGE_LABEL_ID) {
        auto it = schema_->edge_labels.find(label_id_);
        if (it != schema_->edge_labels.end()) {
            for (const auto& idx : it->second.indexes) {
                if (idx.index_id == index_id_ && !idx.name.empty()) {
                    node.details.push_back("index=" + idx.name);
                    break;
                }
            }
        }
    }
}

} // namespace compute
} // namespace eugraph
