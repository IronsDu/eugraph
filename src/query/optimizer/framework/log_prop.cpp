#include "query/optimizer/framework/log_prop.hpp"
#include "common/config/env_vars.hpp"
#include "query/planner/logical_plan/operator/bound_index_probe_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_index_probe_op.hpp"

#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_expression.hpp"
#include "query/planner/bound_expression/bound_variable_ref.hpp"
#include "query/planner/logical_plan/operator/bound_aggregate_op.hpp"
#include "query/planner/logical_plan/operator/bound_binary_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_correlated_source_op.hpp"
#include "query/planner/logical_plan/operator/bound_create_edge_op.hpp"
#include "query/planner/logical_plan/operator/bound_create_node_op.hpp"
#include "query/planner/logical_plan/operator/bound_delete_op.hpp"
#include "query/planner/logical_plan/operator/bound_distinct_op.hpp"
#include "query/planner/logical_plan/operator/bound_expand_op.hpp"
#include "query/planner/logical_plan/operator/bound_filter_op.hpp"
#include "query/planner/logical_plan/operator/bound_foreach_op.hpp"
#include "query/planner/logical_plan/operator/bound_label_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_left_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_limit_op.hpp"
#include "query/planner/logical_plan/operator/bound_merge_op.hpp"
#include "query/planner/logical_plan/operator/bound_path_build_op.hpp"
#include "query/planner/logical_plan/operator/bound_path_count_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_apply_op.hpp"
#include "query/planner/logical_plan/operator/bound_pattern_comprehension_fork_op.hpp"
#include "query/planner/logical_plan/operator/bound_project_op.hpp"
#include "query/planner/logical_plan/operator/bound_remove_op.hpp"
#include "query/planner/logical_plan/operator/bound_scan_op.hpp"
#include "query/planner/logical_plan/operator/bound_semi_join_op.hpp"
#include "query/planner/logical_plan/operator/bound_set_op.hpp"
#include "query/planner/logical_plan/operator/bound_singleton_op.hpp"
#include "query/planner/logical_plan/operator/bound_skip_op.hpp"
#include "query/planner/logical_plan/operator/bound_sort_op.hpp"
#include "query/planner/logical_plan/operator/bound_union_op.hpp"
#include "query/planner/logical_plan/operator/bound_unwind_op.hpp"
#include "query/planner/logical_plan/operator/bound_varlen_expand_op.hpp"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <optional>

namespace eugraph {
namespace optimizer {

namespace {

/// A/B diagnostic: the four log-prop fixes are independently useful, but the
/// same binary must be able to serve the old estimates for an interleaved plan
/// comparison. `EUGRAPH_CBO_STATS_FIX_OFF=1` restores the legacy paths.
bool cboStatsFixesEnabled() {
    const char* value = std::getenv(config::kEnvCboStatsFixOff);
    if (value == nullptr || *value == '\0')
        return true;
    return !(std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0 || std::strcmp(value, "TRUE") == 0);
}

/// Second-round estimate fixes: endpoint-aware degrees, loader property bounds
/// and probe-join join-key selectivity. Kept behind a separate A/B switch so
/// the older CBO_STATS_FIX baseline stays reproducible with the same binary.
bool cboV2Enabled() {
    const char* value = std::getenv(config::kEnvCboV2Off);
    if (value == nullptr || *value == '\0')
        return true;
    return !(std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0 || std::strcmp(value, "TRUE") == 0);
}

std::string expressionVariableName(const binder::BoundExpression& expr) {
    if (const auto* col = std::get_if<binder::BoundColumnRef>(&expr))
        return col->name;
    if (const auto* var = std::get_if<binder::BoundVariableRef>(&expr))
        return var->name;
    if (const auto* cast = std::get_if<std::unique_ptr<binder::BoundLabelCast>>(&expr); cast && *cast)
        return expressionVariableName((*cast)->object);
    return {};
}

int equalityJoinKeyCount(const binder::BoundBinaryJoinOp& op) {
    int keys = 0;
    auto bareRef = [](const binder::BoundExpression& expr) {
        return std::holds_alternative<binder::BoundColumnRef>(expr) ||
               std::holds_alternative<binder::BoundVariableRef>(expr);
    };
    for (const auto& condition : op.join_conditions) {
        const auto* bin = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&condition);
        if (bin == nullptr || !*bin || (*bin)->op != cypher::BinaryOperator::EQ)
            continue;
        if (bareRef((*bin)->left) && bareRef((*bin)->right))
            ++keys;
    }
    return keys;
}

/// Multi-key equality joins must not fall back to a flat 10% selectivity: a
/// composite key over a small vertex set (e.g. (friend, forum) memberships
/// joined to posts) otherwise multiplies two large inputs and dominates the
/// CBO with a cross-product-sized estimate. Bound each key's NDV by the
/// smaller input and apply the textbook independence estimate.
double multiKeyEquiJoinRows(double left_card, double right_card, int keys) {
    if (left_card <= 0.0 || right_card <= 0.0)
        return 0.0;
    const double denom = std::max(1.0, std::min(left_card, right_card));
    double selectivity = 1.0;
    for (int i = 0; i < keys; ++i)
        selectivity /= denom;
    return std::max(1.0, left_card * right_card * selectivity);
}

bool hasEdgeStatistics(const catalog::Catalog* catalog, const std::vector<EdgeLabelId>& edge_labels) {
    if (catalog == nullptr)
        return false;
    for (EdgeLabelId elid : edge_labels)
        if (catalog->getAvgOutDegree(elid) > 0.0 || catalog->getEdgeCount(elid) > 0)
            return true;
    return false;
}

/// Sum the known cardinalities of a destination label set. Zero/unknown counts
/// are skipped so an unavailable statistic never creates a zero-row plan.
double knownLabelRows(const catalog::Catalog* catalog, const std::vector<LabelId>& labels) {
    if (catalog == nullptr)
        return 0.0;
    double rows = 0.0;
    for (LabelId lid : labels) {
        const uint64_t count = catalog->getVertexCount(lid);
        if (count > 0)
            rows += static_cast<double>(count);
    }
    return rows;
}

bool isUniqueEqualityIndex(const catalog::Catalog* catalog, uint32_t index_id, size_t equality_count, bool prefix,
                           bool has_lower, bool has_upper) {
    if (catalog == nullptr || index_id == 0 || prefix || has_lower || has_upper)
        return false;
    const auto* index = catalog->lookupIndexById(index_id);
    return index != nullptr && index->unique && index->accessors.size() == 1 &&
           equality_count == index->accessors.size() && index->state == IndexState::PUBLIC &&
           indexEncodingSupported(*index);
}

std::optional<double> numericPropertyValue(const PropertyValue& value) {
    if (const auto* i = std::get_if<int64_t>(&value))
        return static_cast<double>(*i);
    if (const auto* d = std::get_if<double>(&value))
        return *d;
    return std::nullopt;
}

} // namespace

// ============================================================
// Main derive dispatch — visits BoundLogicalOperator variant
// ============================================================
LogProp LogPropDeriver::derive(const binder::BoundLogicalOperator& op, const std::vector<LogProp>& input_lps) {
    return std::visit(
        [this, &input_lps](const auto& val) -> LogProp {
            using T = std::decay_t<decltype(val)>;

            // Leaf operators (held by value)
            if constexpr (std::is_same_v<T, binder::BoundSingletonOp>) {
                return deriveSingleton();
            } else if constexpr (std::is_same_v<T, binder::BoundCorrelatedSourceOp>) {
                return deriveCorrelatedSource(val);
            } else if constexpr (std::is_same_v<T, binder::BoundScanOp>) {
                return deriveScan(val);
            } else if constexpr (std::is_same_v<T, binder::BoundLabelScanOp>) {
                return deriveLabelScan(val);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeOp>>) {
                if (!val)
                    return LogProp{};
                return deriveIndexProbe(*val);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeJoinOp>>) {
                if (!val || input_lps.size() < 2)
                    return LogProp{};
                return deriveIndexProbeJoin(*val, input_lps[0], input_lps[1]);
            }
            // Unary operators (held by unique_ptr)
            else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                return deriveExpand(*val, input_lps.at(0));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                return deriveVarLenExpand(*val, input_lps.at(0));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>>) {
                return deriveFilter(*val, input_lps.at(0));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>>) {
                return deriveProject(*val, input_lps.at(0));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAggregateOp>>) {
                return deriveAggregate(*val, input_lps.at(0));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>>) {
                return deriveSort(*val, input_lps.at(0));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLimitOp>>) {
                return deriveLimit(*val, input_lps.at(0));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSkipOp>>) {
                return deriveSkip(*val, input_lps.at(0));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDistinctOp>>) {
                return deriveDistinct(input_lps.at(0));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPathBuildOp>>) {
                return derivePathBuild(*val, input_lps.at(0));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>>) {
                return deriveUnwind(*val, input_lps.at(0));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundCallOp>>) {
                return deriveCall(*val);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPathCountOp>>) {
                LogProp lp;
                lp.cardinality = 1.0;
                ColumnInfo column;
                column.variable = val->output_name;
                column.column_index = 0;
                column.type_kind = binder::BoundTypeKind::INT64;
                lp.columns.push_back(std::move(column));
                lp.valid = true;
                return lp;
            }
            // Binary operators
            else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>>) {
                return deriveBinaryJoin(*val, input_lps.at(0), input_lps.at(1));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLeftJoinOp>>) {
                return deriveLeftJoin(*val, input_lps.at(0), input_lps.at(1));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSemiJoinOp>>) {
                return deriveSemiJoin(*val, input_lps.at(0), input_lps.at(1));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionApplyOp>>) {
                return derivePatternComprehensionApply(*val, input_lps.at(0), input_lps.at(1));
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPatternComprehensionForkOp>>) {
                // One output row per left row: left schema + one LIST column per
                // branch output. Anchor/branch inputs only affect cost, never the
                // fork's cardinality or schema.
                if (input_lps.empty())
                    return LogProp{};
                LogProp lp;
                lp.cardinality = input_lps[0].cardinality;
                lp.columns = input_lps[0].columns;
                for (const auto& out : val->outputs) {
                    ColumnInfo ci;
                    ci.variable = out.name;
                    ci.column_index = out.slot_id;
                    ci.type_kind = binder::BoundTypeKind::LIST;
                    lp.columns.push_back(std::move(ci));
                }
                lp.valid = true;
                return lp;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnionOp>>) {
                return deriveUnion(*val, input_lps.at(0), input_lps.at(1));
            }
            // Write / mutation operators — passthrough cardinality and schema
            else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>> ||
                               std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>> ||
                               std::is_same_v<T, std::unique_ptr<binder::BoundRemoveOp>> ||
                               std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>> ||
                               std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>> ||
                               std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>> ||
                               // FOREACH runs side effects per element and hands its
                               // input row through untouched: same cardinality, and no
                               // column of its own (the body's columns stay local to
                               // the sub-plan).
                               std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>>) {
                // These ops may have 0 children (standalone CREATE) or 1 child
                if (input_lps.empty()) {
                    LogProp lp;
                    lp.cardinality = 1.0;
                    lp.valid = true;
                    return lp;
                }
                return derivePassthrough(input_lps.at(0));
            }
            // Fallback: should not reach here
            return LogProp{};
        },
        op);
}

// ============================================================
// Leaf operators
// ============================================================

LogProp LogPropDeriver::deriveSingleton() const {
    LogProp lp;
    lp.cardinality = 1.0;
    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::deriveCall(const binder::BoundCallOp& op) const {
    LogProp lp;
    lp.cardinality = 1.0;
    for (size_t i = 0; i < op.output_names.size() && i < op.output_types.size(); ++i) {
        ColumnInfo ci;
        ci.variable = op.output_names[i];
        ci.column_index = static_cast<uint32_t>(i);
        ci.type_kind = op.output_types[i].kind;
        lp.columns.push_back(std::move(ci));
    }
    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::deriveCorrelatedSource(const binder::BoundCorrelatedSourceOp& op) const {
    LogProp lp;
    // Correlated source produces 1 row per outer row — estimate conservatively
    lp.cardinality = 1.0;
    for (size_t i = 0; i < op.variables.size() && i < op.column_indices.size(); ++i) {
        ColumnInfo ci;
        ci.variable = op.variables[i];
        ci.column_index = op.column_indices[i];
        ci.type_kind = i < op.types.size() ? op.types[i].kind : binder::BoundTypeKind::ANY;
        lp.columns.push_back(std::move(ci));
    }
    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::deriveScan(const binder::BoundScanOp& op) const {
    LogProp lp;
    // No label filter — scan all vertices. Use default count.
    lp.cardinality = kDefaultVertexCount;
    ColumnInfo ci;
    ci.variable = op.variable;
    ci.column_index = op.column_index;
    ci.type_kind = binder::BoundTypeKind::VERTEX_REF;
    lp.columns.push_back(std::move(ci));
    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::deriveLabelScan(const binder::BoundLabelScanOp& op) const {
    LogProp lp;
    // Sum vertex counts across all labels; default per-label if unknown
    double total = 0.0;
    for (size_t i = 0; i < op.label_ids.size(); ++i) {
        uint64_t cnt = catalog_ ? catalog_->getVertexCount(op.label_ids[i]) : 0;
        total += (cnt > 0) ? static_cast<double>(cnt) : kDefaultVertexCount;
    }
    if (op.label_ids.empty()) {
        total = kDefaultVertexCount;
    }
    // A rule that knows the chosen access path is selective can publish the
    // expected output directly (rule-owned descriptor, not a global change to
    // every index scan).
    if (op.cost_cardinality_hint >= 0.0)
        total = op.cost_cardinality_hint;
    lp.cardinality = total;

    ColumnInfo ci;
    ci.variable = op.variable;
    ci.column_index = op.column_index;
    ci.type_kind = binder::BoundTypeKind::VERTEX_REF;
    ci.label_ids = op.label_ids;
    lp.columns.push_back(std::move(ci));
    lp.valid = true;
    return lp;
}

// ============================================================
// Unary operators
// ============================================================

double LogPropDeriver::estimateAvgOutDegree(const std::vector<EdgeLabelId>& edge_labels, const LogProp& input,
                                            const std::string& src_var) const {
    if (!catalog_ || edge_labels.empty())
        return 0.0;
    double source_vertices = 0.0;
    for (const auto& col : input.columns) {
        if (col.variable != src_var || col.label_ids.empty())
            continue;
        for (LabelId lid : col.label_ids)
            source_vertices += static_cast<double>(catalog_->getVertexCount(lid));
        break;
    }
    if (source_vertices <= 0.0)
        source_vertices = input.cardinality;
    if (source_vertices <= 0.0)
        return 0.0;
    double edges = 0.0;
    for (EdgeLabelId elid : edge_labels)
        edges += static_cast<double>(catalog_->getEdgeCount(elid));
    return edges > 0.0 ? edges / source_vertices : 0.0;
}

double LogPropDeriver::expandDegree(const std::vector<EdgeLabelId>& edge_labels, const LogProp& input,
                                    const std::string& src_var) const {
    // avg out-degree: use max across edge_label_ids, or default
    double avgDeg = 0.0;
    for (const auto& elid : edge_labels) {
        double deg = catalog_ ? catalog_->getAvgOutDegree(elid) : 0.0;
        if (deg > 0)
            avgDeg = std::max(avgDeg, deg);
    }
    if (avgDeg == 0.0)
        avgDeg = estimateAvgOutDegree(edge_labels, input, src_var);
    if (avgDeg == 0.0)
        avgDeg = kDefaultAvgOutDegree;
    return avgDeg;
}

LogProp LogPropDeriver::deriveExpand(const binder::BoundExpandOp& op, const LogProp& input) const {
    LogProp lp;
    const double avgDeg = expandDegree(op.edge_label_ids, input, op.src_variable);
    lp.cardinality = input.cardinality * avgDeg;
    const bool cbo_fixes = cboStatsFixesEnabled();
    if (cbo_fixes && hasEdgeStatistics(catalog_, op.edge_label_ids) && !op.dst_label_ids.empty()) {
        // A cross-label edge-count average can overstate a destination that is
        // much smaller than the source label(s). A known destination label
        // cardinality is a hard upper bound for the expansion result.
        const double dst_rows = knownLabelRows(catalog_, op.dst_label_ids);
        if (dst_rows > 0.0)
            lp.cardinality = std::min(lp.cardinality, dst_rows);
    }

    // Schema: input columns + edge + dst
    lp.columns = input.columns;

    ColumnInfo edgeCol;
    edgeCol.variable = op.edge_variable;
    edgeCol.column_index = op.edge_column_index;
    edgeCol.type_kind = binder::BoundTypeKind::EDGE_KEY;
    lp.columns.push_back(std::move(edgeCol));

    ColumnInfo dstCol;
    dstCol.variable = op.dst_variable;
    dstCol.column_index = op.dst_column_index;
    dstCol.type_kind = binder::BoundTypeKind::VERTEX_REF;
    if (cbo_fixes)
        dstCol.label_ids = op.dst_label_ids;
    lp.columns.push_back(std::move(dstCol));

    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::deriveVarLenExpand(const binder::BoundVarLenExpandOp& op, const LogProp& input) const {
    LogProp lp;
    // Cardinality only: the schema below must be identical for hinted and
    // unhinted candidates, otherwise the same logical traversal would expose
    // different LogProp columns depending on which rule produced it.
    if (op.cost_cardinality_hint >= 0.0) {
        // Rule-published bound for an anchored traversal.
        lp.cardinality = op.cost_cardinality_hint;
    } else if (op.anchor_at_destination) {
        // Optimizer direction candidate: same output multiset as the forward
        // orientation, scaled by the anchor input fraction (I1 in
        // docs/query/engine/operators/vle.md).
        lp.cardinality = estimateAnchoredVarLenRows(op, input.cardinality, input);
    } else {
        double avgDeg = 0.0;
        for (const auto& elid : op.edge_label_ids) {
            double deg = catalog_ ? catalog_->getAvgOutDegree(elid) : 0.0;
            if (deg > 0)
                avgDeg = std::max(avgDeg, deg);
        }
        if (avgDeg == 0.0)
            avgDeg = estimateAvgOutDegree(op.edge_label_ids, input, op.src_variable);
        if (avgDeg == 0.0)
            avgDeg = kDefaultAvgOutDegree;

        // Cap max_hops to avoid combinatorial explosion in estimate. Unbounded
        // patterns (`*0..`, `*`) carry max_hops < 0; clamping the cap to -1
        // used to produce factor 0 and a zero-cardinality (free) VLE, which
        // made every parent comparison blind. Estimate them as the capped
        // depth instead.
        const int64_t hops = op.max_hops < 0 ? 4 : std::min<int64_t>(op.max_hops, 4);
        const int64_t first_hop = std::max<int64_t>(0, op.min_hops);
        double factor = 0.0;
        for (int64_t h = first_hop; h <= hops; ++h) {
            factor += std::pow(avgDeg, static_cast<double>(h));
        }
        lp.cardinality = input.cardinality * factor;
    }

    if (op.anchor_at_destination) {
        // Reverse traversal descriptor: `src_variable` is the anchor (pattern
        // destination), `dst_variable` is the reached endpoint (pattern
        // source). The group's output schema is canonical binder order, i.e.
        // [reached(pattern src), anchor(pattern dst)] — the physical lowering
        // emits exactly that, so no Project is needed. Column-info positions
        // here are local output positions, not the op's binder indices.
        ColumnInfo reachedCol;
        reachedCol.variable = op.dst_variable;
        reachedCol.column_index = 0;
        reachedCol.type_kind = binder::BoundTypeKind::VERTEX_REF;
        reachedCol.label_ids = op.dst_label_ids;

        ColumnInfo anchorCol;
        anchorCol.variable = op.src_variable;
        anchorCol.column_index = 1;
        anchorCol.type_kind = binder::BoundTypeKind::VERTEX_REF;
        for (const auto& column : input.columns) {
            if (column.variable == op.src_variable && !column.label_ids.empty()) {
                anchorCol.label_ids = column.label_ids;
                break;
            }
        }

        lp.columns.push_back(std::move(reachedCol));
        lp.columns.push_back(std::move(anchorCol));
    } else {
        lp.columns = input.columns;

        ColumnInfo edgeCol;
        edgeCol.variable = op.edge_variable;
        edgeCol.column_index = op.edge_column_index;
        edgeCol.type_kind = binder::BoundTypeKind::LIST;
        lp.columns.push_back(std::move(edgeCol));

        ColumnInfo dstCol;
        dstCol.variable = op.dst_variable;
        dstCol.column_index = op.dst_column_index;
        dstCol.type_kind = binder::BoundTypeKind::VERTEX_REF;
        if (cboStatsFixesEnabled())
            dstCol.label_ids = op.dst_label_ids;
        lp.columns.push_back(std::move(dstCol));
    }

    if (!op.path_variable.empty()) {
        ColumnInfo pathCol;
        pathCol.variable = op.path_variable;
        pathCol.column_index = op.path_column_index;
        pathCol.type_kind = binder::BoundTypeKind::PATH;
        lp.columns.push_back(std::move(pathCol));
    }

    lp.valid = true;
    return lp;
}

double LogPropDeriver::estimateAnchoredVarLenRows(const binder::BoundVarLenExpandOp& op, double input_card,
                                                  const LogProp& columns_source) const {
    // Reverse traversal descriptor: `dst_variable` is the reached endpoint
    // (pattern source) and `dst_label_ids` filters it; `src_variable` is the
    // anchor (pattern destination, bound by the child).
    //
    // The path multiset is direction-invariant (every path reverses to a path),
    // so estimate the total paths in the pattern's forward orientation and scale
    // by the anchor input fraction:
    //   output = total_paths * (anchor_rows / |anchor_label|)
    // Forward estimation is untouched; the reverse traversal needs no in-degree
    // statistic because it shares this total.
    double pattern_src_vertices = 0.0;
    const std::vector<LabelId>& pattern_src_labels = op.dst_label_ids;
    for (LabelId lid : pattern_src_labels) {
        uint64_t cnt = catalog_ ? catalog_->getVertexCount(lid) : 0;
        pattern_src_vertices += (cnt > 0) ? static_cast<double>(cnt) : kDefaultVertexCount;
    }
    if (pattern_src_vertices <= 0.0)
        pattern_src_vertices = kDefaultVertexCount;

    double avgDeg = 0.0;
    for (const auto& elid : op.edge_label_ids) {
        double deg = catalog_ ? catalog_->getAvgOutDegree(elid) : 0.0;
        if (deg > 0)
            avgDeg = std::max(avgDeg, deg);
    }
    if (avgDeg == 0.0 && catalog_ != nullptr) {
        double edges = 0.0;
        for (const auto& elid : op.edge_label_ids)
            edges += static_cast<double>(catalog_->getEdgeCount(elid));
        if (edges > 0.0)
            avgDeg = edges / pattern_src_vertices;
    }
    if (avgDeg == 0.0)
        avgDeg = kDefaultAvgOutDegree;

    const int64_t hops = op.max_hops < 0 ? 4 : std::min<int64_t>(op.max_hops, 4);
    const int64_t first_hop = std::max<int64_t>(0, op.min_hops);
    double factor = 0.0;
    for (int64_t h = first_hop; h <= hops; ++h)
        factor += std::pow(avgDeg, static_cast<double>(h));

    double anchor_vertices = 0.0;
    for (const auto& column : columns_source.columns) {
        if (column.variable != op.src_variable || column.label_ids.empty())
            continue;
        for (LabelId lid : column.label_ids) {
            uint64_t cnt = catalog_ ? catalog_->getVertexCount(lid) : 0;
            anchor_vertices += (cnt > 0) ? static_cast<double>(cnt) : kDefaultVertexCount;
        }
        break;
    }
    if (anchor_vertices <= 0.0)
        anchor_vertices = input_card; // unknown anchor label: no selectivity scaling

    const double total_paths = pattern_src_vertices * factor;
    double rows = anchor_vertices > 0.0 ? total_paths * (input_card / anchor_vertices) : total_paths;
    if (op.min_hops == 0)
        rows = std::max(rows, input_card); // identity (0-hop) rows are always emitted
    return rows;
}

LogProp LogPropDeriver::deriveFilter(const binder::BoundFilterOp& op, const LogProp& input) const {
    LogProp lp;
    double sel = estimateSelectivity(op.predicate, input);
    lp.cardinality = input.cardinality * sel;
    lp.columns = input.columns; // passthrough schema
    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::deriveProject(const binder::BoundProjectOp& op, const LogProp& input) const {
    LogProp lp;
    lp.cardinality = input.cardinality;
    const bool cbo_fixes = cboStatsFixesEnabled();
    // Schema: aliases become output columns
    for (const auto& item : op.items) {
        ColumnInfo ci;
        ci.variable = item.alias;
        ci.type_kind = item.result_type.kind;
        if (cbo_fixes) {
            const std::string source_var = expressionVariableName(item.expr);
            if (!source_var.empty()) {
                for (const auto& column : input.columns) {
                    if (column.variable == source_var) {
                        ci.label_ids = column.label_ids;
                        if (cboV2Enabled()) {
                            ci.list_length = column.list_length;
                            ci.ndv = column.ndv;
                        }
                        break;
                    }
                }
            }
        }
        lp.columns.push_back(std::move(ci));
    }
    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::deriveAggregate(const binder::BoundAggregateOp& op, const LogProp& input) const {
    LogProp lp;
    const bool cbo_fixes = cboStatsFixesEnabled() && cboV2Enabled();
    if (op.group_keys.empty()) {
        lp.cardinality = 1.0;
    } else if (cbo_fixes) {
        // Group keys are frequently label vertices. Use their NDV/label
        // cardinality instead of a fixed 10% of the input, otherwise a
        // per-forum/person aggregate is under-estimated by an order of
        // magnitude and downstream correlated-join pricing collapses.
        double combinations = 1.0;
        bool all_known = true;
        for (const auto& key : op.group_keys) {
            const std::string source = expressionVariableName(key);
            if (source.empty()) {
                all_known = false;
                break;
            }
            const ColumnInfo* found = nullptr;
            for (const auto& column : input.columns) {
                if (column.variable == source) {
                    found = &column;
                    break;
                }
            }
            if (found == nullptr) {
                all_known = false;
                break;
            }
            double ndv = found->ndv;
            if (ndv <= 0.0) {
                for (LabelId lid : found->label_ids)
                    ndv += catalog_ ? static_cast<double>(catalog_->getVertexCount(lid)) : 0.0;
            }
            if (ndv <= 0.0) {
                all_known = false;
                break;
            }
            if (input.cardinality <= 0.0 || ndv >= input.cardinality || combinations >= input.cardinality / ndv) {
                combinations = input.cardinality;
                break;
            }
            combinations *= ndv;
        }
        lp.cardinality = all_known ? std::max(1.0, combinations) : std::max(1.0, input.cardinality * 0.1);
    } else {
        // Estimate distinct groups as fraction of input
        lp.cardinality = std::max(1.0, input.cardinality * 0.1);
    }
    for (size_t i = 0; i < op.output_names.size(); ++i) {
        const auto& name = op.output_names[i];
        ColumnInfo ci;
        ci.variable = name;
        if (cbo_fixes && i < op.group_keys.size()) {
            // Group-key columns keep the identity of their source variable so
            // downstream VLE/Expand estimates still know the label cardinality.
            // Losing it makes the average-degree fallback divide the edge table
            // by the (tiny) group count instead of the source label count.
            const std::string source = expressionVariableName(op.group_keys[i]);
            if (!source.empty()) {
                for (const auto& column : input.columns) {
                    if (column.variable == source) {
                        ci.label_ids = column.label_ids;
                        ci.type_kind = column.type_kind;
                        if (column.ndv > 0.0)
                            ci.ndv = column.ndv;
                        else if (!column.label_ids.empty()) {
                            double ndv = 0.0;
                            for (LabelId lid : column.label_ids)
                                ndv += catalog_ ? static_cast<double>(catalog_->getVertexCount(lid)) : 0.0;
                            if (ndv > 0.0)
                                ci.ndv = ndv;
                        }
                        if (ci.ndv > 0.0)
                            ci.ndv = std::min(ci.ndv, lp.cardinality);
                        else if (op.group_keys.size() == 1)
                            ci.ndv = lp.cardinality;
                        break;
                    }
                }
            }
        }
        if (cbo_fixes && i >= op.group_keys.size()) {
            const size_t agg_index = i - op.group_keys.size();
            if (agg_index < op.aggregates.size() && op.aggregates[agg_index].function_name == "collect") {
                const auto& agg = op.aggregates[agg_index];
                if (!agg.arguments.empty()) {
                    const std::string arg = expressionVariableName(agg.arguments.front());
                    for (const auto& column : input.columns) {
                        if (column.variable == arg) {
                            ci.ndv = column.ndv;
                            break;
                        }
                    }
                }
                const double groups = lp.cardinality;
                double length = groups > 0.0 ? input.cardinality / groups : input.cardinality;
                if (agg.distinct && !agg.arguments.empty()) {
                    const std::string arg = expressionVariableName(agg.arguments.front());
                    for (const auto& column : input.columns) {
                        if (column.variable != arg || column.label_ids.empty())
                            continue;
                        double ndv = 0.0;
                        for (LabelId lid : column.label_ids)
                            ndv += catalog_ ? static_cast<double>(catalog_->getVertexCount(lid)) : 0.0;
                        if (ndv > 0.0)
                            length = std::min(length, ndv);
                        break;
                    }
                }
                ci.list_length = std::max(0.0, length);
            }
        }
        lp.columns.push_back(std::move(ci));
    }
    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::deriveSort(const binder::BoundSortOp& op, const LogProp& input) const {
    LogProp lp;
    lp.cardinality = input.cardinality;
    if (op.top_n)
        // The fused LIMIT/SKIP window caps the output rows for every ancestor.
        lp.cardinality = std::min(static_cast<double>(op.top_n->capacity - op.top_n->offset), input.cardinality);
    lp.columns = input.columns;
    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::deriveLimit(const binder::BoundLimitOp& op, const LogProp& input) const {
    LogProp lp;
    lp.cardinality =
        op.constant.has_value() ? std::min(static_cast<double>(*op.constant), input.cardinality) : input.cardinality;
    lp.columns = input.columns;
    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::deriveSkip(const binder::BoundSkipOp& op, const LogProp& input) const {
    LogProp lp;
    lp.cardinality = op.constant.has_value() ? std::max(0.0, input.cardinality - static_cast<double>(*op.constant))
                                             : input.cardinality;
    lp.columns = input.columns;
    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::deriveDistinct(const LogProp& input) const {
    LogProp lp;
    lp.cardinality = input.cardinality;
    bool estimated = false;
    if (cboStatsFixesEnabled() && cboV2Enabled()) {
        // Prefer an NDV-based upper bound over the old fixed 50% reduction.
        // A key column whose label cardinality already exceeds the input can
        // keep every input row distinct; a product below the input is the
        // expected number of distinct tuples.
        double combinations = 1.0;
        bool any = false;
        for (const auto& column : input.columns) {
            double ndv = column.ndv;
            if (ndv <= 0.0) {
                if (column.label_ids.empty())
                    continue;
                for (LabelId lid : column.label_ids)
                    ndv += catalog_ ? static_cast<double>(catalog_->getVertexCount(lid)) : 0.0;
            }
            if (ndv <= 0.0)
                continue;
            any = true;
            if (input.cardinality <= 0.0)
                break;
            if (ndv >= input.cardinality || combinations >= input.cardinality / ndv) {
                combinations = input.cardinality;
                break;
            }
            combinations *= ndv;
        }
        if (any) {
            lp.cardinality = combinations;
            estimated = true;
        }
    }
    if (!estimated)
        lp.cardinality = input.cardinality * 0.5; // legacy estimate
    lp.columns = input.columns;
    if (cboStatsFixesEnabled() && cboV2Enabled()) {
        for (auto& column : lp.columns) {
            if (lp.cardinality <= 0.0)
                break;
            if (column.ndv > 0.0)
                column.ndv = std::min(column.ndv, lp.cardinality);
            else if (input.columns.size() == 1)
                column.ndv = lp.cardinality;
        }
    }
    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::derivePathBuild(const binder::BoundPathBuildOp& op, const LogProp& input) const {
    LogProp lp;
    lp.cardinality = input.cardinality;
    lp.columns = input.columns;

    ColumnInfo pathCol;
    pathCol.variable = op.path_variable;
    pathCol.column_index = op.path_column_index;
    pathCol.type_kind = binder::BoundTypeKind::PATH_TOPOLOGY;
    lp.columns.push_back(std::move(pathCol));

    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::deriveUnwind(const binder::BoundUnwindOp& op, const LogProp& input) const {
    LogProp lp;
    double list_length = 0.0;
    double list_ndv = 0.0;
    if (cboStatsFixesEnabled() && cboV2Enabled()) {
        const std::string list_var = expressionVariableName(op.list_expr);
        if (!list_var.empty()) {
            for (const auto& column : input.columns) {
                if (column.variable == list_var) {
                    if (column.list_length > 0.0)
                        list_length = column.list_length;
                    list_ndv = column.ndv;
                    break;
                }
            }
        }
    }
    // Fallback: each row produces ~3 rows (average list length).
    lp.cardinality = input.cardinality * (list_length > 0.0 ? list_length : 3.0);
    lp.columns = input.columns;

    ColumnInfo ci;
    ci.variable = op.variable;
    ci.column_index = op.variable_column_index;
    ci.ndv = list_ndv;
    lp.columns.push_back(std::move(ci));

    lp.valid = true;
    return lp;
}

// ============================================================
// Binary operators
// ============================================================

LogProp LogPropDeriver::deriveBinaryJoin(const binder::BoundBinaryJoinOp& op, const LogProp& left,
                                         const LogProp& right) const {
    LogProp lp;
    if (op.join_type == binder::JoinType::Cross) {
        lp.cardinality = left.cardinality * right.cardinality;
    } else if (cboStatsFixesEnabled() && cboV2Enabled() && equalityJoinKeyCount(op) >= 2) {
        lp.cardinality = multiKeyEquiJoinRows(left.cardinality, right.cardinality, equalityJoinKeyCount(op));
    } else {
        // Inner join: left × right × selectivity
        lp.cardinality = left.cardinality * right.cardinality * kDefaultSelectivity;
    }
    // Schema: merge left + right
    lp.columns = left.columns;
    lp.columns.insert(lp.columns.end(), right.columns.begin(), right.columns.end());
    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::deriveLeftJoin(const binder::BoundLeftJoinOp& /*op*/, const LogProp& left,
                                       const LogProp& right) const {
    LogProp lp;
    // Left join preserves all left rows; right contributes matches
    lp.cardinality = left.cardinality * (1.0 + right.cardinality * kDefaultSelectivity);
    lp.columns = left.columns;
    lp.columns.insert(lp.columns.end(), right.columns.begin(), right.columns.end());
    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::deriveSemiJoin(const binder::BoundSemiJoinOp& op, const LogProp& left,
                                       const LogProp& /*right*/) const {
    LogProp lp;
    if (op.anti) {
        // Anti-semi-join: left rows with NO match
        lp.cardinality = left.cardinality * kUnknownSelectivity;
    } else {
        // Semi-join: left rows with at least one match
        lp.cardinality = left.cardinality * kDefaultSelectivity;
    }
    lp.columns = left.columns; // only left schema
    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::deriveUnion(const binder::BoundUnionOp& op, const LogProp& left, const LogProp& right) const {
    LogProp lp;
    if (op.all) {
        lp.cardinality = left.cardinality + right.cardinality;
    } else {
        // UNION (dedup): estimate 80% of sum
        lp.cardinality = (left.cardinality + right.cardinality) * 0.8;
    }
    lp.columns = left.columns; // assume same schema
    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::derivePatternComprehensionApply(const binder::BoundPatternComprehensionApplyOp& op,
                                                        const LogProp& left, const LogProp& /*right*/) const {
    // Mirror SemiJoin shape: one output row per left row, schema is left
    // columns plus one LIST column per `outputs` entry.
    LogProp lp;
    lp.cardinality = left.cardinality;
    lp.columns = left.columns;
    for (const auto& out : op.outputs) {
        ColumnInfo ci;
        ci.variable = out.name;
        ci.column_index = out.slot_id;
        ci.type_kind = binder::BoundTypeKind::LIST;
        lp.columns.push_back(std::move(ci));
    }
    lp.valid = true;
    return lp;
}

LogProp LogPropDeriver::deriveIndexProbe(const binder::BoundIndexProbeOp& op) const {
    // Access path shape: index range scan over the target vertex label, then
    // one edge step from the target to the source variable (the join key).
    // The scan is over the *target* label; the edge degree multiplies rows.
    LogProp lp;
    const bool cbo_fixes = cboStatsFixesEnabled();
    double target_label_rows = 0.0;
    for (LabelId lid : op.target_label_ids) {
        uint64_t cnt = catalog_ ? catalog_->getVertexCount(lid) : 0;
        target_label_rows += (cnt > 0) ? static_cast<double>(cnt) : kDefaultVertexCount;
    }
    if (op.target_label_ids.empty())
        target_label_rows = kDefaultVertexCount; // label not resolved yet

    double selected_target_rows = target_label_rows * kDefaultSelectivity;
    if (op.equality) {
        selected_target_rows = target_label_rows * kIndexedSelectivity;
        if (cbo_fixes && isUniqueEqualityIndex(catalog_, op.index_id, 1, /*prefix=*/false, op.lower.has_value(),
                                               op.upper.has_value())) {
            // A unique equality matches at most one target vertex.
            selected_target_rows = 1.0;
        }
    } else if (op.lower || op.upper) {
        selected_target_rows = target_label_rows * indexRangeSelectivity(op);
    }

    double avg_deg = 1.0; // one edge per probe row is the common case
    if (cbo_fixes) {
        double best_deg = 0.0;
        for (EdgeLabelId elid : op.edge_label_ids)
            best_deg = std::max(best_deg, catalog_ ? catalog_->getAvgOutDegree(elid) : 0.0);
        if (best_deg > 0.0) {
            avg_deg = best_deg;
        } else {
            // The reverse probe walks target -> source. When neither an
            // average degree nor an edge count exists the old 1.0 fallback is
            // unavoidable; with an edge count we can at least use the
            // target-label average, which keeps a broad reverse edge from
            // looking like one row per probe.
            double edge_count = 0.0;
            for (EdgeLabelId elid : op.edge_label_ids)
                edge_count += catalog_ ? static_cast<double>(catalog_->getEdgeCount(elid)) : 0.0;
            if (edge_count > 0.0 && target_label_rows > 0.0)
                avg_deg = edge_count / target_label_rows;
        }
    } else {
        for (EdgeLabelId elid : op.edge_label_ids) {
            double deg = catalog_ ? catalog_->getAvgOutDegree(elid) : 0.0;
            if (deg > 0.0) {
                avg_deg = deg;
                break;
            }
        }
    }
    lp.cardinality = selected_target_rows * avg_deg;

    // Schema: scanned target vertex, traversed edge, source (join key) vertex.
    auto push_vertex = [&lp](const std::string& name, const std::vector<LabelId>& labels) {
        if (name.empty())
            return;
        ColumnInfo ci;
        ci.variable = name;
        ci.column_index = 0;
        ci.type_kind = binder::BoundTypeKind::VERTEX_REF;
        ci.label_ids = labels;
        lp.columns.push_back(std::move(ci));
    };
    push_vertex(op.target_variable, op.target_label_ids);
    if (!op.edge_variable.empty()) {
        ColumnInfo edge;
        edge.variable = op.edge_variable;
        edge.column_index = 0;
        edge.type_kind = binder::BoundTypeKind::EDGE_KEY;
        lp.columns.push_back(std::move(edge));
    }
    push_vertex(op.source_variable, {});
    lp.valid = true;
    return lp;
}

double LogPropDeriver::indexRangeSelectivity(const binder::BoundIndexProbeOp& op) const {
    if (!cboStatsFixesEnabled() || !cboV2Enabled() || catalog_ == nullptr || op.equality.has_value() ||
        op.index_property_name.empty() || op.target_label_ids.empty()) {
        return kIndexRangeSelectivity;
    }

    auto selectivity_for = [&](const PropertyRangeStats& stats) -> std::optional<double> {
        if (!stats.valid || !(stats.max_value > stats.min_value))
            return std::nullopt;
        double lo = stats.min_value;
        double hi = stats.max_value;
        if (op.lower) {
            auto value = numericPropertyValue(*op.lower);
            if (!value)
                return std::nullopt;
            lo = std::max(lo, *value);
        }
        if (op.upper) {
            auto value = numericPropertyValue(*op.upper);
            if (!value)
                return std::nullopt;
            hi = std::min(hi, *value);
        }
        if (!op.lower && !op.upper)
            return 1.0;
        if (hi < lo)
            return 0.0;
        return (hi - lo) / (stats.max_value - stats.min_value);
    };

    double weighted = 0.0;
    double total_rows = 0.0;
    for (LabelId lid : op.target_label_ids) {
        const uint64_t rows = catalog_->getVertexCount(lid);
        const PropertyRangeStats* stats = catalog_->vertexPropertyRange(lid, op.index_property_name);
        if (rows == 0 || stats == nullptr) {
            return kIndexRangeSelectivity;
        }
        auto sel = selectivity_for(*stats);
        if (!sel)
            return kIndexRangeSelectivity;
        weighted += static_cast<double>(rows) * *sel;
        total_rows += static_cast<double>(rows);
    }
    if (total_rows <= 0.0)
        return kIndexRangeSelectivity;
    const double floor = 1.0 / total_rows;
    return std::clamp(weighted / total_rows, floor, 1.0);
}

double LogPropDeriver::estimateIndexProbeJoinRows(const binder::BoundIndexProbeJoinOp& op, const LogProp& columns_lp,
                                                  double anchor_card, double probe_card) const {
    if (!cboStatsFixesEnabled() || !cboV2Enabled() || catalog_ == nullptr || op.probe.source_variable.empty() ||
        anchor_card <= 0.0 || probe_card <= 0.0)
        return probe_card;
    double ndv = 0.0;
    for (const auto& column : columns_lp.columns) {
        if (column.variable != op.probe.source_variable)
            continue;
        ndv = knownLabelRows(catalog_, column.label_ids);
        break;
    }
    if (ndv <= 0.0)
        return probe_card;
    const double match_fraction = std::min(1.0, anchor_card / ndv);
    return probe_card * match_fraction;
}

LogProp LogPropDeriver::deriveIndexProbeJoin(const binder::BoundIndexProbeJoinOp& op, const LogProp& anchor,
                                             const LogProp& probe_input) const {
    LogProp lp;
    lp.columns = anchor.columns;
    auto append_missing = [&lp](const ColumnInfo& col) {
        for (const auto& existing : lp.columns)
            if (existing.variable == col.variable)
                return;
        lp.columns.push_back(col);
    };
    for (const auto& col : probe_input.columns)
        append_missing(col);

    // Hash join on a vertex key: every probe row matches at most one anchor row,
    // so the output cannot exceed the probe side. The anchor is a vertex set;
    // its cardinality over the source label domain is the match probability.
    // Without label statistics this falls back to the probe cardinality bound.
    lp.cardinality = estimateIndexProbeJoinRows(op, lp, anchor.cardinality, probe_input.cardinality);
    lp.valid = true;
    return lp;
}

double LogPropDeriver::deriveCandidateCardinality(const binder::BoundLogicalOperator& op, const LogProp& group_lp,
                                                  const std::vector<double>& input_cards) const {
    auto card = [&](size_t i) -> double {
        if (i < input_cards.size() && input_cards[i] >= 0.0)
            return input_cards[i];
        return -1.0;
    };
    const double in0 = card(0);
    const double in1 = card(1);
    const double fallback = group_lp.cardinality;

    return std::visit(
        [&](const auto& val) -> double {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, binder::BoundLabelScanOp>) {
                double total = 0.0;
                for (LabelId lid : val.label_ids) {
                    uint64_t cnt = catalog_ ? catalog_->getVertexCount(lid) : 0;
                    total += (cnt > 0) ? static_cast<double>(cnt) : kDefaultVertexCount;
                }
                if (val.label_ids.empty())
                    total = kDefaultVertexCount;
                if (val.cost_cardinality_hint >= 0.0)
                    return val.cost_cardinality_hint;
                if (val.index_scan && val.index_id != 0) {
                    if (!val.index_eq_values.empty()) {
                        if (cboStatsFixesEnabled() &&
                            isUniqueEqualityIndex(catalog_, val.index_id, val.index_eq_values.size(), val.index_prefix,
                                                  val.index_lower.has_value(), val.index_upper.has_value())) {
                            // A unique equality leaf returns one row, not a
                            // fixed 1% of the label. Using 1 keeps the parent
                            // VLE/Expand propagation at its real scale.
                            total = 1.0;
                        } else {
                            total *= kIndexedSelectivity;
                        }
                    } else if (val.index_lower || val.index_upper)
                        total *= kIndexRangeSelectivity;
                }
                return total;
            } else if constexpr (std::is_same_v<T, binder::BoundScanOp> ||
                                 std::is_same_v<T, binder::BoundSingletonOp> ||
                                 std::is_same_v<T, binder::BoundCorrelatedSourceOp> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeOp>>) {
                // Leaf access path: the group LogProp already derives from this
                // descriptor (probe label/range/degree).
                return fallback;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundFilterOp>>) {
                return in0 >= 0.0 && val ? in0 * estimateSelectivity(val->predicate, group_lp) : fallback;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundExpandOp>>) {
                if (!val || in0 < 0.0)
                    return fallback;
                LogProp pseudo = group_lp;
                pseudo.cardinality = in0;
                double rows = in0 * expandDegree(val->edge_label_ids, pseudo, val->src_variable);
                if (cboStatsFixesEnabled() && hasEdgeStatistics(catalog_, val->edge_label_ids) &&
                    !val->dst_label_ids.empty()) {
                    const double dst_rows = knownLabelRows(catalog_, val->dst_label_ids);
                    if (dst_rows > 0.0)
                        rows = std::min(rows, dst_rows);
                }
                return rows;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundVarLenExpandOp>>) {
                if (val && val->cost_cardinality_hint >= 0.0)
                    return val->cost_cardinality_hint;
                if (val && val->anchor_at_destination)
                    return estimateAnchoredVarLenRows(*val, in0 >= 0.0 ? in0 : fallback, group_lp);
                if (!val || in0 < 0.0)
                    return fallback;
                LogProp pseudo = group_lp;
                pseudo.cardinality = in0;
                const double avg_deg = expandDegree(val->edge_label_ids, pseudo, val->src_variable);
                const int64_t hops = val->max_hops < 0 ? 4 : std::min<int64_t>(val->max_hops, 4);
                const int64_t first_hop = std::max<int64_t>(0, val->min_hops);
                double factor = 0.0;
                for (int64_t h = first_hop; h <= hops; ++h)
                    factor += std::pow(avg_deg, static_cast<double>(h));
                return in0 * factor;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLimitOp>>) {
                if (in0 < 0.0)
                    return fallback;
                if (val && val->constant)
                    return std::min<double>(in0, static_cast<double>(std::max<int64_t>(0, *val->constant)));
                return in0;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundSkipOp>>) {
                if (in0 < 0.0)
                    return fallback;
                if (val && val->constant)
                    return std::max<double>(0.0, in0 - static_cast<double>(std::max<int64_t>(0, *val->constant)));
                return in0;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnwindOp>>) {
                if (!val || in0 < 0.0)
                    return fallback;
                double length = 0.0;
                if (cboStatsFixesEnabled() && cboV2Enabled()) {
                    const std::string list_var = expressionVariableName(val->list_expr);
                    if (!list_var.empty()) {
                        for (const auto& column : group_lp.columns) {
                            if (column.variable == list_var && column.list_length > 0.0) {
                                length = column.list_length;
                                break;
                            }
                        }
                    }
                }
                return in0 * (length > 0.0 ? length : 3.0);
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDistinctOp>>) {
                if (in0 < 0.0)
                    return fallback;
                if (group_lp.cardinality > 0.0)
                    return std::min(in0, group_lp.cardinality);
                return in0;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundProjectOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSortOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundPathBuildOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundSetOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundRemoveOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundDeleteOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundMergeOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundCreateNodeOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundCreateEdgeOp>> ||
                                 std::is_same_v<T, std::unique_ptr<binder::BoundForeachOp>>) {
                return in0 >= 0.0 ? in0 : fallback;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryJoinOp>>) {
                if (!val)
                    return fallback;
                if (in0 < 0.0 || in1 < 0.0)
                    return fallback;
                if (val->join_type == binder::JoinType::Cross)
                    return in0 * in1;
                if (cboStatsFixesEnabled() && cboV2Enabled() && equalityJoinKeyCount(*val) >= 2)
                    return multiKeyEquiJoinRows(in0, in1, equalityJoinKeyCount(*val));
                return in0 * in1 * kDefaultSelectivity;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundIndexProbeJoinOp>>) {
                if (!val || in0 < 0.0 || in1 < 0.0)
                    return fallback;
                return estimateIndexProbeJoinRows(*val, group_lp, in0, in1);
            } else {
                // Aggregate / semi / left / union / PC apply / PC fork / path
                // count / call: group-key or multi-input dependent; keep the
                // plan-independent estimate.
                return fallback;
            }
        },
        op);
}

LogProp LogPropDeriver::derivePassthrough(const LogProp& input) const {
    LogProp lp;
    lp.cardinality = input.cardinality;
    lp.columns = input.columns;
    lp.valid = true;
    return lp;
}

// ============================================================
// Selectivity estimation
// ============================================================

double LogPropDeriver::estimateSelectivity(const binder::BoundExpression& pred, const LogProp& input) const {
    return std::visit(
        [this, &input](const auto& val) -> double {
            using T = std::decay_t<decltype(val)>;
            if constexpr (std::is_same_v<T, binder::BoundLiteral>) {
                // Literal predicate: true → 1.0, false → 0.0
                if (std::holds_alternative<bool>(val.value)) {
                    return std::get<bool>(val.value) ? 1.0 : 0.0;
                }
                return kUnknownSelectivity;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundBinaryOp>>) {
                using cypher::BinaryOperator;
                switch (val->op) {
                case BinaryOperator::AND:
                    return estimateSelectivity(val->left, input) * estimateSelectivity(val->right, input);
                case BinaryOperator::OR: {
                    double s1 = estimateSelectivity(val->left, input);
                    double s2 = estimateSelectivity(val->right, input);
                    return 1.0 - (1.0 - s1) * (1.0 - s2);
                }
                case BinaryOperator::EQ:
                case BinaryOperator::NEQ:
                    // Check if LHS is a property ref with index
                    if (std::holds_alternative<std::unique_ptr<binder::BoundPropertyRef>>(val->left)) {
                        const auto& pref = std::get<std::unique_ptr<binder::BoundPropertyRef>>(val->left);
                        if (pref)
                            return estimatePropertyRefSelectivity(*pref, input, val->op == BinaryOperator::EQ);
                    }
                    if (cboStatsFixesEnabled() && cboV2Enabled()) {
                        // Vertex identity equality: two distinct graph entities
                        // collide with probability 1/NDV of their labels, so
                        // `NOT (a = b)` is almost always true. Treating it as
                        // the generic 10%/50% predicate badly under-counts
                        // joins/filters on friend variables.
                        auto vertexRef = [](const binder::BoundExpression& expr, std::string& name,
                                            binder::SlotId& slot) {
                            if (const auto* col = std::get_if<binder::BoundColumnRef>(&expr)) {
                                if (col->type.kind != binder::BoundTypeKind::VERTEX &&
                                    col->type.kind != binder::BoundTypeKind::VERTEX_REF)
                                    return false;
                                name = col->name;
                                slot = col->slot_id;
                                return true;
                            }
                            if (const auto* var = std::get_if<binder::BoundVariableRef>(&expr)) {
                                if (var->type.kind != binder::BoundTypeKind::VERTEX &&
                                    var->type.kind != binder::BoundTypeKind::VERTEX_REF)
                                    return false;
                                name = var->name;
                                return true;
                            }
                            return false;
                        };
                        std::string left_name, right_name;
                        binder::SlotId left_slot = binder::INVALID_SLOT_ID;
                        binder::SlotId right_slot = binder::INVALID_SLOT_ID;
                        if (vertexRef(val->left, left_name, left_slot) &&
                            vertexRef(val->right, right_name, right_slot) && catalog_ != nullptr) {
                            const bool same_identity = left_slot != binder::INVALID_SLOT_ID
                                                           ? left_slot == right_slot
                                                           : (!left_name.empty() && left_name == right_name);
                            std::vector<LabelId> labels;
                            auto append = [&labels](const std::vector<LabelId>& src) {
                                for (LabelId lid : src)
                                    if (std::find(labels.begin(), labels.end(), lid) == labels.end())
                                        labels.push_back(lid);
                            };
                            for (const auto& column : input.columns) {
                                if (column.variable == left_name || column.variable == right_name)
                                    append(column.label_ids);
                            }
                            if (same_identity)
                                return val->op == BinaryOperator::EQ ? 1.0 : 0.0;
                            if (!labels.empty()) {
                                double ndv = 0.0;
                                for (LabelId lid : labels)
                                    ndv += static_cast<double>(catalog_->getVertexCount(lid));
                                if (ndv > 0.0) {
                                    const double eq_sel = std::min(1.0, 1.0 / ndv);
                                    return val->op == BinaryOperator::EQ ? eq_sel : 1.0 - eq_sel;
                                }
                            }
                        }
                    }
                    return kDefaultSelectivity;
                case BinaryOperator::LT:
                case BinaryOperator::LTE:
                case BinaryOperator::GT:
                case BinaryOperator::GTE:
                    return kRangeSelectivity;
                case BinaryOperator::IN:
                    return kUnknownSelectivity;
                default:
                    return kUnknownSelectivity;
                }
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundUnaryOp>>) {
                // NOT: 1 - child selectivity
                if (val->op == cypher::UnaryOperator::NOT) {
                    if (cboStatsFixesEnabled() && cboV2Enabled()) {
                        // Negated list membership: an unknown list is assumed
                        // selective (10%), so the negation is ~90% true. The
                        // positive form keeps the legacy 50% default because
                        // its list size is genuinely unknown.
                        if (const auto* inner = std::get_if<std::unique_ptr<binder::BoundBinaryOp>>(&val->operand);
                            inner != nullptr && *inner && (*inner)->op == cypher::BinaryOperator::IN)
                            return 1.0 - kDefaultSelectivity;
                    }
                    return 1.0 - estimateSelectivity(val->operand, input);
                }
                return kUnknownSelectivity;
            } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                if (val)
                    return estimatePropertyRefSelectivity(*val, input, false);
            }
            return kUnknownSelectivity;
        },
        pred);
}

double LogPropDeriver::estimatePropertyRefSelectivity(const binder::BoundPropertyRef& pref, const LogProp& input,
                                                      bool equality) const {
    if (catalog_ == nullptr)
        return kDefaultSelectivity;

    if (!cboStatsFixesEnabled()) {
        // Legacy path (also the A/B baseline): the old opt-in check only saw
        // idx.prop_ids, not vertex index accessors.
        for (const auto& cand : pref.candidates) {
            if (catalog_->hasIndex(cand.label_id, cand.prop_id))
                return kIndexedSelectivity;
        }
        return kDefaultSelectivity;
    }

    if (!equality) {
        // Keep NEQ / truthiness at the historical indexed/default estimate.
        // The unique-equality correction below applies only to `=`.
        for (const auto& cand : pref.candidates) {
            if (catalog_->hasIndexOnProperty(cand.label_id, pref.property_name) ||
                catalog_->hasIndex(cand.label_id, cand.prop_id))
                return kIndexedSelectivity;
        }
        return kDefaultSelectivity;
    }

    std::vector<LabelId> candidates;
    for (const auto& cand : pref.candidates) {
        if (cand.label_id == INVALID_LABEL_ID)
            continue;
        if (std::find(candidates.begin(), candidates.end(), cand.label_id) == candidates.end())
            candidates.push_back(cand.label_id);
    }
    if (candidates.empty())
        return kDefaultSelectivity;

    // The input column's labels narrow the property ref's bind-time candidates.
    // In particular `person.id` binds to every label declaring `id`, but after
    // LabelScan(Person) / Expand(dstLabels=[Person]) only Person can match.
    std::vector<LabelId> effective;
    const std::string variable = expressionVariableName(pref.object);
    std::vector<LabelId> input_labels;
    if (!variable.empty()) {
        for (const auto& column : input.columns) {
            if (column.variable == variable && !column.label_ids.empty()) {
                input_labels = column.label_ids;
                break;
            }
        }
    }
    if (input_labels.empty()) {
        effective = candidates;
    } else {
        for (LabelId lid : input_labels) {
            if (std::find(candidates.begin(), candidates.end(), lid) != candidates.end() &&
                std::find(effective.begin(), effective.end(), lid) == effective.end())
                effective.push_back(lid);
        }
    }
    if (effective.empty()) {
        for (const auto& cand : pref.candidates) {
            if (catalog_->hasIndexOnProperty(cand.label_id, pref.property_name) ||
                catalog_->hasIndex(cand.label_id, cand.prop_id))
                return kIndexedSelectivity;
        }
        return kDefaultSelectivity;
    }

    // Weighted per-label selectivity. A PUBLIC single-column unique index
    // matches at most one row, regardless of the label's cardinality; a
    // non-unique index keeps the historical indexed-selectivity constant.
    double total_rows = 0.0;
    double selected_rows = 0.0;
    bool all_counts_known = true;
    for (LabelId lid : effective) {
        const uint64_t count = catalog_->getVertexCount(lid);
        if (count == 0) {
            all_counts_known = false;
            break;
        }
        total_rows += static_cast<double>(count);
        if (catalog_->hasUniqueIndexOnProperty(lid, pref.property_name))
            selected_rows += 1.0;
        else if (catalog_->hasIndexOnProperty(lid, pref.property_name))
            selected_rows += static_cast<double>(count) * kIndexedSelectivity;
        else
            selected_rows += static_cast<double>(count) * kDefaultSelectivity;
    }
    if (all_counts_known && total_rows > 0.0)
        return std::clamp(selected_rows / total_rows, 0.0, 1.0);

    for (const auto& cand : pref.candidates) {
        if (catalog_->hasIndexOnProperty(cand.label_id, pref.property_name) ||
            catalog_->hasIndex(cand.label_id, cand.prop_id))
            return kIndexedSelectivity;
    }
    return kDefaultSelectivity;
}

} // namespace optimizer
} // namespace eugraph
