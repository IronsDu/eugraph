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

class IndexScanPhysicalOp : public PhysicalOperator {
public:
    enum class ScanMode {
        EQUALITY,
        PREFIX,
        RANGE
    };

    // Single-property constructor (backward compatible)
    IndexScanPhysicalOp(std::string variable, LabelId label_id, uint16_t prop_id, ScanMode mode,
                        PropertyValue search_value, std::optional<PropertyValue> range_end,
                        std::vector<binder::BoundType> output_types, IAsyncGraphDataStore& store,
                        std::shared_ptr<const GraphSchema> schema, size_t prefix_col = 0,
                        bool range_start_inclusive = false, bool range_end_inclusive = false);

    // Composite constructor
    IndexScanPhysicalOp(std::string variable, LabelId label_id, std::vector<uint16_t> prop_ids, ScanMode mode,
                        std::vector<PropertyValue> eq_values, std::optional<std::vector<PropertyValue>> range_start,
                        std::optional<std::vector<PropertyValue>> range_end,
                        std::vector<binder::BoundType> output_types, IAsyncGraphDataStore& store,
                        std::shared_ptr<const GraphSchema> schema, size_t prefix_col = 0,
                        bool range_start_inclusive = false, bool range_end_inclusive = false,
                        bool reverse_scan = false);

    // Index-id based composite constructor (new index table naming)
    IndexScanPhysicalOp(std::string variable, uint32_t index_id, std::vector<uint16_t> prop_ids, ScanMode mode,
                        std::vector<PropertyValue> eq_values, std::optional<std::vector<PropertyValue>> range_start,
                        std::optional<std::vector<PropertyValue>> range_end,
                        std::vector<binder::BoundType> output_types, IAsyncGraphDataStore& store,
                        std::shared_ptr<const GraphSchema> schema, size_t prefix_col = 0,
                        bool range_start_inclusive = false, bool range_end_inclusive = false,
                        bool reverse_scan = false);

    folly::coro::AsyncGenerator<DataChunk> executeChunk() override;
    std::string toString() const override;

    void explain(ExplainNode& node, const ExplainContext& ctx) const override;

private:
    /// 从 schema 中的 IndexDef 解析键分量方向（index_id_ == 0 的 legacy 表 = 全 ASC）。
    void resolveDirections();

    std::string variable_;
    LabelId label_id_;
    uint32_t index_id_ = 0;
    std::vector<uint16_t> prop_ids_;
    ScanMode mode_;
    std::vector<PropertyValue> eq_values_;                  // equality/prefix scan values
    size_t prefix_col_ = 0;                                 // PREFIX: raw component index
    std::optional<std::vector<PropertyValue>> range_start_; // range start (composite)
    std::optional<std::vector<PropertyValue>> range_end_;   // range end (composite or single)
    bool range_start_inclusive_ = false;
    bool range_end_inclusive_ = false;
    bool reverse_scan_ = false;
    /// 键分量方向（按 prop_ids_ 顺序；空 = 全 ASC）。
    IndexAccessorDirections directions_;
    std::vector<binder::BoundType> output_types_;
    IAsyncGraphDataStore& store_;
    std::shared_ptr<const GraphSchema> schema_;
    /// DROP 期间保护数据（RAII；只在 index_id_ != 0 且注册表存在时获取）。
    std::optional<IndexReadHandle> read_handle_;
};

} // namespace compute
} // namespace eugraph
