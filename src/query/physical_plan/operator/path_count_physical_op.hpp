#pragma once

#include "query/parser/ast.hpp"
#include "query/physical_plan/physical_operator_base.hpp"
#include "storage/data/i_async_graph_data_store.hpp"

#include <cstdint>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

namespace eugraph {
namespace compute {

/// Counts the number of extensions of a fixed-length path without materialising
/// the final Expand rows. The original unlabeled shape traverses the final hop
/// OUT; a destination-anchored reversed 2-hop chain may expose an IN final hop.
///
/// Input is the prefix plan after N-1 hops (including its prefix uniqueness
/// filters). For the original unlabeled OUT shape, each prefix row has:
///
///   outdegree(current) - number of previous edges whose source == current
///
/// choices for the original OUT shape. The subtraction enforces relationship
/// uniqueness for the final edge. With a destination-label filter the optimizer
/// proves that the final edge-label set is disjoint from all previous edge
/// labels; no previous edge can then be reused, and the operator counts labeled
/// out/in-degree without the subtraction.
class PathCountPhysicalOp : public PhysicalOperator {
public:
    PathCountPhysicalOp(std::unique_ptr<PhysicalOperator> child, IAsyncGraphDataStore& store, uint32_t source_column,
                        std::vector<uint32_t> previous_edge_columns, std::vector<EdgeLabelId> edge_labels,
                        cypher::RelationshipDirection direction, std::vector<LabelId> dst_label_ids,
                        std::vector<std::string> dst_label_names, bool edge_reuse_impossible)
        : child_(std::move(child)), store_(store), source_column_(source_column),
          previous_edge_columns_(std::move(previous_edge_columns)), edge_labels_(std::move(edge_labels)),
          direction_(direction), dst_label_ids_(std::move(dst_label_ids)), dst_label_names_(std::move(dst_label_names)),
          edge_reuse_impossible_(edge_reuse_impossible) {}

    folly::coro::AsyncGenerator<DataChunk> executeChunk() override;

    std::string toString() const override {
        return "PathCount";
    }

    void explain(ExplainNode& node, const ExplainContext& ctx) const override;
    std::string profileDetails() const override;

    std::vector<const PhysicalOperator*> children() const override {
        return {child_.get()};
    }

private:
    std::unique_ptr<PhysicalOperator> child_;
    IAsyncGraphDataStore& store_;
    uint32_t source_column_;
    std::vector<uint32_t> previous_edge_columns_;
    std::vector<EdgeLabelId> edge_labels_;
    cypher::RelationshipDirection direction_ = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    std::vector<LabelId> dst_label_ids_;
    std::vector<std::string> dst_label_names_;
    bool edge_reuse_impossible_ = false;
    size_t cache_limit_ = 0;
    uint64_t degree_cache_hits_ = 0;
    uint64_t degree_cache_misses_ = 0;
    uint64_t label_cache_hits_ = 0;
    uint64_t label_cache_misses_ = 0;
    size_t degree_cache_entries_ = 0;
    size_t label_cache_entries_ = 0;
};

} // namespace compute
} // namespace eugraph
