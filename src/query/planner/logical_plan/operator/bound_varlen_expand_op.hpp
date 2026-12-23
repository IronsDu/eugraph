#pragma once

#include "common/types/graph_types.hpp"
#include "query/parser/ast.hpp"
#include "query/planner/bound_logical_plan_fwd.hpp"
#include "query/planner/slot_id.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

namespace eugraph {
namespace binder {

struct BoundVarLenExpandOp {
    std::string src_variable;
    uint32_t src_column_index;
    /// Binder-assigned slot of the source variable. Physical layout publishes
    /// it verbatim (the source is already bound, never introduced here).
    SlotId src_slot_id = INVALID_SLOT_ID;
    std::string dst_variable;
    uint32_t dst_column_index;
    /// Binder-assigned slot for the dst variable. INVALID_SLOT_ID signals
    /// a fresh binding introduced by this operator (§6.2).
    SlotId dst_slot_id = INVALID_SLOT_ID;
    std::vector<EdgeLabelId> edge_label_ids;
    /// No relationship type was written in the statement; edge_label_ids is
    /// empty and the VLE scan must use an unprefixed adjacency prefix.
    bool all_edge_labels = false;
    cypher::RelationshipDirection direction;
    int64_t min_hops;
    int64_t max_hops;
    std::vector<LabelId> dst_label_ids;
    /// Pattern declared node labels but none exist in catalog; varlen must
    /// return zero rows instead of treating empty label list as no filter.
    bool dst_label_missing = false;
    /// Optimizer-owned direction descriptor (docs: varlen-direction-cbo-design.md).
    /// false: binder orientation. true: this descriptor describes the *reverse
    /// traversal* of the same pattern — the rule swaps `src_variable`/
    /// `dst_variable` (and their slots) and sets `direction` to the reversed
    /// direction, so `src_variable` is the anchor (the pattern destination,
    /// bound by the child) and `dst_variable` is the reached endpoint (the
    /// pattern source). `dst_label_ids` is the reached-end label filter.
    /// The group's logical output schema stays in binder column order: the
    /// physical lowering emits [reached, anchor], i.e. pattern [src, dst].
    /// Participation in clone/eq/hash is mandatory (cross-layer field).
    bool anchor_at_destination = false;
    // P1: named path variable (p = (a)-[*1..3]->(b))
    std::string path_variable;
    uint32_t path_column_index = 0;
    SlotId path_slot_id = INVALID_SLOT_ID;
    bool path_handled_by_varlen = false;
    /// Optimizer-owned demand descriptor: every use of `path_variable` is
    /// `length(path)` and no correlated sub-plan observes the path. The
    /// physical VLE may then emit a PathTopology (which `length()` consumes)
    /// instead of materializing a full PathValue for every path. Set only by
    /// AnnotateVarlenPathTopologyNormalization.
    bool path_topology_only = false;
    /// Optimizer-owned demand descriptor: the binder-internal anonymous edge
    /// list is never observed by any expression/correlation (e.g. a named path
    /// already carries its edges). Physical VLE may skip materialising it and
    /// leave the (unused) output column null.
    bool edge_list_unused = false;
    /// Optimizer-owned demand descriptor: every row-consuming parent expression
    /// is a DISTINCT aggregate over a direct Aggregate child and the VLE's
    /// path/edge outputs are unobserved. Duplicate traversal rows that differ
    /// only by their path are therefore unobservable, so physical VLE may emit
    /// each reachable endpoint once per input row while preserving
    /// relationship-uniqueness. Set only by
    /// AnnotateVarlenEndpointPruneNormalization. A later normalization may drop
    /// DISTINCT from a count over the other side when the group key proves that
    /// side unique per group; the endpoint pair stays unique under the same
    /// descriptor. Full enumeration is the fallback.
    bool prune_unique_endpoints = false;
    /// Optimizer-owned descriptor: a top-level path-node predicate pushed from
    /// a Filter `ALL(v IN nodes(path)[1..-1] WHERE ...)` / `nodes(path)`.
    /// `path_node_predicate` references the loop variable at
    /// `path_node_loop_column` and no other columns; physical VLE evaluates it
    /// on the per-path vertex and prunes the branch. Set only by
    /// PushVarlenPathNodeFilterRule after the eligibility analysis.
    std::shared_ptr<BoundExpression> path_node_predicate;
    uint32_t path_node_loop_column = 0;
    bool path_node_intermediate_only = false;
    /// shortestPath / allShortestPaths planner hint. The physical planner
    /// emits ShortestPathPhysicalOp for these; VarLenExpandPhysicalOp only
    /// handles ordinary variable-length enumeration.
    bool shortest_path = false;
    bool all_shortest_paths = false;
    // P2: named edge variable ([e:KNOWS*2]) → LIST<EDGE>
    std::string edge_variable;
    uint32_t edge_column_index = 0;
    /// Binder-assigned slot for the edge variable (§6.2).
    SlotId edge_slot_id = INVALID_SLOT_ID;
    /// True when the binder created `edge_variable` internally for named-path
    /// assembly (`__anon_edge_*`); no user expression can reference it.
    bool edge_variable_internal = false;
    /// Previous fixed-hop edge column. VarLenExpand excludes this
    /// relationship from the DFS visited set for path uniqueness.
    std::string prev_edge_var;
    uint32_t prev_edge_col_index = 0;
    /// Bound LIST<EDGE> input present in child schema; VarLenExpand filters
    /// paths to exactly this sequence and must not append an output column.
    bool bound_edge_list = false;
    uint32_t bound_edge_list_col_index = 0;
    // OR-filter pruning: index_id + value for src/dst property equality.
    // When set, VarLenExpand probes the index once and uses the allowed
    // vertex sets to implement `src.prop = v OR dst.prop = v`.
    uint32_t src_filter_index_id = 0;
    PropertyValue src_filter_value;
    uint32_t dst_filter_index_id = 0;
    PropertyValue dst_filter_value;
    // P3: inline edge property filter [{prop: value}]
    // Per edge-label: list of (prop_id, expected_value) equality checks
    std::unordered_map<EdgeLabelId, std::vector<std::pair<uint16_t, PropertyValue>>> edge_prop_filters;
    /// Inline edge-property values that are expressions (e.g. {score: a.name}).
    /// Shared per property so the same bound expression is evaluated once per
    /// input chunk, not once per edge label.
    std::unordered_map<EdgeLabelId, std::vector<std::pair<uint16_t, std::shared_ptr<BoundExpression>>>>
        edge_prop_filter_exprs;
    /// Rule-owned cost descriptor: expected output rows of this traversal.
    /// Set by a rule that knows the anchor bounds the enumeration (e.g. the
    /// index-anchored OR split: one endpoint is a single index probe, so the
    /// reachable set is bounded by the destination label's vertex count).
    /// Negative = not provided; participates in memo equality so the hinted
    /// candidate is not merged with an unhinted VLE of the same shape.
    double cost_cardinality_hint = -1.0;
    BoundLogicalOperator child;
};

} // namespace binder
} // namespace eugraph
