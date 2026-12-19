#pragma once

#include "common/types/graph_types.hpp"

#include <optional>
#include <set>
#include <string>
#include <unordered_map>

namespace eugraph {

/// Import-time numeric property bounds. Advisory planning statistics: they are
/// used only to estimate index range selectivity and never affect semantics.
struct PropertyRangeStats {
    bool valid = false;
    double min_value = 0.0;
    double max_value = 0.0;
};

/// In-memory schema of the current database.
/// Maintained by AsyncGraphMetaStore, passed to data store during read/write operations.
/// Decouples data store from meta store — no need to share WT connections.
struct GraphSchema {
    // Label definitions
    std::unordered_map<LabelId, LabelDef> labels;
    std::unordered_map<std::string, LabelId> label_name_to_id;

    // Edge label definitions
    std::unordered_map<EdgeLabelId, EdgeLabelDef> edge_labels;
    std::unordered_map<std::string, EdgeLabelId> edge_label_name_to_id;

    /// Approximate vertex count per label. Refreshed by GraphManager when a
    /// graph is opened; later writes may make it stale. Used only as a
    /// planning heuristic (e.g. whether a destination-label filter is worth
    /// deferring to materialization), never for semantics.
    std::unordered_map<LabelId, uint64_t> label_vertex_counts;

    // ==================== Import-time property bounds (optional) ====================
    // Loaded from the graph-level `schema-relations/<graph>.json` sidecar at
    // open. These are advisory import-time statistics, not persisted in the meta
    // codec; an absent sidecar leaves them empty. They are never used for
    // user-visible semantics.
    /// A child label's file contributes its bounds to every derived parent label
    /// (e.g. Post/Comment.creationDate -> Message.creationDate), because weak
    /// indexes are declared on the derived label.
    std::unordered_map<LabelId, std::unordered_map<std::string, PropertyRangeStats>> vertex_property_ranges;
    std::unordered_map<EdgeLabelId, std::unordered_map<std::string, PropertyRangeStats>> edge_property_ranges;

    // Tombstone — deleted labels/edge labels
    std::set<LabelId> deleted_labels;
    std::set<EdgeLabelId> deleted_edge_labels;

    // ID counters
    LabelId next_label_id = 1;
    EdgeLabelId next_edge_label_id = 1;
    VertexId next_vertex_id = 1;
    EdgeId next_edge_id = 1;
    uint32_t next_index_id = 1;

    // Convenience accessors

    std::optional<LabelDef> getLabel(LabelId id) const {
        auto it = labels.find(id);
        if (it != labels.end())
            return it->second;
        return std::nullopt;
    }

    std::optional<LabelDef> getLabel(const std::string& name) const {
        auto it = label_name_to_id.find(name);
        if (it != label_name_to_id.end())
            return getLabel(it->second);
        return std::nullopt;
    }

    std::optional<EdgeLabelDef> getEdgeLabel(EdgeLabelId id) const {
        auto it = edge_labels.find(id);
        if (it != edge_labels.end())
            return it->second;
        return std::nullopt;
    }

    std::optional<EdgeLabelDef> getEdgeLabel(const std::string& name) const {
        auto it = edge_label_name_to_id.find(name);
        if (it != edge_label_name_to_id.end())
            return getEdgeLabel(it->second);
        return std::nullopt;
    }

    /// 按 index_id 查索引定义（顶点/边索引都查）。物理算子用它解析键方向。
    std::optional<LabelDef::IndexDef> findIndexById(uint32_t index_id) const {
        if (index_id == 0)
            return std::nullopt;
        for (const auto& [_, label] : labels) {
            for (const auto& idx : label.indexes) {
                if (idx.index_id == index_id)
                    return idx;
            }
        }
        for (const auto& [_, elabel] : edge_labels) {
            for (const auto& idx : elabel.indexes) {
                if (idx.index_id == index_id)
                    return idx;
            }
        }
        return std::nullopt;
    }

    std::optional<LabelDef::IndexDef> findIndexByName(const std::string& index_name) const {
        for (const auto& [_, label] : labels) {
            for (const auto& idx : label.indexes) {
                if (idx.name == index_name)
                    return idx;
            }
        }
        for (const auto& [_, elabel] : edge_labels) {
            for (const auto& idx : elabel.indexes) {
                if (idx.name == index_name)
                    return idx;
            }
        }
        return std::nullopt;
    }
};

} // namespace eugraph
