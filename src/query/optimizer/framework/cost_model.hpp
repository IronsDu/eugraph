#pragma once

#include "query/optimizer/framework/cbo.hpp"

#include <vector>

namespace eugraph {
namespace optimizer {

struct LogProp; // forward declaration — full definition in log_prop.hpp

// ============================================================
// PhysicalOpTag — identifies a physical operator type (Columbia: OP_TAG)
//
// Pre-declared in Phase 3 so cost formulas can be defined before
// PhysicalExpr is introduced in Phase 4. Phase 4's implementation
// rules will attach these tags to physical expressions.
// ============================================================
enum class PhysicalOpTag {
    // Scans
    NodeScan,
    LabelScan,
    IndexScan,
    EdgeIndexScan,
    // Leaf sources (Phase 4)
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
    // Enrichers (Phase B) — property/label materialisation enforcers.
    // Each upgrades a topology-form variable (VertexRef/EdgeKey/PathTopology)
    // to its semantic counterpart with the required labels and properties
    // loaded into the column buffer.
    VertexEnrich,
    EdgeEnrich,
    PathEnrich,
    // Property extractors (Phase F) — extract only the needed properties as
    // flat columnar vectors (StringVector, Int64Vector, ...) without
    // constructing heavy semantic objects. Used for 90% of queries that only
    // need individual properties rather than full VertexValue/EdgeValue.
    VertexPropertyExtract,
    EdgePropertyExtract,
    PathPropertyExtract,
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

// ============================================================
// findLocalCost — local cost of a physical operator
//
// Computes the cost contribution of this operator (not including
// input costs, which are summed separately by OInputsTask).
//
// Formulas:
//   Scan/IndexScan:    output cardinality
//   Filter/Project:    input cardinality (scan + apply)
//   Expand:            output cardinality (output = input × degree)
//   NestedLoopJoin:    left × right
//   CrossProduct:      left × right
//   Sort:              n × log2(n), n = input cardinality
//   Limit/Skip:        output cardinality
//   Aggregate:         input cardinality (hash aggregation)
//   Distinct:          input cardinality
// ============================================================
struct PhysicalExpr;
Cost findLocalCost(PhysicalOpTag tag, const LogProp& group_lp, const std::vector<LogProp>& input_lps,
                   const PhysicalExpr* phys = nullptr);

/// Runtime hash-table row budget (same env as the HashJoin operator). Candidate
/// feasibility is decided here so lowering never has to reject a chosen join.
/// A positive budget can be overridden by the optimizer's `allow_build_spill`
/// join descriptor; 0 remains the explicit HashJoin-disable switch.
size_t joinBuildRowBudget();

} // namespace optimizer
} // namespace eugraph
