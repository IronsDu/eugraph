#pragma once

#include "common/types/graph_types.hpp"
#include "query/catalog/catalog.hpp"
#include "query/parser/ast.hpp"
#include "query/planner/bound_expression/bound_expression_fwd.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"
#include "query/planner/bound_type.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_apply_op.hpp"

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
    /// NDV to the unwound variable). Zero = unknown. A Distinct output can
    /// preserve a tighter input NDV even when label cardinality cannot (e.g.
    /// a small friend set), which prevents a later Distinct from falling back
    /// to the whole label cardinality and over-estimating the friend scan.
    double ndv = 0.0;
};

// ============================================================
// LogProp — logical properties of a Group (Columbia: LOG_PROP)
//
// All expressions in a Group are logically equivalent, so they share
// one LogProp. Lazily derived from the first logical expression and
// cached on the Group.
// ============================================================
struct LogProp {
    double cardinality = 0.0;
    std::vector<ColumnInfo> columns;
    bool valid = false;
};

// ============================================================
// LogPropDeriver — derives LogProp from a BoundLogicalOperator
//
// Visits the operator, combines input LogProps (one per child group),
// and produces the output LogProp. Uses Catalog stats for cardinality;
// falls back to default constants when stats are unavailable.
// ============================================================
class LogPropDeriver {
public:
    explicit LogPropDeriver(const catalog::Catalog* catalog) : catalog_(catalog) {}

    LogProp derive(const binder::BoundLogicalOperator& op, const std::vector<LogProp>& input_lps);

    /// Cardinality of a *physical candidate*: same operator semantics as
    /// derive(), but the input cardinalities come from the already-costed child
    /// winners (plan-dependent) instead of the plan-independent group LogProps.
    /// This is what lets a selective access path (e.g. `id = 933`) propagate a
    /// realistic row count to its parents. `input_cards[i]` must be the i-th
    /// child's estimated output rows; empty/unknown entries fall back to the
    /// corresponding group LogProp cardinality.
    double deriveCandidateCardinality(const binder::BoundLogicalOperator& op, const LogProp& group_lp,
                                      const std::vector<double>& input_cards) const;

    // Default constants used when catalog stats are unavailable (value 0)
    static constexpr double kDefaultVertexCount = 1000.0;
    static constexpr double kDefaultAvgOutDegree = 10.0;
    static constexpr double kDefaultSelectivity = 0.1;
    static constexpr double kIndexedSelectivity = 0.01;
    // Fraction of a label's vertices assumed to fall inside an index range.
    // Shared with the IndexScan cost formula so a range access path is costed
    // and estimated with one convention; P3 statistics replace both.
    static constexpr double kIndexRangeSelectivity = 0.10;
    static constexpr double kRangeSelectivity = 0.3;
    static constexpr double kUnknownSelectivity = 0.5;

private:
    const catalog::Catalog* catalog_;

    // Per-operator derivation (called via std::visit)
    LogProp deriveLabelScan(const binder::BoundLabelScanOp& op) const;
    LogProp deriveScan(const binder::BoundScanOp& op) const;
    LogProp deriveSingleton() const;
    LogProp deriveCorrelatedSource(const binder::BoundCorrelatedSourceOp& op) const;
    LogProp deriveExpand(const binder::BoundExpandOp& op, const LogProp& input) const;
    double estimateAvgOutDegree(const std::vector<EdgeLabelId>& edge_labels, const LogProp& input,
                                const std::string& src_var) const;
    /// Effective one-step expansion degree (catalog average, then estimate, then
    /// default). Shared by derive() and deriveCandidateCardinality().
    double expandDegree(const std::vector<EdgeLabelId>& edge_labels, const LogProp& input,
                        const std::string& src_var) const;
    LogProp deriveVarLenExpand(const binder::BoundVarLenExpandOp& op, const LogProp& input) const;
    /// Reverse VLE candidate (descriptor: traversal from the pattern destination):
    /// the path multiset is the same as the forward orientation (path reversal
    /// bijection), so estimate the total paths from the pattern source labels and
    /// scale by the anchor input fraction. Forward estimation is untouched
    /// (behavior-preserving). `columns_source` supplies the anchor label ids
    /// (input LogProp for group derivation, group LogProp for candidate cards).
    double estimateAnchoredVarLenRows(const binder::BoundVarLenExpandOp& op, double input_card,
                                      const LogProp& columns_source) const;
    LogProp deriveFilter(const binder::BoundFilterOp& op, const LogProp& input) const;
    LogProp deriveProject(const binder::BoundProjectOp& op, const LogProp& input) const;
    LogProp deriveAggregate(const binder::BoundAggregateOp& op, const LogProp& input) const;
    LogProp deriveSort(const binder::BoundSortOp& op, const LogProp& input) const;
    LogProp deriveLimit(const binder::BoundLimitOp& op, const LogProp& input) const;
    LogProp deriveSkip(const binder::BoundSkipOp& op, const LogProp& input) const;
    LogProp deriveDistinct(const LogProp& input) const;
    LogProp derivePathBuild(const binder::BoundPathBuildOp& op, const LogProp& input) const;
    LogProp deriveUnwind(const binder::BoundUnwindOp& op, const LogProp& input) const;
    LogProp deriveCall(const binder::BoundCallOp& op) const;
    LogProp deriveBinaryJoin(const binder::BoundBinaryJoinOp& op, const LogProp& left, const LogProp& right) const;
    LogProp deriveLeftJoin(const binder::BoundLeftJoinOp& op, const LogProp& left, const LogProp& right) const;
    LogProp deriveSemiJoin(const binder::BoundSemiJoinOp& op, const LogProp& left, const LogProp& right) const;
    LogProp derivePatternComprehensionApply(const binder::BoundPatternComprehensionApplyOp& op, const LogProp& left,
                                            const LogProp& /*right*/) const;
    LogProp deriveUnion(const binder::BoundUnionOp& op, const LogProp& left, const LogProp& right) const;
    /// Probe leaf: index scan over the target label, then one edge step back to
    /// the source (join-key) variable. Expands the probe's own schema.
    LogProp deriveIndexProbe(const binder::BoundIndexProbeOp& op) const;
    /// ProbeJoin: anchor schema plus the probe's output columns (target + edge).
    /// Logical row count is bounded by the probe side (vertex-key join).
    LogProp deriveIndexProbeJoin(const binder::BoundIndexProbeJoinOp& op, const LogProp& anchor,
                                 const LogProp& probe_input) const;
    /// Selectivity of an index range from the optional import-time property
    /// bounds; falls back to the historical constant when unavailable.
    double indexRangeSelectivity(const binder::BoundIndexProbeOp& op) const;
    /// Vertex-key hash join: each probe row matches if its source vertex is in
    /// the anchor set. Uses the source label cardinality as the key domain and
    /// falls back to the probe cardinality when no label statistics exist.
    double estimateIndexProbeJoinRows(const binder::BoundIndexProbeJoinOp& op, const LogProp& columns_lp,
                                      double anchor_card, double probe_card) const;
    LogProp derivePassthrough(const LogProp& input) const;

    // Selectivity estimation for filter predicates
    double estimateSelectivity(const binder::BoundExpression& pred, const LogProp& input) const;
    double estimatePropertyRefSelectivity(const binder::BoundPropertyRef& pref, const LogProp& input,
                                          bool equality) const;
};

} // namespace optimizer
} // namespace eugraph
