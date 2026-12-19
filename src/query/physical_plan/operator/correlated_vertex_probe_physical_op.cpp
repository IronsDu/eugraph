#include "query/physical_plan/operator/correlated_vertex_probe_physical_op.hpp"

#include "common/config/env_vars.hpp"

#include <cstdlib>
#include <cstring>
#include <unordered_map>
#include <vector>

namespace eugraph {
namespace compute {

namespace {

VertexId vertexIdOf(const Value& v) {
    if (std::holds_alternative<VertexRef>(v))
        return std::get<VertexRef>(v).id;
    if (std::holds_alternative<VertexValuePtr>(v))
        return (*std::get<VertexValuePtr>(v)).id;
    if (std::holds_alternative<int64_t>(v))
        return static_cast<VertexId>(std::get<int64_t>(v));
    return INVALID_VERTEX_ID;
}

bool edgeEnds(const Value& v, VertexId& src, VertexId& dst) {
    if (std::holds_alternative<EdgeKey>(v)) {
        const auto& e = std::get<EdgeKey>(v);
        src = e.src_id;
        dst = e.dst_id;
        return true;
    }
    if (std::holds_alternative<EdgeValuePtr>(v)) {
        const auto& e = *std::get<EdgeValuePtr>(v);
        src = e.src_id;
        dst = e.dst_id;
        return true;
    }
    return false;
}

DataChunk makeChunk(const std::vector<binder::BoundType>& types) {
    DataChunk out;
    out.columns.reserve(types.size());
    for (const auto& t : types)
        out.columns.push_back(Column::flat(t.kind, DataChunk::DEFAULT_CAPACITY));
    return out;
}

void reserveChunk(DataChunk& out) {
    for (auto& c : out.columns)
        c.reserve(DataChunk::DEFAULT_CAPACITY);
}

bool envSwitchOn(const char* name) {
    const char* value = std::getenv(name);
    if (value == nullptr || *value == '\0')
        return false;
    return std::strcmp(value, "1") == 0 || std::strcmp(value, "true") == 0 || std::strcmp(value, "TRUE") == 0;
}

} // namespace

size_t CorrelatedVertexProbePhysicalOp::maxCachedRows() {
    return config::cvpCacheMaxRows();
}

size_t CorrelatedVertexProbePhysicalOp::maxBufferedMatches() {
    return config::envPositiveSize(config::kEnvCvpMaxBufferedMatches, kMaxBufferedMatches);
}

bool CorrelatedVertexProbePhysicalOp::legacyFallbackEnabled() {
    return envSwitchOn(config::kEnvCvpLegacyFallback);
}

folly::coro::AsyncGenerator<DataChunk> CorrelatedVertexProbePhysicalOp::executeChunk() {
    const bool legacy_fallback = legacyFallbackEnabled();
    if (!cache_built_ && !cache_disabled_) {
        cache_built_ = true;
        size_t total = 0;
        auto right_gen = cancellable(right_->executeChunkTraced());
        while (auto chunk = co_await right_gen.next()) {
            if (chunk->count == 0)
                continue;
            if (total + chunk->count > maxCachedRows()) {
                by_vertex_.clear();
                cache_disabled_ = true;
                break;
            }
            total += chunk->count;
            for (size_t r = 0; r < chunk->count; ++r) {
                VertexId vid = vertexIdOf(chunk->getValue(right_vertex_col_, r));
                if (vid == INVALID_VERTEX_ID)
                    continue;
                Row row;
                row.reserve(chunk->columns.size());
                for (size_t c = 0; c < chunk->columns.size(); ++c)
                    row.push_back(chunk->getValue(c, r));
                by_vertex_[vid].push_back(std::move(row));
            }
        }
    }

    auto left_gen = cancellable(left_->executeChunkTraced());
    while (auto left_chunk = co_await left_gen.next()) {
        if (left_chunk->count == 0)
            continue;

        DataChunk out = makeChunk(output_types_);
        reserveChunk(out);

        if (cache_disabled_ && !legacy_fallback) {
            // The right side is too large to cache. Execute it once for this
            // whole left chunk and buffer only the matching right rows. The
            // legacy path re-executed the right side once per left row, which
            // on SF30 c14 meant 2 full Person scans for 2 left rows.
            std::vector<std::vector<Row>> matches_by_left(left_chunk->count);
            std::unordered_map<VertexId, std::vector<size_t>> left_by_vid;
            left_by_vid.reserve(left_chunk->count * 2);
            for (size_t r = 0; r < left_chunk->count; ++r) {
                VertexId src = INVALID_VERTEX_ID;
                VertexId dst = INVALID_VERTEX_ID;
                if (!edgeEnds(left_chunk->getValue(left_edge_col_, r), src, dst))
                    continue;
                left_by_vid[src].push_back(r);
                if (dst != src)
                    left_by_vid[dst].push_back(r);
            }
            if (left_by_vid.empty())
                continue;

            const size_t max_buffered = maxBufferedMatches();
            size_t buffered = 0;
            bool overflow = false;
            auto right_gen = cancellable(right_->executeChunkTraced());
            while (auto right_chunk = co_await right_gen.next()) {
                for (size_t rr = 0; rr < right_chunk->count; ++rr) {
                    VertexId vid = vertexIdOf(right_chunk->getValue(right_vertex_col_, rr));
                    auto it = left_by_vid.find(vid);
                    if (it == left_by_vid.end())
                        continue;
                    if (buffered + it->second.size() > max_buffered) {
                        overflow = true;
                        break;
                    }
                    Row row;
                    row.reserve(right_chunk->columns.size());
                    for (size_t c = 0; c < right_chunk->columns.size(); ++c)
                        row.push_back(right_chunk->getValue(c, rr));
                    for (size_t left_row : it->second) {
                        matches_by_left[left_row].push_back(row);
                        ++buffered;
                    }
                }
                if (overflow)
                    break;
            }

            if (!overflow) {
                // Preserve the legacy order: left chunks in order, then for
                // each left row the matching right rows in right-stream order.
                for (size_t lr = 0; lr < left_chunk->count; ++lr) {
                    for (const auto& rr : matches_by_left[lr]) {
                        if (out.count >= DataChunk::DEFAULT_CAPACITY) {
                            out.sel = SelectionVector::identity(out.count);
                            co_yield std::move(out);
                            out = makeChunk(output_types_);
                            reserveChunk(out);
                        }
                        for (size_t lc = 0; lc < left_schema_.size(); ++lc) {
                            if (!out.columns[lc].copyValueFrom(left_chunk->columns[lc], lr, out.count))
                                out.columns[lc].setValue(out.count, left_chunk->getValue(lc, lr));
                        }
                        for (size_t rc = 0; rc < right_schema_.size(); ++rc)
                            out.columns[left_schema_.size() + rc].setValue(out.count, rr[rc]);
                        ++out.count;
                    }
                }
                if (out.count > 0) {
                    out.sel = SelectionVector::identity(out.count);
                    co_yield std::move(out);
                }
                // The batch fallback emitted the whole chunk, including its
                // residue; skip the generic end-of-chunk flush below.
                continue;
            }
            // The match buffer overflowed. Discard it and use the bounded
            // legacy path for this chunk (right side re-executed per left row).
        }

        for (size_t r = 0; r < left_chunk->count; ++r) {
            VertexId src = INVALID_VERTEX_ID;
            VertexId dst = INVALID_VERTEX_ID;
            if (!edgeEnds(left_chunk->getValue(left_edge_col_, r), src, dst))
                continue;

            if (cache_disabled_) {
                auto right_gen = cancellable(right_->executeChunkTraced());
                while (auto right_chunk = co_await right_gen.next()) {
                    for (size_t rr = 0; rr < right_chunk->count; ++rr) {
                        VertexId vid = vertexIdOf(right_chunk->getValue(right_vertex_col_, rr));
                        if (vid != src && vid != dst)
                            continue;
                        if (out.count >= DataChunk::DEFAULT_CAPACITY) {
                            out.sel = SelectionVector::identity(out.count);
                            co_yield std::move(out);
                            out = makeChunk(output_types_);
                            reserveChunk(out);
                        }
                        for (size_t lc = 0; lc < left_schema_.size(); ++lc) {
                            if (!out.columns[lc].copyValueFrom(left_chunk->columns[lc], r, out.count))
                                out.columns[lc].setValue(out.count, left_chunk->getValue(lc, r));
                        }
                        for (size_t rc = 0; rc < right_schema_.size(); ++rc) {
                            if (!out.columns[left_schema_.size() + rc].copyValueFrom(right_chunk->columns[rc], rr,
                                                                                     out.count))
                                out.columns[left_schema_.size() + rc].setValue(out.count,
                                                                               right_chunk->getValue(rc, rr));
                        }
                        ++out.count;
                    }
                }
                continue;
            }

            std::vector<const std::vector<Row>*> matches;
            auto add = [&](VertexId vid) {
                if (vid == INVALID_VERTEX_ID)
                    return;
                auto it = by_vertex_.find(vid);
                if (it != by_vertex_.end())
                    matches.push_back(&it->second);
            };
            add(src);
            if (dst != src)
                add(dst);

            for (const auto* list : matches) {
                for (const auto& rr : *list) {
                    if (out.count >= DataChunk::DEFAULT_CAPACITY) {
                        out.sel = SelectionVector::identity(out.count);
                        co_yield std::move(out);
                        out = makeChunk(output_types_);
                        reserveChunk(out);
                    }
                    for (size_t lc = 0; lc < left_schema_.size(); ++lc) {
                        if (!out.columns[lc].copyValueFrom(left_chunk->columns[lc], r, out.count))
                            out.columns[lc].setValue(out.count, left_chunk->getValue(lc, r));
                    }
                    for (size_t rc = 0; rc < right_schema_.size(); ++rc)
                        out.columns[left_schema_.size() + rc].setValue(out.count, rr[rc]);
                    ++out.count;
                }
            }
        }

        if (out.count > 0) {
            out.sel = SelectionVector::identity(out.count);
            co_yield std::move(out);
        }
    }
}

} // namespace compute
} // namespace eugraph
