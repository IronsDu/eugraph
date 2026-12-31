#pragma once
#include "query/optimizer/framework/opt_rule.hpp"
namespace eugraph {
namespace optimizer {
/// 只读 Cross/Inner join 结合律：Join(Join(A,B),C) -> Join(A,Join(B,C))。
/// 使用 2 层 PatternNode + Bindery 枚举左子组中全部合法 Join 表达式，
/// 配合 JoinCommute 覆盖 3+ 表全部合法结合与交换顺序。
class JoinAssociateRule : public OptRule {
public:
    std::string name() const override {
        return "JoinAssociate";
    }
    PatternNode pattern() const override;
    bool condition(GroupExpr& expr, Memo& memo) const override;
    bool condition(const BoundMatch& match, Memo& memo) const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(GroupExpr& expr, Memo& memo) const override;
    std::vector<std::unique_ptr<GroupExpr>> substitute(const BoundMatch& match, Memo& memo) const override;
};
} // namespace optimizer
} // namespace eugraph
