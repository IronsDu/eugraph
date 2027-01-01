#pragma once

#include "common/types/graph_types.hpp"
#include "query/dataset/data_chunk.hpp"
#include "query/physical_plan/physical_operator_base.hpp"
#include "query/planner/bound_type.hpp"
#include "query/planner/slot_id.hpp"
#include "storage/data/i_async_graph_data_store.hpp"

#include <folly/container/F14Map.h>
#include <folly/coro/AsyncGenerator.h>

#include <atomic>

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <vector>

namespace eugraph {
namespace compute {

/// Specification of a single output column produced by ProjectionExtractPhysicalOp.
///
/// The operator's output schema is exactly the list of ColumnSpec handed to it.
/// Each spec carries enough information to produce its column independently:
/// either by copying an upstream column (Passthrough), by issuing storage I/O
/// for a single property or label set, by mapping an edge label id to its name,
/// or by constructing a full semantic object (VertexValue/EdgeValue) when the
/// downstream consumer requires the entire entity.
struct ColumnSpec {
    enum class Kind : uint8_t {
        /// Copy upstream column verbatim. Used for variables that downstream
        /// references by their topology/semantic form already present upstream
        /// (e.g. an intermediate variable kept alive across multiple MATCHes).
        Passthrough,
        /// Load a single vertex property via store.getVertexProperty.
        LoadVertexProp,
        /// Load a single edge property via store.getEdgeProperty.
        LoadEdgeProp,
        /// Load vertex labels and materialize as List<String>. Triggered by
        /// labels(n) or by n::Label expressions.
        LoadVertexLabels,
        /// Map edge's label_id to its name via in-memory label dictionary.
        /// No storage I/O. Triggered by type(r).
        LoadEdgeType,
        /// Construct a full VertexValue (labels + all properties). Triggered
        /// by RETURN n, SET/REMOVE convenience mode, BoundDynamicPropertyRef.
        ConstructVertex,
        /// Construct a full EdgeValue (properties). Triggered by RETURN r,
        /// BoundDynamicPropertyRef on edges.
        ConstructEdge,
        /// Coalesced flat property column over several vertex labels.
        /// Candidates are fetched per label; returns a scalar when only one
        /// present label has the property, or a list when several do.
        /// Avoids constructing a VertexValue.
        LoadVertexPropCoalesce,
    };

    Kind kind = Kind::Passthrough;
    std::string output_name;
    binder::BoundType output_type;
    /// Upstream column index from which VertexRef/VertexValue/EdgeKey/EdgeValue
    /// is read. For Passthrough, the column is copied directly.
    size_t source_col = 0;
    /// Logical slot id for the OUTPUT column. Set by dispatchProjectionExtract
    /// so that downstream BoundColumnRef(slot_id) can resolve via TupleSlotLayout
    /// without depending on column_index corrections.
    binder::SlotId slot_id = binder::INVALID_SLOT_ID;
    /// Label id for LoadVertexProp / ConstructVertex.
    LabelId label_id = INVALID_LABEL_ID;
    /// Edge label id for LoadEdgeProp / LoadEdgeType / ConstructEdge.
    EdgeLabelId edge_label_id = INVALID_EDGE_LABEL_ID;
    /// Property id for LoadVertexProp / LoadEdgeProp.
    uint16_t prop_id = 0;
    /// Candidates for LoadVertexPropCoalesce.
    std::vector<std::pair<LabelId, uint16_t>> coalesce_candidates;
    /// Property name for LoadVertexPropCoalesce (conflict diagnostics).
    std::string property_name;
    /// Non-empty: the coalesce prefetch also loads labels in the same prefix
    /// scan and rows lacking any of them are dropped (deferred destination
    /// label filter; see docs/query/engine/operators/projection.md).
    std::vector<LabelId> required_labels;
};

/// Unified schema-reshaping operator that loads vertex/edge properties and
/// labels on demand per downstream requirements.
///
/// The operator takes a child producing topology columns (VertexRef, EdgeKey,
/// or already-upgraded VertexValue/EdgeValue) and outputs exactly the columns
/// described by its specs_. This is the physical realization of the Project
/// semantic described in docs/query/engine/operators/projection.md: the
/// output schema is the downstream requirement, with each column sourced from
/// either passthrough, per-property storage I/O, label/type name lookup, or
/// full-entity construction.
class ProjectionExtractPhysicalOp : public PhysicalOperator {
public:
    ProjectionExtractPhysicalOp(std::vector<ColumnSpec> specs, IAsyncGraphDataStore& store,
                                std::unordered_map<LabelId, std::string> vertex_label_names,
                                std::unordered_map<EdgeLabelId, std::string> edge_label_names, Schema input_schema,
                                std::vector<binder::BoundType> output_types, std::unique_ptr<PhysicalOperator> child,
                                LabelId anon_label_id = INVALID_LABEL_ID,
                                std::unordered_map<EdgeLabelId, std::size_t> edge_prop_counts = {})
        : specs_(std::move(specs)), store_(store), vertex_label_names_(std::move(vertex_label_names)),
          edge_label_names_(std::move(edge_label_names)), input_schema_(std::move(input_schema)),
          output_types_(std::move(output_types)), child_(std::move(child)), anon_label_id_(anon_label_id),
          edge_prop_counts_(std::move(edge_prop_counts)) {}

    folly::coro::AsyncGenerator<DataChunk> executeChunk() override;
    std::string toString() const override;
    std::string profileDetails() const override;
    /// A deferred destination-label filter can drop rows after this operator
    /// reads them. Such a node must not propagate an ancestor LIMIT's row
    /// bound into its child: asking the child for N rows could yield fewer
    /// than N rows after the filter. Ordinary row-preserving projections keep
    /// propagating the hint.
    bool supportsLimitPushdown() const override {
        for (const auto& spec : specs_) {
            if (!spec.required_labels.empty())
                return false;
        }
        return true;
    }
    std::vector<const PhysicalOperator*> children() const override {
        return {child_.get()};
    }

    /// Attach a destination-label filter to the coalesce spec reading
    /// `source_col`. Returns true when such a spec exists (the planner then
    /// clears Expand's own filter and the operator drops matching rows).
    bool setRequiredLabels(size_t source_col, const std::vector<LabelId>& labels);

    /// Read-only statements may reuse a constructed VertexValue across
    /// executeChunk() calls (a correlated Apply re-executes the same sub-plan
    /// for many rows).  Write statements keep the per-chunk cache only.
    void setReadOnly(bool read_only) {
        read_only_ = read_only;
    }

    /// Diagnostics: number of deferred destination-label filters attached.
    static uint64_t deferredLabelFilterCount() noexcept;
    static void resetDeferredLabelFilterCount() noexcept;

    void explain(ExplainNode& node, const ExplainContext& ctx) const override;

private:
    static std::atomic<uint64_t> deferred_label_filter_count_;
    std::vector<ColumnSpec> specs_;
    IAsyncGraphDataStore& store_;
    std::unordered_map<LabelId, std::string> vertex_label_names_;
    std::unordered_map<EdgeLabelId, std::string> edge_label_names_;
    Schema input_schema_;
    std::vector<binder::BoundType> output_types_;
    std::unique_ptr<PhysicalOperator> child_;
    bool read_only_ = false;
    /// Query-lifetime cache for LoadVertexProp (read-only statements only).
    /// The per-chunk batch already dedups within a chunk, but the same vertex
    /// recurs across chunks (a 3-hop walk probes the same destinations many
    /// times). Caching the decoded property turns ~50M vertex_data searches
    /// into ~#distinct vertices.
    std::vector<std::unordered_map<VertexId, std::optional<PropertyValue>>> persistent_vertex_prop_cache_;
    static constexpr size_t kMaxPersistentPropCacheEntries = 1'000'000;
    /// Compact per-vertex outcome for LoadVertexPropCoalesce: preserves
    /// home-based ambiguity and deferred required-label checks without keeping
    /// per-row vectors or std::set label copies.
    struct CoalescedEntry {
        std::optional<PropertyValue> value;
        bool ambiguous = false;
        bool passes_required = true;
    };
    /// Query-lifetime cache for LoadVertexPropCoalesce (read-only statements
    /// only), matching persistent_vertex_prop_cache_ above and bounded by
    /// kMaxPersistentPropCacheEntries.
    std::vector<folly::F14FastMap<VertexId, CoalescedEntry>> persistent_vertex_coalesce_cache_;
    /// PROFILE observability counters for LoadVertexPropCoalesce deduplication.
    bool coalesce_dedup_enabled_ = true;
    uint64_t coalesce_rows_ = 0;
    uint64_t coalesce_storage_lookups_ = 0;
    uint64_t coalesce_cache_hits_ = 0;
    /// vid -> materialized vertex, reused across executeChunk() calls on
    /// read-only statements (bounded; see executeChunk).
    std::unordered_map<VertexId, VertexValuePtr> persistent_ctor_cache_;
    /// __anon__ label id — properties migrated here by REMOVE n:L must be
    /// polled even when the vertex no longer carries __anon__ in its label
    /// set (REMOVE only severs the label association; it does not erase the
    /// __anon__ property rows).
    LabelId anon_label_id_ = INVALID_LABEL_ID;
    /// EdgeLabelId → 声明的属性数；0 ⇒ ConstructEdge 不需要查 eprop 表。
    std::unordered_map<EdgeLabelId, std::size_t> edge_prop_counts_;
};

} // namespace compute
} // namespace eugraph
