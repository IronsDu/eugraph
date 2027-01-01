#include "query/physical_plan/operator/projection_extract_physical_op.hpp"
#include "common/config/env_vars.hpp"
#include "common/types/graph_types.hpp"
#include "query/dataset/cell_access.hpp"
#include "query/physical_plan/operator/property_value_convert.hpp"

#include <cstdlib>

namespace eugraph {
namespace compute {

namespace {

/// Resolve a vertex id from a column. Returns INVALID_VERTEX_ID for null/
/// non-vertex values. Caches the last (col, vid) so multiple specs reading
/// the same source column within one row do not re-parse the Value variant.
inline VertexId resolveVertexId(const DataChunk& chunk, size_t col, size_t row, size_t& cached_col,
                                VertexId& cached_vid) {
    if (col == cached_col)
        return cached_vid;
    VertexId vid = INVALID_VERTEX_ID;
    auto v = chunk.columns[col].getValue(row);
    if (std::holds_alternative<VertexRef>(v))
        vid = std::get<VertexRef>(v).id;
    else if (std::holds_alternative<VertexValuePtr>(v))
        vid = (*std::get<VertexValuePtr>(v)).id;
    cached_col = col;
    cached_vid = vid;
    return vid;
}

/// Resolve edge id and label id from a column. Same caching strategy as
/// resolveVertexId. Returns INVALID_EDGE_ID for null/non-edge values.
inline EdgeId resolveEdgeId(const DataChunk& chunk, size_t col, size_t row, size_t& cached_col, EdgeId& cached_eid,
                            EdgeLabelId& cached_label) {
    if (col == cached_col)
        return cached_eid;
    EdgeId eid = INVALID_EDGE_ID;
    EdgeLabelId elid = INVALID_EDGE_LABEL_ID;
    auto v = chunk.columns[col].getValue(row);
    if (std::holds_alternative<EdgeKey>(v)) {
        auto& ek = std::get<EdgeKey>(v);
        eid = ek.id;
        elid = ek.label_id;
    } else if (std::holds_alternative<EdgeValuePtr>(v)) {
        auto& ev = (*std::get<EdgeValuePtr>(v));
        eid = ev.id;
        elid = ev.label_id;
    }
    cached_col = col;
    cached_eid = eid;
    cached_label = elid;
    return eid;
}

} // namespace

std::string ProjectionExtractPhysicalOp::toString() const {
    std::string s = "ProjectionExtract(specs=[";
    for (size_t i = 0; i < specs_.size(); ++i) {
        if (i > 0)
            s += ", ";
        const auto& sp = specs_[i];
        s += sp.output_name;
        s += "<";
        switch (sp.kind) {
        case ColumnSpec::Kind::Passthrough:
            s += "pass";
            break;
        case ColumnSpec::Kind::LoadVertexProp:
            s += "vprop ";
            s += std::to_string(sp.label_id);
            s += ".";
            s += std::to_string(sp.prop_id);
            break;
        case ColumnSpec::Kind::LoadEdgeProp:
            s += "eprop ";
            s += std::to_string(sp.edge_label_id);
            s += ".";
            s += std::to_string(sp.prop_id);
            break;
        case ColumnSpec::Kind::LoadVertexLabels:
            s += "vlabels";
            break;
        case ColumnSpec::Kind::LoadEdgeType:
            s += "etype";
            break;
        case ColumnSpec::Kind::ConstructVertex:
            s += "ctor-vertex";
            break;
        case ColumnSpec::Kind::ConstructEdge:
            s += "ctor-edge";
            break;
        case ColumnSpec::Kind::LoadVertexPropCoalesce:
            s += "vprop-coalesce[";
            for (size_t c = 0; c < sp.coalesce_candidates.size(); ++c) {
                if (c > 0)
                    s += ",";
                s += std::to_string(sp.coalesce_candidates[c].first) + "." +
                     std::to_string(sp.coalesce_candidates[c].second);
            }
            s += "]";
            break;
        }
        s += ">";
    }
    s += "])";
    return s;
}

std::string ProjectionExtractPhysicalOp::profileDetails() const {
    std::string out = toString();
    bool has_coalesce = false;
    for (const auto& spec : specs_) {
        if (spec.kind == ColumnSpec::Kind::LoadVertexPropCoalesce) {
            has_coalesce = true;
            break;
        }
    }
    if (has_coalesce) {
        out += ", coalesceDedup=" + std::string(coalesce_dedup_enabled_ ? "1" : "0");
        out += ", coalesceRows=" + std::to_string(coalesce_rows_);
        out += ", coalesceLookups=" + std::to_string(coalesce_storage_lookups_);
        out += ", coalesceCacheHits=" + std::to_string(coalesce_cache_hits_);
    }
    return out;
}

std::atomic<uint64_t> ProjectionExtractPhysicalOp::deferred_label_filter_count_{0};

uint64_t ProjectionExtractPhysicalOp::deferredLabelFilterCount() noexcept {
    return deferred_label_filter_count_.load(std::memory_order_relaxed);
}

void ProjectionExtractPhysicalOp::resetDeferredLabelFilterCount() noexcept {
    deferred_label_filter_count_.store(0, std::memory_order_relaxed);
}

bool ProjectionExtractPhysicalOp::setRequiredLabels(size_t source_col, const std::vector<LabelId>& labels) {
    if (labels.empty())
        return false;
    bool attached = false;
    for (auto& spec : specs_) {
        if (spec.kind != ColumnSpec::Kind::LoadVertexPropCoalesce || spec.source_col != source_col)
            continue;
        spec.required_labels = labels;
        attached = true;
    }
    if (attached)
        deferred_label_filter_count_.fetch_add(1, std::memory_order_relaxed);
    return attached;
}

folly::coro::AsyncGenerator<DataChunk> ProjectionExtractPhysicalOp::executeChunk() {
    auto child_gen = cancellable(child_->executeChunkTraced());
    const bool dedup_enabled = std::getenv(config::kEnvPeCoalesceDedupOff) == nullptr;
    coalesce_dedup_enabled_ = dedup_enabled;
    coalesce_rows_ = 0;
    coalesce_storage_lookups_ = 0;
    coalesce_cache_hits_ = 0;

    // Reused across chunks/specs: ConstructVertex's vid->VertexValue maps.
    std::unordered_map<VertexId, VertexValuePtr> ctor_by_vid;
    std::unordered_map<VertexId, VertexValuePtr> ctor_anon_ptrs;
    if (read_only_ && persistent_vertex_prop_cache_.size() != specs_.size())
        persistent_vertex_prop_cache_.resize(specs_.size());
    if (read_only_ && dedup_enabled && persistent_vertex_coalesce_cache_.size() != specs_.size())
        persistent_vertex_coalesce_cache_.resize(specs_.size());

    bool has_label_filter = false;
    for (const auto& spec : specs_) {
        if (!spec.required_labels.empty()) {
            has_label_filter = true;
            break;
        }
    }

    auto buildCoalescedEntry = [&](const ColumnSpec& spec, const ISyncGraphDataStore::CoalescedVertexData& item) {
        CoalescedEntry entry;
        for (LabelId need : spec.required_labels) {
            if (!item.labels.count(need)) {
                entry.passes_required = false;
                break;
            }
        }
        int homes = 0;
        for (const auto& [lid, pid] : spec.coalesce_candidates) {
            (void)pid;
            if (lid == anon_label_id_)
                continue; // anon keys are forced to whole-vertex upstream
            if (item.labels.count(lid))
                ++homes;
        }
        if (homes > 1) {
            entry.ambiguous = true;
        } else if (homes == 1 && !item.values.empty()) {
            entry.value = item.values[0];
        }
        return entry;
    };

    while (auto chunk = co_await child_gen.next()) {
        const size_t row_count = chunk->numRows();
        const size_t n_specs = specs_.size();

        // Prefetch edge properties per LoadEdgeProp spec in one IO dispatch,
        // instead of awaiting a single-edge fetch for every row.
        std::vector<std::vector<std::optional<PropertyValue>>> edge_prop_cache(n_specs);
        std::vector<bool> edge_prop_all_int64(n_specs, false);
        for (size_t i = 0; i < n_specs; ++i) {
            const auto& spec = specs_[i];
            if (spec.kind != ColumnSpec::Kind::LoadEdgeProp)
                continue;
            std::vector<EdgeId> ids;
            ids.reserve(row_count);
            std::vector<size_t> value_for_row(row_count, SIZE_MAX);
            std::unordered_map<EdgeId, size_t> first_row_for_id;
            const Column& src_col = chunk->columns[spec.source_col];
            const bool src_edge_keys =
                src_col.form == VectorForm::FLAT && src_col.buffer && !src_col.buffer->edge_key_data.empty();
            const bool src_edge_values =
                src_col.form == VectorForm::FLAT && src_col.buffer && !src_col.buffer->edge_data.empty();
            for (size_t row = 0; row < row_count; ++row) {
                EdgeId eid = INVALID_EDGE_ID;
                EdgeLabelId elid = INVALID_EDGE_LABEL_ID;
                if (src_edge_keys) {
                    const auto& ek = src_col.buffer->edge_key_data[row];
                    eid = ek.id;
                    elid = ek.label_id;
                } else if (src_edge_values && row < src_col.buffer->edge_data.size() &&
                           src_col.buffer->edge_data[row]) {
                    // The column holds handles now; reserve() leaves a slot empty, so
                    // check it before binding the payload.
                    const auto& ev = *src_col.buffer->edge_data[row];
                    eid = ev.id;
                    elid = ev.label_id;
                } else {
                    const auto& v = src_col.getValue(row);
                    if (std::holds_alternative<EdgeKey>(v)) {
                        const auto& ek = std::get<EdgeKey>(v);
                        eid = ek.id;
                        elid = ek.label_id;
                    } else if (std::holds_alternative<EdgeValuePtr>(v)) {
                        const auto& ev = (*std::get<EdgeValuePtr>(v));
                        eid = ev.id;
                        elid = ev.label_id;
                    }
                }
                if (eid == INVALID_EDGE_ID || elid != spec.edge_label_id)
                    continue;
                auto [it, inserted] = first_row_for_id.emplace(eid, ids.size());
                if (!inserted) {
                    value_for_row[row] = it->second;
                } else {
                    ids.push_back(eid);
                    value_for_row[row] = ids.size() - 1;
                }
            }
            edge_prop_cache[i].resize(row_count);
            if (ids.empty())
                continue;
            auto values = co_await store_.getEdgePropertyBatch(spec.edge_label_id, ids, spec.prop_id);
            for (size_t row = 0; row < row_count; ++row) {
                const size_t vidx = value_for_row[row];
                // Duplicate rows share one value slot; copy (not move) so
                // every row keeps the property value.
                if (vidx != SIZE_MAX && vidx < values.size())
                    edge_prop_cache[i][row] = values[vidx];
            }

            // If every present value is an integer, publish the output column
            // as typed INT64 so downstream predicates avoid Value dispatch.
            bool any_value = false;
            bool all_int64 = true;
            for (const auto& pv : edge_prop_cache[i]) {
                if (!pv.has_value())
                    continue;
                any_value = true;
                if (!std::holds_alternative<int64_t>(*pv)) {
                    all_int64 = false;
                    break;
                }
            }
            if (any_value && all_int64)
                edge_prop_all_int64[i] = true;
        }

        // Batch-prefetch single-property / label reads as well: LoadVertexProp
        // used to issue one co_await per row, so an Expand of 52k messages with
        // friend.firstName/lastName meant 100k+ async point reads. Collect the
        // unique ids per spec, issue one batch per spec, then fan the results
        // back out to rows.
        std::vector<std::vector<std::optional<PropertyValue>>> vertex_prop_cache(n_specs);
        std::vector<std::vector<std::optional<LabelIdSet>>> vertex_labels_cache(n_specs);
        // Legacy fallback cache (used only when EUGRAPH_PE_COALESCE_DEDUP_OFF is set).
        std::vector<std::vector<std::optional<LabelIdSet>>> label_filter_cache(n_specs);
        for (size_t i = 0; i < n_specs; ++i) {
            const auto& spec = specs_[i];
            if (spec.kind != ColumnSpec::Kind::LoadVertexProp && spec.kind != ColumnSpec::Kind::LoadVertexLabels)
                continue;

            const Column& src_col = chunk->columns[spec.source_col];
            std::vector<VertexId> ids;
            std::vector<size_t> value_for_row(row_count, SIZE_MAX);
            std::unordered_map<VertexId, size_t> index_of;
            index_of.reserve(row_count);
            for (size_t row = 0; row < row_count; ++row) {
                const VertexId vid = columnVertexId(src_col, row);
                if (vid == INVALID_VERTEX_ID)
                    continue;
                auto [it, inserted] = index_of.try_emplace(vid, ids.size());
                if (inserted)
                    ids.push_back(vid);
                value_for_row[row] = it->second;
            }
            if (ids.empty())
                continue;

            if (spec.kind == ColumnSpec::Kind::LoadVertexProp) {
                vertex_prop_cache[i].resize(row_count);
                if (read_only_) {
                    auto& cache = persistent_vertex_prop_cache_[i];
                    std::vector<VertexId> miss_ids;
                    std::vector<size_t> miss_idx;
                    for (size_t idx = 0; idx < ids.size(); ++idx) {
                        if (cache.find(ids[idx]) == cache.end()) {
                            miss_ids.push_back(ids[idx]);
                            miss_idx.push_back(idx);
                        }
                    }
                    if (!miss_ids.empty()) {
                        auto values = co_await store_.batchGetVertexProperties(miss_ids, spec.label_id,
                                                                               std::vector<uint16_t>{spec.prop_id});
                        for (size_t m = 0; m < miss_ids.size(); ++m) {
                            std::optional<PropertyValue> pv;
                            if (m < values.size() && values[m].has_value()) {
                                const auto& props = *values[m];
                                if (props.size() > spec.prop_id && props[spec.prop_id].has_value())
                                    pv = props[spec.prop_id];
                            }
                            cache.emplace(miss_ids[m], std::move(pv));
                        }
                    }
                    for (size_t row = 0; row < row_count; ++row) {
                        const size_t idx = value_for_row[row];
                        if (idx == SIZE_MAX)
                            continue;
                        auto it = cache.find(ids[idx]);
                        if (it != cache.end() && it->second.has_value())
                            vertex_prop_cache[i][row] = it->second;
                    }
                    if (cache.size() > kMaxPersistentPropCacheEntries)
                        cache.clear();
                } else {
                    auto values = co_await store_.batchGetVertexProperties(ids, spec.label_id,
                                                                           std::vector<uint16_t>{spec.prop_id});
                    for (size_t row = 0; row < row_count; ++row) {
                        const size_t idx = value_for_row[row];
                        if (idx == SIZE_MAX || idx >= values.size() || !values[idx].has_value())
                            continue;
                        const auto& props = *values[idx];
                        if (props.size() > spec.prop_id && props[spec.prop_id].has_value())
                            vertex_prop_cache[i][row] = props[spec.prop_id];
                    }
                }
            } else {
                auto labels = co_await store_.getVertexLabelsBatch(ids);
                vertex_labels_cache[i].resize(row_count);
                for (size_t row = 0; row < row_count; ++row) {
                    const size_t idx = value_for_row[row];
                    if (idx == SIZE_MAX || idx >= labels.size())
                        continue;
                    LabelIdSet ids_set = labels[idx];
                    ids_set.erase(INVALID_LABEL_ID);
                    vertex_labels_cache[i][row] = std::move(ids_set);
                }
            }
        }

        // Prefetch coalesced multi-candidate vertex properties. Deduplicate
        // VertexIds per chunk (and reuse across chunks on read-only statements,
        // bounded by kMaxPersistentPropCacheEntries) so repeated vertices in
        // joins/expands/VLE do not re-seek storage per row.
        std::vector<std::vector<CoalescedEntry>> coalesce_entries(n_specs);
        std::vector<std::vector<size_t>> coalesce_row_idx(n_specs);
        std::vector<std::vector<std::vector<PropertyValue>>> vertex_coalesce_cache(n_specs);
        for (size_t i = 0; i < n_specs; ++i) {
            const auto& spec = specs_[i];
            if (spec.kind != ColumnSpec::Kind::LoadVertexPropCoalesce)
                continue;

            if (dedup_enabled) {
                const Column& src_col = chunk->columns[spec.source_col];
                std::vector<VertexId> ids;
                auto& value_for_row = coalesce_row_idx[i];
                value_for_row.assign(row_count, SIZE_MAX);
                folly::F14FastMap<VertexId, size_t> index_of;
                index_of.reserve(std::min<size_t>(row_count, 65536));
                uint64_t non_null_rows = 0;
                for (size_t row = 0; row < row_count; ++row) {
                    const VertexId vid = columnVertexId(src_col, row);
                    if (vid == INVALID_VERTEX_ID)
                        continue;
                    ++non_null_rows;
                    auto [it, inserted] = index_of.try_emplace(vid, ids.size());
                    if (inserted)
                        ids.push_back(vid);
                    value_for_row[row] = it->second;
                }
                coalesce_rows_ += non_null_rows;
                if (ids.empty())
                    continue;

                auto& entries = coalesce_entries[i];
                entries.resize(ids.size());
                if (read_only_) {
                    auto& cache = persistent_vertex_coalesce_cache_[i];
                    std::vector<VertexId> miss_ids;
                    std::vector<size_t> miss_idx;
                    for (size_t idx = 0; idx < ids.size(); ++idx) {
                        auto it = cache.find(ids[idx]);
                        if (it != cache.end()) {
                            entries[idx] = it->second;
                            ++coalesce_cache_hits_;
                        } else {
                            miss_ids.push_back(ids[idx]);
                            miss_idx.push_back(idx);
                        }
                    }
                    if (!miss_ids.empty()) {
                        coalesce_storage_lookups_ += miss_ids.size();
                        auto data = co_await store_.batchGetVertexCoalesceData(miss_ids, spec.coalesce_candidates);
                        const bool insert_cache = cache.size() + miss_ids.size() <= kMaxPersistentPropCacheEntries;
                        if (insert_cache)
                            cache.reserve(cache.size() + miss_ids.size());
                        for (size_t m = 0; m < miss_ids.size() && m < data.size(); ++m) {
                            CoalescedEntry entry = buildCoalescedEntry(spec, data[m]);
                            entries[miss_idx[m]] = entry;
                            if (insert_cache)
                                cache.emplace(miss_ids[m], std::move(entry));
                        }
                        if (!insert_cache && cache.size() > kMaxPersistentPropCacheEntries)
                            cache.clear();
                    }
                } else {
                    coalesce_storage_lookups_ += ids.size();
                    auto data = co_await store_.batchGetVertexCoalesceData(ids, spec.coalesce_candidates);
                    for (size_t idx = 0; idx < ids.size() && idx < data.size(); ++idx)
                        entries[idx] = buildCoalescedEntry(spec, data[idx]);
                }
            } else {
                vertex_coalesce_cache[i].resize(row_count);
                std::vector<VertexId> ref_vids;
                std::vector<size_t> ref_rows;
                for (size_t row = 0; row < row_count; ++row) {
                    size_t vid_cache_col = SIZE_MAX;
                    VertexId vid_cache = INVALID_VERTEX_ID;
                    VertexId vid = resolveVertexId(*chunk, spec.source_col, row, vid_cache_col, vid_cache);
                    if (vid == INVALID_VERTEX_ID)
                        continue;
                    ref_vids.push_back(vid);
                    ref_rows.push_back(row);
                }
                coalesce_rows_ += ref_vids.size();
                if (ref_vids.empty())
                    continue;
                coalesce_storage_lookups_ += ref_vids.size();
                auto data = co_await store_.batchGetVertexCoalesceData(ref_vids, spec.coalesce_candidates);
                label_filter_cache[i].resize(row_count);
                for (size_t j = 0; j < ref_vids.size() && j < data.size(); ++j) {
                    for (auto& value : data[j].values)
                        vertex_coalesce_cache[i][ref_rows[j]].push_back(std::move(value));
                    label_filter_cache[i][ref_rows[j]] = std::move(data[j].labels);
                }
            }
        }

        // Prefetch vertex labels + full properties for ConstructVertex specs in
        // batch, instead of one labels fetch and one properties fetch per row.
        // The cache stores **shared handles**: the same bound vertex repeated across
        // rows (friend/countryX/countryY after an Expand) is materialized once and
        // shared, instead of deep-copying its labels+properties map per row.
        std::vector<std::vector<VertexValuePtr>> vertex_ctor_cache(n_specs);
        for (size_t i = 0; i < n_specs; ++i) {
            const auto& spec = specs_[i];
            if (spec.kind != ColumnSpec::Kind::ConstructVertex)
                continue;
            vertex_ctor_cache[i].resize(row_count);

            std::vector<VertexId> ref_vids;
            std::vector<size_t> ref_rows;
            std::vector<size_t> ref_unique_idx;
            folly::F14FastMap<VertexId, size_t> ctor_unique_of;
            std::vector<size_t> anon_rows; // value-source rows that still need anon props
            for (size_t row = 0; row < row_count; ++row) {
                const auto& v = chunk->columns[spec.source_col].getValue(row);
                if (std::holds_alternative<VertexValuePtr>(v)) {
                    VertexValuePtr src = std::get<VertexValuePtr>(v);
                    const bool strip_invalid =
                        src && src->labels.has_value() && src->labels->count(INVALID_LABEL_ID) > 0;
                    const bool need_anon = anon_label_id_ != INVALID_LABEL_ID && src && src->labels.has_value() &&
                                           src->labels->count(anon_label_id_) > 0 &&
                                           src->properties.count(anon_label_id_) == 0;
                    if (src && !strip_invalid && !need_anon) {
                        // 只读路径：直接共享同一个 VertexValue ✓
                        vertex_ctor_cache[i][row] = std::move(src);
                    } else if (src) {
                        // 需要清理标签/补 anon 属性时才写时复制，避免污染其它行。
                        auto copy = std::make_shared<VertexValue>(*src);
                        if (copy->labels.has_value()) {
                            LabelIdSet labels = *copy->labels;
                            labels.erase(INVALID_LABEL_ID);
                            copy->labels = std::move(labels);
                        }
                        vertex_ctor_cache[i][row] = std::move(copy);
                        if (need_anon)
                            anon_rows.push_back(row);
                    }
                } else {
                    VertexId vid = INVALID_VERTEX_ID;
                    if (std::holds_alternative<VertexRef>(v))
                        vid = std::get<VertexRef>(v).id;
                    else if (std::holds_alternative<int64_t>(v))
                        vid = static_cast<VertexId>(std::get<int64_t>(v));
                    if (vid == INVALID_VERTEX_ID)
                        continue;
                    if (read_only_) {
                        auto cached = persistent_ctor_cache_.find(vid);
                        if (cached != persistent_ctor_cache_.end()) {
                            vertex_ctor_cache[i][row] = cached->second;
                            continue;
                        }
                    }
                    if (dedup_enabled) {
                        auto [it, inserted] = ctor_unique_of.try_emplace(vid, ref_vids.size());
                        if (inserted)
                            ref_vids.push_back(vid);
                        ref_rows.push_back(row);
                        ref_unique_idx.push_back(it->second);
                    } else {
                        ref_vids.push_back(vid);
                        ref_rows.push_back(row);
                    }
                }
            }

            if (!ref_vids.empty()) {
                auto labels_batch = co_await store_.getVertexLabelsBatch(ref_vids);
                auto& by_vid = ctor_by_vid;
                by_vid.clear();
                by_vid.reserve(ref_vids.size());
                if (dedup_enabled) {
                    std::vector<VertexValuePtr> unique_objs(ref_vids.size());
                    for (size_t u = 0; u < ref_vids.size() && u < labels_batch.size(); ++u) {
                        const VertexId vid = ref_vids[u];
                        auto vv = std::make_shared<VertexValue>();
                        vv->id = vid;
                        LabelIdSet labels = std::move(labels_batch[u]);
                        labels.erase(INVALID_LABEL_ID);
                        vv->labels = std::move(labels);
                        by_vid.emplace(vid, vv);
                        unique_objs[u] = std::move(vv);
                    }
                    for (size_t r = 0; r < ref_rows.size(); ++r) {
                        const size_t u = ref_unique_idx[r];
                        if (u < unique_objs.size())
                            vertex_ctor_cache[i][ref_rows[r]] = unique_objs[u];
                    }
                } else {
                    for (size_t j = 0; j < ref_vids.size() && j < labels_batch.size(); ++j) {
                        const VertexId vid = ref_vids[j];
                        auto [it, inserted] = by_vid.try_emplace(vid);
                        if (inserted) {
                            auto vv = std::make_shared<VertexValue>();
                            vv->id = vid;
                            LabelIdSet labels = labels_batch[j];
                            labels.erase(INVALID_LABEL_ID);
                            vv->labels = std::move(labels);
                            it->second = std::move(vv);
                        }
                        vertex_ctor_cache[i][ref_rows[j]] = it->second;
                    }
                }

                std::unordered_map<LabelId, std::vector<VertexId>> ids_by_label;
                for (const auto& [vid, vv] : by_vid) {
                    if (!vv->labels.has_value())
                        continue;
                    for (LabelId lid : *vv->labels)
                        ids_by_label[lid].push_back(vid);
                }
                for (const auto& [lid, ids] : ids_by_label) {
                    auto props = co_await store_.batchGetVertexProperties(ids, lid, {});
                    for (size_t j = 0; j < ids.size() && j < props.size(); ++j) {
                        if (props[j].has_value())
                            by_vid[ids[j]]->properties[lid] = std::move(*props[j]);
                    }
                }

                if (read_only_) {
                    // Bounded: a PC re-executes its sub-plan per row; caching the
                    // constant correlated vertices here avoids rebuilding them
                    // (and re-reading their properties) on every execution.
                    constexpr size_t kPersistentCtorLimit = 8192;
                    for (const auto& [vid, vv] : by_vid) {
                        if (persistent_ctor_cache_.size() >= kPersistentCtorLimit)
                            break;
                        persistent_ctor_cache_.emplace(vid, vv);
                    }
                }

                if (anon_label_id_ != INVALID_LABEL_ID) {
                    // 只对真的带 anon 标签的 vid 查 anon 属性（避免每行一次空查询）。
                    std::vector<VertexId> anon_ids;
                    for (const auto& [vid, vv] : by_vid) {
                        if (vv->labels.has_value() && vv->labels->count(anon_label_id_) &&
                            !vv->properties.count(anon_label_id_))
                            anon_ids.push_back(vid);
                    }
                    if (!anon_ids.empty()) {
                        auto anon_props = co_await store_.batchGetVertexProperties(anon_ids, anon_label_id_, {});
                        for (size_t j = 0; j < anon_ids.size() && j < anon_props.size(); ++j) {
                            if (anon_props[j].has_value())
                                by_vid[anon_ids[j]]->properties[anon_label_id_] = std::move(*anon_props[j]);
                        }
                    }
                }
            }

            if (!anon_rows.empty()) {
                auto& anon_ptrs = ctor_anon_ptrs;
                anon_ptrs.clear();
                std::vector<VertexId> anon_ids;
                for (size_t row : anon_rows) {
                    const VertexValuePtr& vv = vertex_ctor_cache[i][row];
                    if (!vv)
                        continue;
                    if (anon_ptrs.try_emplace(vv->id, vv).second)
                        anon_ids.push_back(vv->id);
                }
                if (!anon_ids.empty()) {
                    auto anon_props = co_await store_.batchGetVertexProperties(anon_ids, anon_label_id_, {});
                    for (size_t j = 0; j < anon_ids.size() && j < anon_props.size(); ++j) {
                        if (anon_props[j].has_value())
                            anon_ptrs[anon_ids[j]]->properties[anon_label_id_] = std::move(*anon_props[j]);
                    }
                }
            }
        }

        // Deferred destination-label filters (see
        // docs/query/engine/operators/projection.md): the Expand that
        // would have dropped these rows already emitted them; dropping here,
        // before any downstream operator sees the row, is equivalent.
        std::vector<uint32_t> kept_rows;
        if (has_label_filter) {
            std::vector<uint8_t> keep(row_count, 1);
            for (size_t i = 0; i < n_specs; ++i) {
                const auto& spec = specs_[i];
                if (spec.required_labels.empty())
                    continue;
                if (dedup_enabled) {
                    const auto& row_idx = coalesce_row_idx[i];
                    const auto& entries = coalesce_entries[i];
                    for (size_t row = 0; row < row_count; ++row) {
                        if (!keep[row])
                            continue;
                        if (row >= row_idx.size() || row_idx[row] == SIZE_MAX || row_idx[row] >= entries.size() ||
                            !entries[row_idx[row]].passes_required) {
                            keep[row] = 0;
                        }
                    }
                } else {
                    for (size_t row = 0; row < row_count; ++row) {
                        if (!keep[row])
                            continue;
                        if (row >= label_filter_cache[i].size() || !label_filter_cache[i][row]) {
                            keep[row] = 0;
                            continue;
                        }
                        for (LabelId need : spec.required_labels) {
                            if (!label_filter_cache[i][row]->count(need)) {
                                keep[row] = 0;
                                break;
                            }
                        }
                    }
                }
            }
            kept_rows.reserve(row_count);
            for (size_t row = 0; row < row_count; ++row) {
                if (keep[row])
                    kept_rows.push_back(static_cast<uint32_t>(row));
            }
        }

        const size_t out_rows = has_label_filter ? kept_rows.size() : row_count;
        const bool partial_filter = has_label_filter && out_rows < row_count;

        SelectionVector flat_filter_sel;
        if (dedup_enabled && partial_filter) {
            flat_filter_sel.is_identity = false;
            flat_filter_sel.indices = kept_rows;
            flat_filter_sel.count = out_rows;
        }

        DataChunk output;
        output.columns.reserve(n_specs);
        std::vector<bool> passthrough_done(n_specs, false);
        bool needs_row_loop = false;
        for (size_t i = 0; i < n_specs; ++i) {
            const auto& spec = specs_[i];
            binder::BoundTypeKind kind = spec.output_type.kind;
            if (spec.kind == ColumnSpec::Kind::Passthrough && spec.source_col < chunk->columns.size()) {
                const Column& src = chunk->columns[spec.source_col];
                kind = src.type;
                if (src.isConstant()) {
                    output.columns.push_back(Column::constant(src.getValue(0)));
                    passthrough_done[i] = true;
                    continue;
                }
                if (dedup_enabled) {
                    if (!partial_filter) {
                        output.columns.push_back(src);
                        passthrough_done[i] = true;
                        continue;
                    }
                    if ((src.form == VectorForm::FLAT || src.form == VectorForm::DICTIONARY) && src.buffer) {
                        if (src.form == VectorForm::FLAT) {
                            output.columns.push_back(Column::dict(src.buffer, flat_filter_sel));
                        } else {
                            SelectionVector mapped;
                            mapped.is_identity = false;
                            mapped.indices.reserve(out_rows);
                            for (uint32_t physical : kept_rows)
                                mapped.indices.push_back(src.dict_sel[physical]);
                            mapped.count = out_rows;
                            output.columns.push_back(Column::dict(src.buffer, std::move(mapped)));
                        }
                        passthrough_done[i] = true;
                        continue;
                    }
                }
            }
            if (spec.kind == ColumnSpec::Kind::LoadEdgeProp && edge_prop_all_int64[i])
                kind = binder::BoundTypeKind::INT64;
            output.columns.push_back(Column::flat(kind, out_rows));
            needs_row_loop = true;
        }
        output.count = out_rows;

        if (!needs_row_loop || out_rows == 0) {
            co_yield std::move(output);
            continue;
        }

        // Per-row caches so multiple specs reading the same source column share
        // the resolved id and (for Construct*) the constructed entity.
        // Per-row entity caches avoid re-issuing labels+properties I/O when
        // the same variable is consumed by multiple output columns.
        struct RowCache {
            size_t vid_col = SIZE_MAX;
            VertexId vid = INVALID_VERTEX_ID;
            size_t eid_col = SIZE_MAX;
            EdgeId eid = INVALID_EDGE_ID;
            EdgeLabelId eid_label = INVALID_EDGE_LABEL_ID;
            // source_col → constructed VertexValue (ConstructVertex)
            std::unordered_map<size_t, VertexValue> vertex_obj;
            // source_col → constructed EdgeValue (ConstructEdge)
            std::unordered_map<size_t, EdgeValue> edge_obj;
            // source_col → resolved labels (LoadVertexLabels / ConstructVertex)
            std::unordered_map<size_t, LabelIdSet> labels;

            /// Reset for the next row. The maps keep their bucket arrays, which is
            /// the point: constructing a fresh RowCache per row made every first
            /// insert allocate a bucket array, and the per-row maps are exactly
            /// where the profiler put the remaining cost (the emplace into
            /// edge_obj). Values are owned by the maps, so clearing releases them
            /// and leaves nothing dangling.
            void clear() {
                vid_col = SIZE_MAX;
                vid = INVALID_VERTEX_ID;
                eid_col = SIZE_MAX;
                eid = INVALID_EDGE_ID;
                eid_label = INVALID_EDGE_LABEL_ID;
                vertex_obj.clear();
                edge_obj.clear();
                labels.clear();
            }
        };

        // Reused across rows so the maps' bucket arrays are allocated once per
        // chunk rather than once per row.
        RowCache rc;
        for (size_t dst_row = 0; dst_row < out_rows; ++dst_row) {
            const size_t row = has_label_filter ? static_cast<size_t>(kept_rows[dst_row]) : dst_row;
            rc.clear();
            for (size_t i = 0; i < n_specs; ++i) {
                if (passthrough_done[i])
                    continue;
                const auto& spec = specs_[i];
                switch (spec.kind) {
                case ColumnSpec::Kind::Passthrough: {
                    if (output.columns[i].isConstant())
                        break;
                    if (!output.columns[i].copyValueFrom(chunk->columns[spec.source_col], row, dst_row))
                        output.columns[i].setValue(dst_row, chunk->columns[spec.source_col].getValue(row));
                    break;
                }
                case ColumnSpec::Kind::LoadVertexProp: {
                    if (row < vertex_prop_cache[i].size() && vertex_prop_cache[i][row].has_value()) {
                        if (!setColumnFromPropertyValue(output.columns[i], dst_row, *vertex_prop_cache[i][row]))
                            output.columns[i].setValue(dst_row, propertyValueToValue(*vertex_prop_cache[i][row]));
                    } else {
                        output.columns[i].setNull(dst_row);
                    }
                    break;
                }
                case ColumnSpec::Kind::LoadVertexPropCoalesce: {
                    if (dedup_enabled) {
                        const auto& row_idx = coalesce_row_idx[i];
                        const auto& entries = coalesce_entries[i];
                        if (row < row_idx.size() && row_idx[row] != SIZE_MAX && row_idx[row] < entries.size()) {
                            const auto& entry = entries[row_idx[row]];
                            if (entry.ambiguous) {
                                throw std::runtime_error("AmbiguousProperty: property '" + spec.property_name +
                                                         "' exists in multiple places on this vertex; use n::<Label>." +
                                                         spec.property_name + " to select one");
                            }
                            if (entry.value.has_value()) {
                                if (!setColumnFromPropertyValue(output.columns[i], dst_row, *entry.value))
                                    output.columns[i].setValue(dst_row, propertyValueToValue(*entry.value));
                            } else {
                                output.columns[i].setNull(dst_row);
                            }
                        } else {
                            output.columns[i].setNull(dst_row);
                        }
                    } else if (row < vertex_coalesce_cache[i].size()) {
                        const auto& values = vertex_coalesce_cache[i][row];
                        // HOME-BASED ambiguity: a declared column counts even
                        // when its value is NULL. Two held labels declaring the
                        // key is ambiguous (strong-weak-hybrid.md §4).
                        int homes = 0;
                        const LabelIdSet* labels = nullptr;
                        if (row < label_filter_cache[i].size() && label_filter_cache[i][row])
                            labels = &*label_filter_cache[i][row];
                        if (labels) {
                            for (const auto& [lid, pid] : spec.coalesce_candidates) {
                                if (lid == anon_label_id_)
                                    continue; // anon keys are forced to whole-vertex upstream
                                if (labels->count(lid))
                                    homes++;
                            }
                        } else {
                            homes = static_cast<int>(values.size());
                        }
                        if (homes > 1) {
                            throw std::runtime_error("AmbiguousProperty: property '" + spec.property_name +
                                                     "' exists in multiple places on this vertex; use n::<Label>." +
                                                     spec.property_name + " to select one");
                        }
                        if (homes == 1 && !values.empty()) {
                            if (!setColumnFromPropertyValue(output.columns[i], dst_row, values[0]))
                                output.columns[i].setValue(dst_row, propertyValueToValue(values[0]));
                        } else {
                            output.columns[i].setNull(dst_row);
                        }
                    } else {
                        output.columns[i].setNull(dst_row);
                    }
                    break;
                }
                case ColumnSpec::Kind::LoadEdgeProp: {
                    if (row < edge_prop_cache[i].size()) {
                        const auto& pv = edge_prop_cache[i][row];
                        if (!pv.has_value()) {
                            output.columns[i].setNull(dst_row);
                        } else if (!setColumnFromPropertyValue(output.columns[i], dst_row, *pv)) {
                            output.columns[i].setValue(dst_row, propertyValueToValue(*pv));
                        }
                    } else {
                        output.columns[i].setNull(dst_row);
                    }
                    break;
                }
                case ColumnSpec::Kind::LoadVertexLabels: {
                    if (row >= vertex_labels_cache[i].size() || !vertex_labels_cache[i][row].has_value())
                        break;
                    ListValue lv;
                    for (auto lid : *vertex_labels_cache[i][row]) {
                        auto nit = vertex_label_names_.find(lid);
                        if (nit != vertex_label_names_.end())
                            lv.elements.push_back(ValueStorage{Value(nit->second)});
                    }
                    output.columns[i].setValue(dst_row, Value(mk<ListValue>(std::move(lv))));
                    break;
                }
                case ColumnSpec::Kind::LoadEdgeType: {
                    EdgeId eid = resolveEdgeId(*chunk, spec.source_col, row, rc.eid_col, rc.eid, rc.eid_label);
                    if (eid == INVALID_EDGE_ID || rc.eid_label == INVALID_EDGE_LABEL_ID)
                        break;
                    auto nit = edge_label_names_.find(rc.eid_label);
                    if (nit != edge_label_names_.end())
                        output.columns[i].setValue(dst_row, Value(nit->second));
                    break;
                }
                case ColumnSpec::Kind::ConstructVertex: {
                    if (row < vertex_ctor_cache[i].size() && vertex_ctor_cache[i][row]) {
                        // 同一 (spec, vid) 在批内共享同一个 VertexValue ✓；这里只发布
                        // handle，不再按行 deep-copy（payload 是 labels+properties map）。
                        VertexValuePtr vv = vertex_ctor_cache[i][row];
                        if (!output.columns[i].setVertexValue(dst_row, vv))
                            output.columns[i].setValue(dst_row, Value(std::move(vv)));
                    } else {
                        output.columns[i].setNull(dst_row);
                    }
                    break;
                }
                case ColumnSpec::Kind::ConstructEdge: {
                    auto eit = rc.edge_obj.find(spec.source_col);
                    if (eit == rc.edge_obj.end()) {
                        auto v = chunk->columns[spec.source_col].getValue(row);
                        EdgeValue ev;
                        if (std::holds_alternative<EdgeKey>(v)) {
                            const auto& ek = std::get<EdgeKey>(v);
                            ev.id = ek.id;
                            ev.src_id = ek.src_id;
                            ev.dst_id = ek.dst_id;
                            ev.label_id = ek.label_id;
                        } else if (std::holds_alternative<EdgeValuePtr>(v)) {
                            ev = (*std::get<EdgeValuePtr>(v));
                        } else {
                            break;
                        }
                        if (ev.id == INVALID_EDGE_ID || ev.label_id == INVALID_EDGE_LABEL_ID)
                            break;
                        if (!ev.properties.has_value()) {
                            // 无属性边（如 HAS_CREATOR / IS_LOCATED_IN）不需要查 eprop 表：
                            // 大结果集上每行一次空查会放大成数万次 WT search。
                            auto pc = edge_prop_counts_.find(ev.label_id);
                            const bool may_have_props = pc == edge_prop_counts_.end() || pc->second > 0;
                            if (may_have_props) {
                                auto props = co_await store_.getEdgeProperties(ev.label_id, ev.id);
                                if (props.has_value())
                                    ev.properties = std::move(*props);
                            }
                        }
                        rc.eid_col = spec.source_col;
                        rc.eid = ev.id;
                        rc.eid_label = ev.label_id;
                        eit = rc.edge_obj.emplace(spec.source_col, std::move(ev)).first;
                    }
                    // eit->second may be reused by a later spec naming the same
                    // source column, so copy rather than move -- but assign the typed
                    // payload directly instead of wrapping it in a Value, which would
                    // deep-copy it once more.
                    auto ev = mk<EdgeValue>(eit->second);
                    if (!output.columns[i].setEdgeValue(dst_row, ev))
                        output.columns[i].setValue(dst_row, Value(std::move(ev)));
                    break;
                }
                }
            }
        }

        co_yield std::move(output);
    }
}

} // namespace compute
} // namespace eugraph

namespace eugraph {
namespace compute {

void ProjectionExtractPhysicalOp::explain(ExplainNode& node, const ExplainContext& ctx) const {
    ExplainContext local = ctx;
    if (local.schema == nullptr && !vertex_label_names_.empty()) {
        // Names are already available in the operator maps; keep the context
        // schema-less and use those maps below.
    }
    node.operator_name = "ProjectionExtract";
    std::string materialize;
    std::string loads;
    for (const auto& sp : specs_) {
        switch (sp.kind) {
        case ColumnSpec::Kind::Passthrough:
            if (ctx.verbose)
                loads += (loads.empty() ? "" : ", ") + sp.output_name;
            break;
        case ColumnSpec::Kind::LoadVertexProp:
        case ColumnSpec::Kind::LoadVertexPropCoalesce: {
            std::string label;
            auto vit = vertex_label_names_.find(sp.label_id);
            if (vit != vertex_label_names_.end())
                label = vit->second;
            else if (sp.label_id != INVALID_LABEL_ID)
                label = explainLabelName(sp.label_id, local);
            std::string prop = sp.property_name;
            if (prop.empty() && sp.label_id != INVALID_LABEL_ID)
                prop = explainPropertyName(sp.label_id, sp.prop_id, local);
            if (prop.empty())
                prop = "prop#" + std::to_string(sp.prop_id);
            std::string owner;
            if (sp.source_col < input_schema_.size())
                owner = explainVariableName(input_schema_[sp.source_col]);
            std::string display = owner.empty() ? (label.empty() ? prop : label + "." + prop) : owner + "." + prop;
            loads += (loads.empty() ? "" : ", ") + display;
            break;
        }
        case ColumnSpec::Kind::LoadEdgeProp: {
            auto eit = edge_label_names_.find(sp.edge_label_id);
            std::string label =
                eit != edge_label_names_.end() ? eit->second : explainEdgeLabelName(sp.edge_label_id, local);
            std::string prop = explainEdgePropertyName(sp.edge_label_id, sp.prop_id, local);
            std::string owner;
            if (sp.source_col < input_schema_.size())
                owner = explainVariableName(input_schema_[sp.source_col]);
            loads += (loads.empty() ? "" : ", ") + (owner.empty() ? label + "." + prop : owner + "." + prop);
            break;
        }
        case ColumnSpec::Kind::LoadVertexLabels: {
            std::string owner = sp.source_col < input_schema_.size() ? explainVariableName(input_schema_[sp.source_col])
                                                                     : explainVariableName(sp.output_name);
            loads += (loads.empty() ? "" : ", ") + owner + ".labels";
            break;
        }
        case ColumnSpec::Kind::LoadEdgeType: {
            std::string owner = sp.source_col < input_schema_.size() ? explainVariableName(input_schema_[sp.source_col])
                                                                     : explainVariableName(sp.output_name);
            loads += (loads.empty() ? "" : ", ") + owner + ".type";
            break;
        }
        case ColumnSpec::Kind::ConstructVertex:
        case ColumnSpec::Kind::ConstructEdge: {
            std::string name = sp.output_name;
            if (!ctx.verbose && name.rfind("__pe", 0) == 0) {
                name = sp.source_col < input_schema_.size()
                           ? explainVariableName(input_schema_[sp.source_col])
                           : (sp.kind == ColumnSpec::Kind::ConstructVertex ? "vertex" : "edge");
            }
            materialize += (materialize.empty() ? "" : ", ") + name;
            break;
        }
        }
    }
    if (!materialize.empty())
        node.details.push_back("materialize=[" + materialize + "]");
    if (!loads.empty())
        node.details.push_back("load=[" + loads + "]");
    std::vector<LabelId> filter_labels;
    for (const auto& sp : specs_)
        for (LabelId lid : sp.required_labels)
            if (std::find(filter_labels.begin(), filter_labels.end(), lid) == filter_labels.end())
                filter_labels.push_back(lid);
    if (!filter_labels.empty())
        node.details.push_back("filterLabels=[" + explainLabelList(filter_labels, local) + "]");
}

} // namespace compute
} // namespace eugraph
