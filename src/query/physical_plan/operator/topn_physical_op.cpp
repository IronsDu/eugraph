#include "query/physical_plan/operator/topn_physical_op.hpp"

#include "query/dataset/row.hpp"
#include "query/evaluator/columnar_kernels.hpp"
#include "query/evaluator/expression_evaluator.hpp"

#include <algorithm>
#include <limits>

namespace eugraph {
namespace compute {

namespace {

/// One surviving row: its payload stays in the source chunk (shared ownership)
/// and only the evaluated sort keys are copied. This mirrors the existing
/// Sort Top-N path, which deliberately avoids copying wide payload rows on
/// every heap replacement (LDBC c9: ascending input + DESC order replaces the
/// heap worst for almost every row).
struct Candidate {
    std::shared_ptr<DataChunk> chunk;
    size_t row = 0;
    std::vector<Value> keys;
};

} // namespace

std::string TopNPhysicalOp::toString() const {
    std::string text = "TopN(limit=" + std::to_string(limit_);
    if (offset_ > 0)
        text += ", skip=" + std::to_string(offset_);
    if (topn_boundary_)
        text += ", dynamicBoundary=" + topn_boundary_->label();
    if (ordered_prefix_)
        text += ", orderedPrefix=1";
    return text + ")";
}

std::string TopNPhysicalOp::profileDetails() const {
    std::string details = toString();
    if (topn_boundary_) {
        details += ", dynamicBoundaryUpdates=" + std::to_string(topn_boundary_->updates());
        details += ", dynamicBoundaryRejected=" + std::to_string(topn_boundary_->rejectedRows());
        details += std::string(", dynamicBoundaryDisabled=") + (topn_boundary_->guardDisabled() ? "1" : "0");
    }
    if (ordered_prefix_)
        details += std::string(", orderedPrefixStopped=") + (ordered_prefix_stopped_ ? "1" : "0");
    return details;
}

void TopNPhysicalOp::explain(ExplainNode& node, const ExplainContext& ctx) const {
    node.operator_name = "TopN";
    std::string keys;
    for (size_t i = 0; i < sort_items_.size(); ++i) {
        if (i > 0)
            keys += ", ";
        keys += formatExplainExpression(sort_items_[i].expr, ctx);
        keys += sort_items_[i].ascending ? " ASC" : " DESC";
    }
    node.details.push_back("keys=[" + keys + "]");
    node.details.push_back("limit=" + std::to_string(limit_));
    if (offset_ > 0)
        node.details.push_back("skip=" + std::to_string(offset_));
    if (topn_boundary_)
        node.details.push_back("dynamicBoundary=" + topn_boundary_->label());
    if (ordered_prefix_)
        node.details.push_back("orderedPrefix=1");
}

folly::coro::AsyncGenerator<DataChunk> TopNPhysicalOp::executeChunk() {
    const size_t n_keys = sort_items_.size();
    // LIMIT + SKIP: the window [offset, capacity) is the only observable part
    // of the sorted input, so the heap never needs to hold more.
    const size_t capacity =
        limit_ > std::numeric_limits<size_t>::max() - offset_ ? std::numeric_limits<size_t>::max() : limit_ + offset_;

    auto child_gen = cancellable(child_->executeChunkTraced());
    if (capacity == 0) {
        // A Top-N descriptor is never created for LIMIT 0, but keep the side
        // effect contract identical to Limit if that ever changes.
        if (child_->mayHaveSideEffects()) {
            while (auto chunk = co_await child_gen.next()) {
                (void)chunk;
            }
        }
        co_return;
    }

    ExpressionEvaluator evaluator(eval_ctx_);

    // `better(a, b)` is the sort order: true when a sorts before b. Used as a
    // std::heap comparator, the heap top is therefore the worst candidate.
    auto better = [&](const Candidate& a, const Candidate& b) {
        for (size_t i = 0; i < n_keys; ++i) {
            const int cmp = cypherCompareValues(a.keys[i], b.keys[i]);
            if (cmp == 0)
                continue;
            return sort_items_[i].ascending ? (cmp < 0) : (cmp > 0);
        }
        return false;
    };

    std::vector<Candidate> heap;
    heap.reserve(std::min<size_t>(capacity, 1024));

    size_t num_cols = 0;
    while (auto chunk = co_await child_gen.next()) {
        const size_t n = chunk->numRows();
        if (n == 0)
            continue;
        // Share the chunk with the candidates that reference it. When the last
        // candidate from a chunk is evicted, the chunk is released with it.
        auto shared_chunk = std::make_shared<DataChunk>(std::move(*chunk));
        num_cols = shared_chunk->numColumns();

        evaluator.resetForChunk();
        std::vector<Column> key_cols(n_keys);
        for (size_t k = 0; k < n_keys; ++k) {
            key_cols[k] = Column::flat(binder::BoundTypeKind::ANY, n);
            evaluator.evaluate(sort_items_[k].expr, *shared_chunk, key_cols[k]);
        }

        bool stopped = false;
        for (size_t r = 0; r < n; ++r) {
            if (ordered_prefix_ && heap.size() == capacity && !heap.front().keys.empty()) {
                const int cmp = cypherCompareValues(key_cols[0].getValue(r), heap.front().keys[0]);
                const bool worse = sort_items_[0].ascending ? (cmp > 0) : (cmp < 0);
                if (worse) {
                    stopped = true;
                    break;
                }
            }
            bool accept = heap.size() < capacity;
            if (!accept) {
                const Candidate& worst = heap.front();
                for (size_t k = 0; k < n_keys; ++k) {
                    const Value row_key = key_cols[k].getValue(r);
                    const int cmp = cypherCompareValues(row_key, worst.keys[k]);
                    if (cmp == 0)
                        continue;
                    accept = sort_items_[k].ascending ? (cmp < 0) : (cmp > 0);
                    break;
                }
            }
            if (!accept)
                continue;
            Candidate candidate;
            candidate.chunk = shared_chunk;
            candidate.row = r;
            candidate.keys.reserve(n_keys);
            for (size_t k = 0; k < n_keys; ++k)
                candidate.keys.push_back(key_cols[k].getValue(r));
            if (heap.size() >= capacity) {
                std::pop_heap(heap.begin(), heap.end(), better);
                heap.pop_back();
            }
            heap.push_back(std::move(candidate));
            std::push_heap(heap.begin(), heap.end(), better);
        }
        if (stopped) {
            ordered_prefix_stopped_ = true;
            break;
        }
        // P9a: publish the current k-th best first key for the producer's next
        // chunk. The child is suspended while this chunk is processed, so the
        // value is observed exactly at the next child pull. Only the first key
        // is published; equal first keys are kept by the producer (later keys
        // may still change the ranking).
        if (topn_boundary_ && heap.size() == capacity && !heap.front().keys.empty())
            topn_boundary_->setBoundary(heap.front().keys.front());
    }

    if (heap.empty())
        co_return;
    std::sort(heap.begin(), heap.end(), better);

    const size_t first = std::min(offset_, heap.size());
    size_t row_idx = 0;
    DataChunk output;
    for (size_t c = 0; c < num_cols; ++c)
        output.columns.push_back(Column::flat(binder::BoundTypeKind::ANY, DataChunk::DEFAULT_CAPACITY));
    for (size_t i = first; i < heap.size(); ++i) {
        const Candidate& candidate = heap[i];
        for (size_t c = 0; c < num_cols; ++c)
            output.columns[c].setValue(row_idx, candidate.chunk->getValue(c, candidate.row));
        ++row_idx;
        ++output.count;
        if (row_idx >= DataChunk::DEFAULT_CAPACITY) {
            co_yield std::move(output);
            output = DataChunk();
            for (size_t c = 0; c < num_cols; ++c)
                output.columns.push_back(Column::flat(binder::BoundTypeKind::ANY, DataChunk::DEFAULT_CAPACITY));
            row_idx = 0;
        }
    }
    if (output.count > 0)
        co_yield std::move(output);
}

} // namespace compute
} // namespace eugraph
