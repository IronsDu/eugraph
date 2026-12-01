#pragma once

#include "common/types/graph_types.hpp"
#include "query/planner/bind_context.hpp"

#include <string>
#include <unordered_map>
#include <vector>

namespace eugraph {
namespace compute {

/// Presentation metadata: per-variable label order used when rendering a
/// returned vertex (result rows, EXPLAIN). It never participates in planning
/// or execution.
using LabelOrderByName = std::unordered_map<std::string, std::vector<LabelId>>;

/// Derive the presentation order from the binder's symbol table. The symbols
/// are an explicit input so this stays a pure function with no planner state.
LabelOrderByName buildLabelOrderByName(const std::unordered_map<std::string, binder::ColumnInfo>& symbols);

} // namespace compute
} // namespace eugraph
