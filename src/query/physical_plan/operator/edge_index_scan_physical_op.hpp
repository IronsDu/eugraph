#pragma once

#include "common/schema/graph_schema.hpp"
#include "common/types/graph_types.hpp"
#include "query/physical_plan/physical_operator_base.hpp"
#include "query/planner/bound_type.hpp"
#include "storage/data/i_async_graph_data_store.hpp"
#include "storage/index/index_runtime_registry.hpp"

#include <folly/coro/AsyncGenerator.h>

#include <cstdint>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace eugraph {
namespace compute {

class EdgeIndexScanPhysicalOp : public PhysicalOperator {
public:
    enum class ScanMode {
        EQUALITY,
        RANGE
    };

    // Single-property constructor
    EdgeIndexScanPhysicalOp(std::string src_var, std::string dst_var, std::string edge_var, EdgeLabelId label_id,
                            uint16_t prop_id, ScanMode mode, PropertyValue search_value,
                            std::optional<PropertyValue> range_end, std::vector<binder::BoundType> output_types,
                            IAsyncGraphDataStore& store, std::shared_ptr<const GraphSchema> schema,
                            uint32_t index_id = 0);

    // Composite constructor
    EdgeIndexScanPhysicalOp(std::string src_var, std::string dst_var, std::string edge_var, EdgeLabelId label_id,
                            std::vector<uint16_t> prop_ids, ScanMode mode, std::vector<PropertyValue> eq_values,
                            std::optional<std::vector<PropertyValue>> range_start,
                            std::optional<std::vector<PropertyValue>> range_end,
                            std::vector<binder::BoundType> output_types, IAsyncGraphDataStore& store,
                            std::shared_ptr<const GraphSchema> schema, uint32_t index_id = 0);

    folly::coro::AsyncGenerator<DataChunk> executeChunk() override;
    std::string toString() const override;

    void explain(ExplainNode& node, const ExplainContext& ctx) const override;

private:
    /// 从 schema 中的 edge IndexDef 解析键分量方向（index_id_ == 0 = 全 ASC）。
    void resolveDirections();

    std::string src_var_;
    std::string dst_var_;
    std::string edge_var_;
    EdgeLabelId label_id_;
    std::vector<uint16_t> prop_ids_;
    ScanMode mode_;
    std::vector<PropertyValue> eq_values_;
    std::optional<std::vector<PropertyValue>> range_start_;
    std::optional<std::vector<PropertyValue>> range_end_;
    std::vector<binder::BoundType> output_types_;
    IAsyncGraphDataStore& store_;
    std::shared_ptr<const GraphSchema> schema_;
    uint32_t index_id_ = 0;
    /// 键分量方向（按 prop_ids_ 顺序；空 = 全 ASC）。
    IndexAccessorDirections directions_;
    std::optional<IndexReadHandle> read_handle_;
};

} // namespace compute
} // namespace eugraph
