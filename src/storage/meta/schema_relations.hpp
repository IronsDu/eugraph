#pragma once

#include "common/schema/graph_schema.hpp"

#include <string>

namespace eugraph {

/// Result of loading the optional graph-level loader-schema relations sidecar
/// (`<data-dir>/schema-relations/<graph>.json`). These relations are import
/// facts: derived label parents and edge endpoint label sets. They are never
/// persisted in the metadata codec; a missing/invalid file leaves the schema
/// untouched (the derived-label index probe stays disabled).
struct SchemaRelationsLoadResult {
    bool loaded = false;
    size_t derived_relations = 0;
    size_t edge_relations = 0;
    std::string error;
};

/// Parse `path` and, on success, populate `schema.derived_parents`,
/// `schema.edge_src_labels` and `schema.edge_dst_labels`. Names in the file are
/// resolved against `schema`; unknown labels/edge labels make the whole file
/// invalid (we never silently drop a relation). The schema is only modified
/// after the complete file has been validated.
SchemaRelationsLoadResult loadSchemaRelationsFile(const std::string& path, GraphSchema& schema);

} // namespace eugraph
