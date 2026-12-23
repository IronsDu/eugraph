#pragma once

#include "query/dataset/data_chunk.hpp"
#include "query/parser/ast.hpp"
#include "query/physical_plan/memory/memory_tracker.hpp"
#include "query/physical_plan/operator/correlated_source_physical_op.hpp"
#include "query/physical_plan/physical_operator_base.hpp"
#include "query/planner/bound_type.hpp"
#include "storage/data/i_async_graph_data_store.hpp"

#include <folly/container/F14Map.h>
#include <folly/coro/AsyncGenerator.h>

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace eugraph {
namespace compute {

/// A guarded, execution-only fast path for `EXISTS { (src)-[:R]->(dst:Label) }`
/// where the right side is exactly one correlated Expand with a single edge
/// label and destination labels. It checks the adjacency until the first
/// matching destination instead of materialising every edge.
struct ExistsProbeSpec {
    EdgeLabelId edge_label = 0;
    std::vector<LabelId> dst_labels;
    cypher::RelationshipDirection direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
};

/// Semi-join: emits rows from the left child that have at least one matching
/// row in the right (EXISTS) sub-plan. Correlated variable values are extracted
/// from left rows and injected into the right sub-plan's CorrelatedSource leaf.
class SemiJoinPhysicalOp : public PhysicalOperator {
public:
    SemiJoinPhysicalOp(std::unique_ptr<PhysicalOperator> left, std::unique_ptr<PhysicalOperator> right,
                       CorrelatedSourcePhysicalOp* correlated_source, std::vector<uint32_t> left_correlation_cols,
                       std::vector<uint32_t> right_correlation_cols, std::vector<binder::BoundType> right_corr_types,
                       bool anti = false, IAsyncGraphDataStore* store = nullptr,
                       std::optional<ExistsProbeSpec> exists_probe = std::nullopt, bool read_only = false);

    folly::coro::AsyncGenerator<DataChunk> executeChunk() override;
    std::string toString() const override {
        return anti_ ? "AntiSemiJoin" : "SemiJoin";
    }
    std::string profileDetails() const override;
    std::vector<const PhysicalOperator*> children() const override {
        return {left_.get(), right_.get()};
    }

    void deriveOutputLayout(const TupleSlotLayout&) override {
        // SemiJoin output = left columns only
        slot_layout_ = left_->slotLayout();
    }

    void explain(ExplainNode& node, const ExplainContext&) const override {
        node.operator_name = anti_ ? "AntiSemiJoin" : "SemiJoin";
        node.details.push_back("correlation_columns=" + std::to_string(left_correlation_cols_.size()));
        if (exists_probe_) {
            node.details.push_back("probe=exists");
            if (probe_memo_enabled_)
                node.details.push_back("probeMemo=1");
        }
    }

private:
    folly::coro::AsyncGenerator<DataChunk> executePerRow();
    folly::coro::AsyncGenerator<DataChunk> executeBatch(std::vector<Row> left_rows,
                                                        std::vector<binder::BoundTypeKind> left_kinds);
    folly::coro::Task<bool> probeExists(VertexId src);
    void rememberProbeResult(VertexId src, bool result);

    std::unique_ptr<PhysicalOperator> left_;
    std::unique_ptr<PhysicalOperator> right_;
    CorrelatedSourcePhysicalOp* correlated_source_;
    std::vector<uint32_t> left_correlation_cols_;
    std::vector<uint32_t> right_correlation_cols_;
    std::vector<binder::BoundType> right_corr_types_;
    bool anti_ = false;
    IAsyncGraphDataStore* store_ = nullptr;
    std::optional<ExistsProbeSpec> exists_probe_;
    bool probe_memo_enabled_ = false;
    bool probe_memo_growth_stopped_ = false;
    bool probe_memo_memory_ready_ = false;
    std::size_t probe_memo_max_entries_ = 0;
    folly::F14FastMap<VertexId, uint8_t> probe_memo_;
    MemoryReservation probe_memo_memory_;
    uint64_t probe_memo_hits_ = 0;
    uint64_t probe_memo_misses_ = 0;
};

} // namespace compute
} // namespace eugraph
