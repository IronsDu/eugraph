#pragma once

#include "common/types/graph_types.hpp"
#include "query/planner/bound_type.hpp"

#include <cstdint>
#include <string>
#include <vector>

namespace eugraph {
namespace optimizer {

/// Conservative scale floor for optimizer candidates that replace a per-row
/// correlated/scan plan with a global scan plus new hash/index setup. The
/// executor emits work in operator output chunks (default 131,072 rows); below
/// one chunk the setup is not amortized and the old plan wins in calibration.
/// This is a rule-level scale guard, not a query switch or a full cost model.
inline constexpr double kMinLargeInputRows = 131'072.0;

// ============================================================
// ColumnInfo — schema entry for one output column (Columbia: ATTRIBUTE)
//
// Tracks the variable name, column position, type kind, and (for node
// columns) the set of labels. Used for join-key detection and
// index-aware selectivity estimation.
// ============================================================
struct ColumnInfo {
    std::string variable;
    uint32_t column_index = 0;
    binder::BoundTypeKind type_kind = binder::BoundTypeKind::ANY;
    std::vector<LabelId> label_ids; // node labels; empty for edges/literals
    /// Expected per-row length for LIST columns (e.g. collect(...) aggregate
    /// outputs). Zero = unknown. Propagated through forwarding columns so an
    /// Unwind can estimate its row multiplication instead of the old constant
    /// 1-row (or 3-row) guesses.
    double list_length = 0.0;
    /// Known/estimated distinct values for this column. For LIST columns it is
    /// the distinct count of the elements (so an Unwind carries the element
    /// NDV to the unwound variable). Zero = unknown.
    double ndv = 0.0;
};

// ============================================================
// LogProp — logical properties of a Group (Columbia: LOG_PROP)
//
// All expressions in a Group are logically equivalent, so they share
// one LogProp. Lazily derived via LogicalOpDescriptor::derive_log_prop
// and cached on the Group.
// ============================================================
struct LogProp {
    double cardinality = 0.0;
    std::vector<ColumnInfo> columns;
    bool valid = false;
};

} // namespace optimizer
} // namespace eugraph
