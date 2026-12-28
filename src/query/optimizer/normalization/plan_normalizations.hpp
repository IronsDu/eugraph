#pragma once

#include "query/optimizer/normalization/normalization_pass.hpp"

namespace eugraph {
namespace catalog {
class Catalog;
}
namespace optimizer {

/// 语义规范化：给连续 Filter 链下的 Cross/Inner Join 填等值 join 条件
/// （`join_conditions`），保留全部 Filter 残差。binder 在 Expand 下可能把同一 WHERE
/// 拆成嵌套 Filter，链上所有等值 conjunct 都进入同一 descriptor。**不做选择**：不选
/// join 算法/tag、不比成本；`join_conditions` 是 CBO 的事实输入，算法/tag 由 Impl 规则
/// 产出、成本模型选 winner（B1/B2 契约）。
class JoinConditionNormalization final : public NormalizationPass {
public:
    std::string name() const override {
        return "JoinConditionNormalization";
    }
    void apply(binder::BoundLogicalOperator& root, NormalizationContext& ctx) const override;
};

/// 语义规范化：把 parser 生成的正标签谓词 `v:Label`（bound 形式为
/// `'Label' IN labels(v)`）并入它约束的绑定：
///
///   Filter(v:Label) -> Scan(v)        => LabelScan(v:Label)
///   Filter(v:Label) -> Expand(..., v) => Expand(..., dstLabels=[Label])
///   Filter(a:Label) -> Expand(a -> b) => Expand(child: LabelScan(a))
///
/// 等价于把 `WHERE v:Label` 写进模式里的 inline label；不选择访问路径/join
/// 算法，不做成本比较。只吸收正向 membership，residual conjunct 保留为 Filter；
/// 未知标签、NOT/OR、uniqueness filter、VLE/Project 等屏障不处理；已有 LabelScan
/// 只在标签已覆盖时移除冗余 Filter，避免合并成多标签而丢失既有索引扫描。
class PushLabelPredicateNormalization final : public NormalizationPass {
public:
    explicit PushLabelPredicateNormalization(const catalog::Catalog* catalog) : catalog_(catalog) {}
    std::string name() const override {
        return "PushLabelPredicate";
    }
    void apply(binder::BoundLogicalOperator& root, NormalizationContext& ctx) const override;

private:
    const catalog::Catalog* catalog_ = nullptr;
};

/// 语义标注：`Filter(...) -> CrossProduct(CorrelatedSource(edge), LabelScan(v))`，
/// 若 Filter 谓词蕴含 `v.id ∈ {startNode(edge).id, endNode(edge).id}`，把边变量名
/// 写到 join 上（`endpoint_probe_edge_var`）。只标注事实，不选算法；`CorrelatedVertexProbe`
/// 是否作为候选/winner 由 Impl 规则与成本模型决定。
class AnnotateEndpointProbeNormalization final : public NormalizationPass {
public:
    std::string name() const override {
        return "AnnotateEndpointProbe";
    }
    void apply(binder::BoundLogicalOperator& root, NormalizationContext& ctx) const override;
};

/// 标注 correlated 端点 Expand 的执行策略（只写 probe_bound_dst，不改形状）：
///
///   Expand(dst=<子树 CorrelatedSource 提供的列>, 有向, 只读语句)
///   => probe_bound_dst = true
///
/// 形状由 binder 直接生成（P2）：链端点绑定到相关列，Expand 直接 seek 该目的端
/// （dst=bound），不再产生 `Filter(id(dst) == id(saved))` 等折叠。本 pass 只标注
/// “可把目的端邻接按批物化一次，再在内存里探源行”；算子保留运行时预算并回退到
/// 批量精确 seek。等 P3 有度数统计后，这个确定性标注升级为 Expand 的 Impl 候选
/// （PhysicalExpr 属性 + 成本），binder 与 physical lowering 都不用再动。
class AnnotateCorrelatedEndpointProbeNormalization final : public NormalizationPass {
public:
    std::string name() const override {
        return "AnnotateCorrelatedEndpointProbe";
    }
    void apply(binder::BoundLogicalOperator& root, NormalizationContext& ctx) const override;
};

/// 计算是否允许 join commute/associate，写入 NormalizationContext。
class JoinSafetyNormalization final : public NormalizationPass {
public:
    std::string name() const override {
        return "JoinSafetyNormalization";
    }
    void apply(binder::BoundLogicalOperator& root, NormalizationContext& ctx) const override;
};

/// 标注/执行策略融合：常量 `LIMIT`（可带常量 `SKIP`）与其下 `Project*` 链末端的
/// `Sort` 组成 Top-N 窗口：
///
///   Limit[L](Skip[O]?(Project*(Sort(X))))
///
/// `Sort` 上写 `TopNWindow{capacity=L+O, offset=O}`，并在 LIMIT/SKIP 上置
/// `absorbed_by_top_n = true`；逻辑节点保留（LIMIT 边界 LateMaterialize 和
/// FilterPushdown 屏障仍依赖它们），physical lowering 据此不实例化 LIMIT/SKIP，
/// 改为有界 Top-N 算子。
///
/// 不产生 Cascades 候选：该窗口是语义等价、无成本替代的决策，且必须对 RBO 可见。
/// 与 DuckDB 的 `TopN::Optimize` 同类（树重写/窗口融合），不是探索候选。
class AnnotateTopNNormalization final : public NormalizationPass {
public:
    std::string name() const override {
        return "AnnotateTopN";
    }
    void apply(binder::BoundLogicalOperator& root, NormalizationContext& ctx) const override;
};

/// 标注 VLE 命名路径的消费者需求：当 path 变量在整个计划中的直接表达式引用
/// 都是 `length(path)` 的参数，或安全布尔 quantifier 的 `nodes(path)` 列表
/// （其中 loop vertex 只读属性/identity，结果 Boolean 不让 vertex 逃逸），且没有
/// 被相关子计划注入/观察时，置 `path_topology_only=true`。physical VLE 据此输出
/// PathTopology（length() 同时接受 PathValue/PathTopology），跳过逐路径加载完整
/// VertexValue/EdgeValue；quantifier 的属性读取由 evaluator 的按需 vertex-data
/// prefetch 提供。任一其他用途或计划遍历不完整时保持 false，回退完整 PathValue。
class AnnotateVarlenPathTopologyNormalization final : public NormalizationPass {
public:
    std::string name() const override {
        return "AnnotateVarlenPathTopology";
    }
    void apply(binder::BoundLogicalOperator& root, NormalizationContext& ctx) const override;
};

/// 语义剪枝：当 Filter 中 binder hoist 出的路径节点 pattern quantifier
/// （`size(lc)=size(nodes(path))` + PatternComprehensionApply）可以由 VLE
/// 的 edge label / direction / min_hops 证明恒真，且内部 list 列没有其他消费者
/// 时，删除该合取与 Apply。无条件等价剪枝，不参与 CBO；随后由
/// AnnotateVarlenPathTopology 重新判断 path 是否只剩 length 消费者。
class PruneVarlenPathPatternQuantifierNormalization final : public NormalizationPass {
public:
    std::string name() const override {
        return "PruneVarlenPathPatternQuantifier";
    }
    void apply(binder::BoundLogicalOperator& root, NormalizationContext& ctx) const override;
};

/// 标注 VLE 的唯一 endpoint 需求：当 VLE 的 path/edge 输出没有表达式/相关子计划
/// 引用，且它的重复遍历行（只差 path/edge 列）只经过确定性、保持行数的算子
/// （Projection / Filter / Expand）到达第一个 Aggregate，而该 Aggregate 的每个
/// 聚合都是 DISTINCT 聚合、key/参数不含 volatile 函数时，这些重复行对结果不可见。
/// 置 `prune_unique_endpoints=true`，physical VLE 可在每个输入行内只输出一次每个
/// 可达 endpoint（保留 relationship-uniqueness）。直接 child 是旧形状，等价于中间
/// 链为空。资格由 optimizer/analysis 的 `analyzeVarlenEndpointPrune` 产出，本类只
/// 应用 fact；任一其他消费者、非 DISTINCT 聚合、path/edge 被观察、或计划遍历不完整
/// 时保持 false，回退全路径枚举。
class AnnotateVarlenEndpointPruneNormalization final : public NormalizationPass {
public:
    std::string name() const override {
        return "AnnotateVarlenEndpointPrune";
    }
    void apply(binder::BoundLogicalOperator& root, NormalizationContext& ctx) const override;
};

/// 语义等价化简：endpoint-pruned VLE 的每一对 `(anchor, endpoint)` 已经唯一。
/// 当一个 `count(DISTINCT v)` 的 `v` 是 VLE 一侧的变量，而 group key 通过
/// PUBLIC unique index（且索引列非空，或声明为主键）反推出另一侧 VLE 变量时，
/// 同一 group 内的 `v` 不再可能重复；把该 aggregate item 的 DISTINCT 去掉。
/// 只读判定由 optimizer/analysis 的 `analyzeVarlenEndpointDistinct` 产出，
/// 本类只消费 fact 并应用改写。门槛不满足时完全不改计划。
/// 由 QueryOptimizer 传入 catalog 作为 schema 事实来源。
class PruneRedundantVarlenEndpointDistinctNormalization final : public NormalizationPass {
public:
    explicit PruneRedundantVarlenEndpointDistinctNormalization(const catalog::Catalog* catalog) : catalog_(catalog) {}

    std::string name() const override {
        return "PruneRedundantVarlenEndpointDistinct";
    }
    void apply(binder::BoundLogicalOperator& root, NormalizationContext& ctx) const override;

private:
    const catalog::Catalog* catalog_ = nullptr;
};

} // namespace optimizer
} // namespace eugraph
