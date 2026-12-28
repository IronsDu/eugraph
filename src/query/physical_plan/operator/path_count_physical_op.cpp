#include "query/physical_plan/operator/path_count_physical_op.hpp"
#include "common/config/path_count_cache.hpp"

#include "query/dataset/cell_access.hpp"
#include "query/dataset/data_chunk.hpp"

#include <algorithm>
#include <cstdlib>
#include <limits>
#include <stdexcept>

namespace eugraph {
namespace compute {

namespace {

VertexId edgeSource(const Value& value) {
    if (const auto* key = std::get_if<EdgeKey>(&value))
        return key->src_id;
    if (const auto* edge = std::get_if<EdgeValuePtr>(&value))
        return (*edge)->src_id;
    return INVALID_VERTEX_ID;
}

} // namespace

folly::coro::AsyncGenerator<DataChunk> PathCountPhysicalOp::executeChunk() {
    auto child_gen = cancellable(child_->executeChunkTraced());
    uint64_t total = 0;
    const size_t cache_limit = config::pathCountCacheEntryLimit();
    cache_limit_ = cache_limit;
    std::unordered_map<VertexId, uint64_t> degree_cache;
    std::unordered_map<VertexId, uint8_t> label_cache;
    std::vector<ISyncGraphDataStore::EdgeIndexEntry> scratch;
    if (dst_label_ids_.empty() && edge_reuse_impossible_)
        throw std::runtime_error("PathCount: reuse proof requires destination labels");
    if (!dst_label_ids_.empty() && (!edge_reuse_impossible_ || edge_labels_.empty()))
        throw std::runtime_error("PathCount: labeled final hop requires explicit edge labels and a reuse proof");
    if (direction_ != cypher::RelationshipDirection::LEFT_TO_RIGHT &&
        direction_ != cypher::RelationshipDirection::RIGHT_TO_LEFT)
        throw std::runtime_error("PathCount: final hop must be directed");
    if (dst_label_ids_.empty() && direction_ != cypher::RelationshipDirection::LEFT_TO_RIGHT)
        throw std::runtime_error("PathCount: unlabeled final hop only supports forward traversal");
    const Direction scan_direction =
        direction_ == cypher::RelationshipDirection::RIGHT_TO_LEFT ? Direction::IN : Direction::OUT;

    while (auto chunk = co_await child_gen.next()) {
        const size_t rows = chunk->numRows();
        const Column& source_col = chunk->columns[source_column_];
        for (size_t row = 0; row < rows; ++row) {
            const VertexId source = columnVertexId(source_col, row);
            if (source == INVALID_VERTEX_ID)
                continue;

            auto cached = degree_cache.find(source);
            uint64_t computed_degree = 0;
            if (cached == degree_cache.end()) {
                ++degree_cache_misses_;
                auto gen = cancellable(store_.scanEdges(source, scan_direction, std::nullopt, scratch));
                while (auto batch = co_await gen.next()) {
                    if (dst_label_ids_.empty()) {
                        for (const auto& entry : *batch) {
                            if (!edge_labels_.empty() && std::find(edge_labels_.begin(), edge_labels_.end(),
                                                                   entry.edge_label_id) == edge_labels_.end())
                                continue;
                            ++computed_degree;
                        }
                    } else {
                        std::vector<VertexId> uncached_candidates;
                        uncached_candidates.reserve(batch->size());
                        size_t batch_cache_hits = 0;
                        for (const auto& entry : *batch) {
                            if (std::find(edge_labels_.begin(), edge_labels_.end(), entry.edge_label_id) ==
                                edge_labels_.end())
                                continue;
                            auto cached_label = label_cache.find(entry.neighbor_id);
                            if (cached_label != label_cache.end()) {
                                ++batch_cache_hits;
                                if (cached_label->second != 0)
                                    ++computed_degree;
                            } else {
                                uncached_candidates.push_back(entry.neighbor_id);
                            }
                        }
                        label_cache_hits_ += batch_cache_hits;
                        if (uncached_candidates.empty())
                            continue;
                        label_cache_misses_ += uncached_candidates.size();
                        auto label_matches =
                            co_await store_.matchVertexLabelsBatch(uncached_candidates, dst_label_ids_);
                        for (size_t i = 0; i < uncached_candidates.size(); ++i) {
                            const uint8_t matched = i < label_matches.size() ? label_matches[i] : 0;
                            if (matched != 0)
                                ++computed_degree;
                            if (label_cache.size() < cache_limit)
                                label_cache.emplace(uncached_candidates[i], matched);
                        }
                    }
                }
                if (degree_cache.size() < cache_limit)
                    cached = degree_cache.emplace(source, computed_degree).first;
            } else {
                ++degree_cache_hits_;
            }

            uint64_t choices = (cached != degree_cache.end()) ? cached->second : computed_degree;
            if (!edge_reuse_impossible_) {
                for (uint32_t col : previous_edge_columns_) {
                    if (col >= chunk->columns.size())
                        continue;
                    if (edgeSource(chunk->columns[col].getValue(row)) == source && choices > 0)
                        --choices;
                }
            }
            total += choices;
        }
    }

    DataChunk output;
    output.count = 1;
    output.addColumn(binder::BoundTypeKind::INT64);
    output.columns[0].setInt64(0, static_cast<int64_t>(total));
    degree_cache_entries_ = degree_cache.size();
    label_cache_entries_ = label_cache.size();
    co_yield std::move(output);
}

void PathCountPhysicalOp::explain(ExplainNode& node, const ExplainContext& ctx) const {
    node.operator_name = "PathCount";
    if (direction_ == cypher::RelationshipDirection::RIGHT_TO_LEFT)
        node.details.push_back("direction=IN");
    if (!dst_label_ids_.empty())
        node.details.push_back("dstLabels=[" + explainLabelList(dst_label_ids_, ctx) + "]");
    if (edge_reuse_impossible_)
        node.details.push_back("edgeReuse=impossible");
}

std::string PathCountPhysicalOp::profileDetails() const {
    std::string details = toString();
    if (direction_ == cypher::RelationshipDirection::RIGHT_TO_LEFT)
        details += ", direction=IN";
    if (!dst_label_ids_.empty()) {
        details += ", dstLabels=[";
        for (size_t i = 0; i < dst_label_ids_.size(); ++i) {
            if (i != 0)
                details += ",";
            if (i < dst_label_names_.size())
                details += dst_label_names_[i];
            else
                details += std::to_string(static_cast<uint32_t>(dst_label_ids_[i]));
        }
        details += "]";
    }
    if (edge_reuse_impossible_)
        details += ", edgeReuse=impossible";
    details += ", cacheLimit=" + std::to_string(cache_limit_);
    details += ", degreeCacheHits=" + std::to_string(degree_cache_hits_);
    details += ", degreeCacheMisses=" + std::to_string(degree_cache_misses_);
    details += ", labelCacheHits=" + std::to_string(label_cache_hits_);
    details += ", labelCacheMisses=" + std::to_string(label_cache_misses_);
    details += ", degreeCacheEntries=" + std::to_string(degree_cache_entries_);
    details += ", labelCacheEntries=" + std::to_string(label_cache_entries_);
    return details;
}

} // namespace compute
} // namespace eugraph
