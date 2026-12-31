#pragma once

#include "common/types/graph_types.hpp"
#include "query/optimizer/framework/cbo.hpp"
#include "query/optimizer/framework/order_key.hpp"
#include "query/parser/ast.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <variant>
#include <vector>

namespace eugraph {
namespace optimizer {

struct LogProp;
struct PhysicalExpr;
struct ChosenPlan;
class GroupExpr;
class Memo;

// ============================================================
// PhysicalOpTag — identifies an executable physical operator type
// (Columbia: PHYS_OP tag)
//
// Adding a new enumerator requires registering its PhysicalOpTraits<Tag>
// in `physical_model/physical_op_registry.cpp` (compile-time checked).
// ============================================================
enum class PhysicalOpTag : uint8_t {
    // Scans
    NodeScan = 0,
    LabelScan,
    IndexScan,
    EdgeIndexScan,
    // Leaf sources
    Singleton,
    CorrelatedSource,
    // Unary
    Filter,
    Project,
    Expand,
    VarLenExpand,
    MultiExpand,
    // Joins
    NestedLoopJoin,
    CrossProduct,
    HashJoin,
    // CrossProduct(CorrelatedSource, LabelScan) whose right side is
    // correlation-invariant: materialise the right side once and probe the
    // edge's endpoints per left row (linear instead of left x right).
    CorrelatedVertexProbe,
    SemiJoin,
    // Correlated EXISTS answered by probing adjacency until the first matching
    // destination. The descriptor is chosen by ImplExistsProbeRule; lowering
    // only instantiates it.
    ExistsProbe,
    LeftJoin,
    Union,
    // Streaming
    Sort,
    Limit,
    Skip,
    Distinct,
    Aggregate,
    // Path / list
    PathBuild,
    Unwind,
    // Fixed-path count fusion: count final-hop edges from prefix rows.
    PathCount,
    // Destination-index / reverse-chain access path candidate.
    IndexJoin,
    // Pattern comprehension correlated apply.
    PatternComprehensionApply,
    // Shared-prefix pattern comprehension fork (optimizer candidate). One
    // anchor execution feeds several branches; its input costs already count
    // the anchor once and every branch once.
    PatternComprehensionFork,
    // Destination index probe: index-range scan of the target label followed by
    // one reverse edge step back to the join key. Its own group; the probe join
    // consumes this descriptor.
    IndexProbe,
    // Anchor subtree joined with an index probe on the anchor's source variable.
    IndexProbeJoin,
};

inline constexpr size_t kPhysicalOpTagCount = static_cast<size_t>(PhysicalOpTag::IndexProbeJoin) + 1;

// ============================================================
// PhysicalOpPayload — typed per-operator physical strategy payload
//
// Shared by PhysicalExpr (in the Memo) and ChosenPlan (extracted for
// physical lowering). Adding a strategy field to an operator's payload
// automatically participates in hash/equality/clone/extraction without
// touching PhysicalExpr, ChosenPlan, or Memo::extractChosen.
// ============================================================

struct NoPhysicalPayload {
    bool operator==(const NoPhysicalPayload&) const = default;
};

/// HashJoin / IndexProbeJoin build side chosen by the optimizer (cost/memory).
struct HashBuildPayload {
    bool build_left = false;
    bool operator==(const HashBuildPayload&) const = default;
};

/// VarLenExpand physical strategy: bounded shortestPath shares one forward BFS
/// among rows starting at the same vertex (`batch` strategy).
struct VarLenExpandPayload {
    bool batch_shortest_path = false;
    bool operator==(const VarLenExpandPayload&) const = default;
};

/// Sort execution strategy selected by ImplSortRule / post-extract fallback.
enum class SortStreamMode : uint8_t {
    /// Normal Sort: accepts any child order, sorts via heap or full sort.
    Full = 0,
    /// Child provides all sort keys: streaming window or pass-through (local cost 0).
    FullStreaming,
    /// Child provides a leading prefix of sort keys and Sort has TopN window:
    /// heap sorts inside the boundary and stops the ordered child early (local cost 0).
    PrefixStreaming,
};

struct SortPayload {
    SortStreamMode mode = SortStreamMode::Full;
    /// For PrefixStreaming: ordered child is guaranteed by an optimizer rule
    /// descriptor (ordered probe join forced to stream its probe), so no second
    /// order-context search is needed.
    bool prefix_unchecked = false;
    bool operator==(const SortPayload&) const = default;
};

/// Descriptor for a correlated EXISTS answered by probing edge adjacency until
/// the first matching destination, instead of materialising the right SemiJoin.
struct ExistsProbeDesc {
    EdgeLabelId edge_label = 0;
    std::vector<LabelId> dst_labels;
    cypher::RelationshipDirection direction = cypher::RelationshipDirection::LEFT_TO_RIGHT;
    bool operator==(const ExistsProbeDesc&) const = default;
};

using PhysicalOpPayload =
    std::variant<NoPhysicalPayload, HashBuildPayload, VarLenExpandPayload, SortPayload, ExistsProbeDesc>;

// ============================================================
// PhysicalOpDescriptor — type-erased physical operator contract
// (mirrors Columbia's PHYS_OP virtual interface)
//
// The Cascades search core (Memo, OInputsTask, cost_model) interacts
// with physical operators exclusively through this descriptor table.
// Populated at compile time in `physical_model/physical_op_registry.cpp`.
// ============================================================

struct InputPropResult {
    std::vector<OrderKey> order;
    bool possible = true;
};

struct ChildCostAdjustContext {
    const PhysicalExpr& phys;
    const GroupExpr& group_expr;
    const std::vector<LogProp>& input_lps;
    const std::vector<double>& input_cards;
    Memo& memo;
};

struct PhysicalOpDescriptor {
    PhysicalOpTag tag = PhysicalOpTag::NodeScan;
    const char* name = "";

    /// Local operator cost (Columbia: PHYS_OP::FindLocalCost).
    Cost (*find_local_cost)(const LogProp& group_lp, const std::vector<LogProp>& input_lps,
                            const PhysicalExpr* phys) = nullptr;

    /// Physical property required of input `input_no` when this operator must
    /// provide `required` (Columbia: PHYS_OP::InputReqdProp).
    InputPropResult (*input_reqd_prop)(const PhysicalExpr& phys, const PhysProp& required, int input_no,
                                       const LogProp& input_lp, const Memo& memo) = nullptr;

    /// Physical property provided by this operator given its inputs' provided
    /// properties (Columbia: PHYS_OP::FindPhysProp).
    PhysProp (*find_phys_prop)(const PhysicalExpr& phys, const std::vector<const PhysProp*>& input_props,
                               const Memo& memo) = nullptr;

    /// Optional: true when `adjust_child_cost` may discount a child's cost
    /// below its raw winner cost (e.g. PrefixStreaming TopN Sort), so OInputsTask
    /// must not prune using the raw un-discounted child bound.
    bool (*has_child_cost_discount)(const PhysicalExpr& phys) = nullptr;

    /// Optional: adjust a child's winner cost before summing into total cost
    /// (e.g. correlated LeftJoin multiplies right child by left rows;
    /// PrefixStreaming TopN Sort discounts ordered child by capacity / out_card).
    Cost (*adjust_child_cost)(const ChildCostAdjustContext& ctx, int child_index, Cost child_cost,
                              double child_output_card) = nullptr;

    /// Optional: post-extraction hook invoked on ChosenPlan after children and
    /// `provided_order` have been computed (e.g. Sort weak-key streaming fallback).
    void (*post_extract)(ChosenPlan& plan, const Memo& memo) = nullptr;
};

/// O(1) descriptor lookup by PhysicalOpTag.
const PhysicalOpDescriptor& physicalOpDescriptor(PhysicalOpTag tag);

/// Full compile-time descriptor table (indexed by static_cast<size_t>(tag)).
std::span<const PhysicalOpDescriptor> allPhysicalOpDescriptors();

/// Human-readable name for diagnostics/traces.
const char* physicalOpTagName(PhysicalOpTag tag);

} // namespace optimizer
} // namespace eugraph
