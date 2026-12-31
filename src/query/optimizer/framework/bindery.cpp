#include "query/optimizer/framework/bindery.hpp"

namespace eugraph {
namespace optimizer {

Bindery::Bindery(const GroupExpr& root, const PatternNode& pattern, Memo& memo)
    : memo_(memo), pattern_(pattern), group_id_(root.group_id), single_expr_mode_(true) {
    if (root.id != INVALID_EXPR_ID) {
        candidates_.push_back(root.id);
    } else {
        standalone_root_ = &root;
    }
}

Bindery::Bindery(GroupId group_id, const PatternNode& pattern, Memo& memo)
    : memo_(memo), pattern_(pattern), group_id_(group_id), single_expr_mode_(false) {
    if (!pattern_.isWildcard()) {
        const Group& group = memo_.getGroup(group_id_);
        candidates_ = group.logical_exprs;
    }
}

const GroupExpr* Bindery::lookupCandidate(size_t idx) const {
    if (standalone_root_ != nullptr) {
        return idx == 0 ? standalone_root_ : nullptr;
    }
    if (idx >= candidates_.size())
        return nullptr;
    return &memo_.getExpr(candidates_[idx]);
}

void Bindery::rebuildCurrent(const GroupExpr& expr) {
    current_.group_id = expr.group_id;
    current_.expr_id = expr.id;
    current_.children.clear();
    current_.children.reserve(child_binderies_.size());
    for (const auto& child : child_binderies_) {
        current_.children.push_back(child->current());
    }
}

bool Bindery::tryBindCandidate(size_t idx) {
    const GroupExpr* expr = lookupCandidate(idx);
    if (expr == nullptr || expr->isPhysical())
        return false;

    if (nodeTypeFromVariantIndex(expr->op.index()) != pattern_.type)
        return false;

    if (expr->child_groups.size() < pattern_.children.size())
        return false;

    child_binderies_.clear();
    if (pattern_.children.empty()) {
        rebuildCurrent(*expr);
        return true;
    }

    child_binderies_.reserve(pattern_.children.size());
    for (size_t i = 0; i < pattern_.children.size(); ++i) {
        GroupId child_gid = expr->child_groups[i];
        auto cb = std::make_unique<Bindery>(child_gid, pattern_.children[i], memo_);
        if (!cb->advance()) {
            child_binderies_.clear();
            return false;
        }
        child_binderies_.push_back(std::move(cb));
    }

    rebuildCurrent(*expr);
    return true;
}

bool Bindery::advanceChildren() {
    if (child_binderies_.empty())
        return false;

    const GroupExpr* expr = lookupCandidate(candidate_idx_);
    if (expr == nullptr)
        return false;

    // Right-to-left odometer increment across child binderies.
    for (size_t i = child_binderies_.size(); i > 0; --i) {
        const size_t pos = i - 1;
        if (!child_binderies_[pos]->advance())
            continue;

        // Re-initialize every child bindery to the right of `pos`.
        bool reset_ok = true;
        for (size_t j = pos + 1; j < child_binderies_.size(); ++j) {
            GroupId child_gid = expr->child_groups[j];
            child_binderies_[j] = std::make_unique<Bindery>(child_gid, pattern_.children[j], memo_);
            if (!child_binderies_[j]->advance()) {
                reset_ok = false;
                break;
            }
        }
        if (reset_ok) {
            rebuildCurrent(*expr);
            return true;
        }
    }
    return false;
}

bool Bindery::advance() {
    if (state_ == State::Done)
        return false;

    if (pattern_.isWildcard()) {
        if (state_ == State::Start) {
            state_ = State::Active;
            current_.group_id = memo_.resolveGroup(group_id_);
            current_.expr_id = INVALID_EXPR_ID;
            current_.children.clear();
            return true;
        }
        state_ = State::Done;
        return false;
    }

    const size_t total_candidates = standalone_root_ != nullptr ? 1u : candidates_.size();
    if (state_ == State::Active) {
        if (advanceChildren())
            return true;
        ++candidate_idx_;
    }

    while (candidate_idx_ < total_candidates) {
        if (tryBindCandidate(candidate_idx_)) {
            state_ = State::Active;
            return true;
        }
        ++candidate_idx_;
    }

    state_ = State::Done;
    return false;
}

} // namespace optimizer
} // namespace eugraph
