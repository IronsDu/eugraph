#pragma once

namespace eugraph {
namespace optimizer {

/// Logical operator type identifier used by Cascades rules, patterns, and the
/// LogicalOpDescriptor registry.
enum class OptNodeType {
    Singleton,
    CorrelatedSource,
    Scan,
    LabelScan,
    Expand,
    Filter,
    Project,
    Aggregate,
    Sort,
    Skip,
    Limit,
    Distinct,
    CreateNode,
    CreateEdge,
    Set,
    Remove,
    Delete,
    PathBuild,
    VarLenExpand,
    BinaryJoin,
    LeftJoin,
    SemiJoin,
    Unwind,
    Union,
    Merge,
    PatternComprehensionApply,
    Call,
    Foreach,
    PathCount,
    IndexJoin,
    IndexProbe,
    IndexProbeJoin,
    PatternComprehensionFork,
    Unknown
};

} // namespace optimizer
} // namespace eugraph
