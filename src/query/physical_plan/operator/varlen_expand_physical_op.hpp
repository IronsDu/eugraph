#pragma once

#include "common/schema/graph_schema.hpp"
#include "common/types/graph_types.hpp"
#include "query/dataset/data_chunk.hpp"
#include "query/parser/ast.hpp"
#include "query/physical_plan/physical_operator_base.hpp"
#include "query/planner/bound_expression/bound_expression_fwd.hpp"
#include "query/planner/bound_type.hpp"
#include "storage/data/i_async_graph_data_store.hpp"

#include <folly/coro/AsyncGenerator.h>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace eugraph {
namespace compute {

struct EdgeVisitKey {
    EdgeId edge_id;

    bool operator==(const EdgeVisitKey& o) const noexcept {
        return edge_id == o.edge_id;
    }
};

struct EdgeVisitKeyHash {
    size_t operator()(const EdgeVisitKey& k) const noexcept {
        return std::hash<EdgeId>{}(k.edge_id);
    }
};

class VarLenExpandPhysicalOp : public PhysicalOperator {
public:
    ~VarLenExpandPhysicalOp() override;

    VarLenExpandPhysicalOp(
        std::string src_var, std::string dst_var, std::optional<std::vector<EdgeLabelId>> label_filters,
        cypher::RelationshipDirection direction, int64_t min_hops, int64_t max_hops, IAsyncGraphDataStore& store,
        Schema input_schema, std::vector<binder::BoundType> output_types, std::unique_ptr<PhysicalOperator> child,
        std::unordered_map<LabelId, std::vector<uint16_t>> /*dst_label_prop_ids*/ = {}, std::string path_var = {},
        std::string edge_var = {},
        std::unordered_map<EdgeLabelId, std::vector<std::pair<uint16_t, PropertyValue>>> edge_prop_filters = {},
        std::unordered_map<EdgeLabelId, std::vector<std::pair<uint16_t, std::shared_ptr<binder::BoundExpression>>>>
            edge_prop_filter_exprs = {},
        std::vector<LabelId> dst_label_ids = {}, bool dst_bound = false, int dst_col_idx = -1,
        bool edge_list_bound = false, int edge_list_col_idx = -1, std::string prev_edge_var = {},
        int prev_edge_col_idx = -1, bool dst_label_missing = false, uint32_t src_filter_index_id = 0,
        PropertyValue src_filter_value = {}, uint32_t dst_filter_index_id = 0, PropertyValue dst_filter_value = {},
        /// Optimizer direction descriptor (docs: varlen-direction-cbo-design.md):
        /// the child binds the traversal start (pattern destination) and the
        /// operator emits the canonical column order [reached(src), anchor(dst)]
        /// instead of [child..., reached]. Set only by the lowering of
        /// `BoundVarLenExpandOp::anchor_at_destination`; never decided here.
        bool anchored_output = false,
        /// Schema snapshot used only to resolve OR-filter probe index directions
        /// (physical consumes the index definition; it never selects the index).
        std::shared_ptr<const GraphSchema> schema = nullptr,
        /// Optimizer demand descriptor: path is consumed only by length(), so
        /// emit PathTopology without materialising full PathValue elements.
        bool path_topology_only = false,
        /// Optimizer demand descriptor: the unused anonymous edge-list column
        /// need not be materialised.
        bool edge_list_unused = false,
        /// Optimizer demand descriptor: in each input row emit every reachable
        /// endpoint once (relationship-uniqueness preserved) because the direct
        /// DISTINCT aggregate cannot observe duplicate traversal rows.
        bool prune_unique_endpoints = false,
        /// Optimizer descriptor: evaluate a top-level path-node predicate on
        /// the loop vertex during traversal and prune failing branches.
        std::shared_ptr<binder::BoundExpression> path_node_predicate = nullptr, uint32_t path_node_loop_column = 0,
        bool path_node_intermediate_only = false,
        /// Statement-level fact (PlanContext::read_only). Root-source adjacency
        /// prefetch may read adjacency ahead of the current row, so it is only
        /// enabled when the whole statement keeps one read-only snapshot.
        bool read_only = false)
        : src_var_(std::move(src_var)), dst_var_(std::move(dst_var)), label_filters_(std::move(label_filters)),
          direction_(direction), min_hops_(min_hops), max_hops_(max_hops), store_(store),
          input_schema_(std::move(input_schema)), output_types_(std::move(output_types)), child_(std::move(child)),
          path_var_(std::move(path_var)), edge_var_(std::move(edge_var)),
          edge_prop_filters_(std::move(edge_prop_filters)), edge_prop_filter_exprs_(std::move(edge_prop_filter_exprs)),
          dst_label_ids_(std::move(dst_label_ids)), dst_bound_(dst_bound), dst_col_idx_(dst_col_idx),
          edge_list_bound_(edge_list_bound), edge_list_col_idx_(edge_list_col_idx),
          prev_edge_var_(std::move(prev_edge_var)), prev_edge_col_idx_(prev_edge_col_idx),
          dst_label_missing_(dst_label_missing), src_filter_index_id_(src_filter_index_id),
          src_filter_value_(std::move(src_filter_value)), dst_filter_index_id_(dst_filter_index_id),
          dst_filter_value_(std::move(dst_filter_value)), anchored_output_(anchored_output), schema_(std::move(schema)),
          path_topology_only_(path_topology_only), edge_list_unused_(edge_list_unused),
          prune_unique_endpoints_(prune_unique_endpoints), path_node_predicate_(std::move(path_node_predicate)),
          path_node_loop_column_(path_node_loop_column), path_node_intermediate_only_(path_node_intermediate_only),
          read_only_(read_only) {
        for (size_t i = 0; i < input_schema_.size(); ++i) {
            if (input_schema_[i] == src_var_) {
                src_col_idx_ = static_cast<int>(i);
                break;
            }
        }
        if (dst_bound_ && dst_col_idx_ < 0) {
            for (size_t i = 0; i < input_schema_.size(); ++i) {
                if (input_schema_[i] == dst_var_) {
                    dst_col_idx_ = static_cast<int>(i);
                    break;
                }
            }
        }
        configureRootPrefetch();
    }

    folly::coro::AsyncGenerator<DataChunk> executeChunk() override;
    void compileExpressions(const TupleSlotLayout& input_layout) override;
    std::string toString() const override;
    std::string profileDetails() const override;
    std::vector<const PhysicalOperator*> children() const override {
        return {child_.get()};
    }

    void explain(ExplainNode& node, const ExplainContext& ctx) const override;

private:
    void configureRootPrefetch();

    std::string src_var_;
    std::string dst_var_;
    std::optional<std::vector<EdgeLabelId>> label_filters_;
    cypher::RelationshipDirection direction_;
    int64_t min_hops_;
    int64_t max_hops_;
    IAsyncGraphDataStore& store_;
    std::shared_ptr<const GraphSchema> schema_;
    Schema input_schema_;
    std::vector<binder::BoundType> output_types_;
    int src_col_idx_ = -1;
    std::unique_ptr<PhysicalOperator> child_;
    std::string path_var_;
    std::string edge_var_;
    // P3: per-edge-label property filter [{prop_id: expected_value}]
    std::unordered_map<EdgeLabelId, std::vector<std::pair<uint16_t, PropertyValue>>> edge_prop_filters_;
    std::unordered_map<EdgeLabelId, std::vector<std::pair<uint16_t, std::shared_ptr<binder::BoundExpression>>>>
        edge_prop_filter_exprs_;
    std::vector<LabelId> dst_label_ids_;
    bool dst_bound_ = false;
    int dst_col_idx_ = -1;
    bool edge_list_bound_ = false;
    int edge_list_col_idx_ = -1;
    std::string prev_edge_var_;
    int prev_edge_col_idx_ = -1;
    bool dst_label_missing_ = false;
    uint32_t src_filter_index_id_ = 0;
    PropertyValue src_filter_value_;
    uint32_t dst_filter_index_id_ = 0;
    PropertyValue dst_filter_value_;
    bool anchored_output_ = false;
    bool path_topology_only_ = false;
    bool edge_list_unused_ = false;
    bool prune_unique_endpoints_ = false;
    std::shared_ptr<binder::BoundExpression> path_node_predicate_;
    uint32_t path_node_loop_column_ = 0;
    bool path_node_intermediate_only_ = false;
    bool read_only_ = false;
    bool root_prefetch_enabled_ = false;
    size_t root_prefetch_batch_rows_ = 0;
    uint64_t root_prefetch_batches_ = 0;
    uint64_t root_prefetch_sources_ = 0;
};

} // namespace compute
} // namespace eugraph
