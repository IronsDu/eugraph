#pragma once

#include "common/schema/graph_schema.hpp"

#include <string>

namespace eugraph {

/// Result of loading the optional graph-level property-bounds sidecar
/// (`<data-dir>/schema-relations/<graph>.json`). These are advisory import-time
/// statistics, never persisted in the metadata codec; a missing/invalid file
/// leaves the schema untouched.
struct SchemaRelationsLoadResult {
    bool loaded = false;
    size_t property_relations = 0;
    std::string error;
};

/// Parse `path` and, on success, populate the vertex/edge numeric property
/// bounds in `schema`. Labels in the file are resolved against `schema`; an
/// unknown label makes the whole file invalid (we never silently drop a
/// relation). The schema is only modified after the complete file has been
/// validated. Legacy `derived`/`edges` arrays are ignored.
SchemaRelationsLoadResult loadSchemaRelationsFile(const std::string& path, GraphSchema& schema);

} // namespace eugraph
