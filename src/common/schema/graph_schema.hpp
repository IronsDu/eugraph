#pragma once

#include "common/types/graph_types.hpp"

#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace eugraph {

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

    // ==================== Import-time schema relations (optional) ====================
    // Loaded from the graph-level `schema-relations/<graph>.json` sidecar at
    // open. These are import facts (loader schema), not persisted in the meta
    // codec; an absent sidecar leaves them empty and disables the derived-label
    // index probe. They are never used for user-visible `labels()` semantics.
    /// child label -> direct parent labels (e.g. Post -> Message).
    std::unordered_map<LabelId, std::vector<LabelId>> derived_parents;
    /// Edge label -> possible source / destination labels declared by the loader.
    std::unordered_map<EdgeLabelId, std::vector<LabelId>> edge_src_labels;
    std::unordered_map<EdgeLabelId, std::vector<LabelId>> edge_dst_labels;

    bool hasDerivedLabels() const {
        return !derived_parents.empty();
    }

    /// True when `child` is `ancestor` or transitively derives from it.
    bool isDerivedFrom(LabelId child, LabelId ancestor) const {
        if (child == ancestor)
            return true;
        std::unordered_set<LabelId> seen;
        std::vector<LabelId> stack{child};
        while (!stack.empty()) {
            const LabelId current = stack.back();
            stack.pop_back();
            if (!seen.insert(current).second)
                continue;
            auto it = derived_parents.find(current);
            if (it == derived_parents.end())
                continue;
            for (LabelId parent : it->second) {
                if (parent == ancestor)
                    return true;
                stack.push_back(parent);
            }
        }
        return false;
    }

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
