#include "storage/data/sync_graph_data_store.hpp"
#include <folly/Function.h>

#include "common/config/env_vars.hpp"
#include "storage/session/graph_session.hpp"
#include "storage/stats/stats_journal.hpp"
#include "storage/stats/stats_snapshot.hpp"
#include "storage/stats/stats_test_hooks.hpp"
#include "storage/wt_table_ops.hpp"

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <numeric>
#include <spdlog/spdlog.h>
#include <thread>
#include <unordered_map>
#include <unordered_set>

#include "storage/index/index_delta_codec.hpp"
#include "storage/kv/index_key_codec.hpp"

#include "storage/storage_op_metrics.hpp"

namespace eugraph {

// ==================== WT Item Helpers (local) ====================

namespace {

namespace {

// ==================== Vertex summary (read acceleration) ====================
//
// table:vertex_summary, keyed by {vid}, holds the vertex's labels plus every
// property that encodes to at most kVertexSummaryInlineMax bytes, so a single
// point read answers almost all `ProjectionExtract` candidate probes.  Larger
// properties are still listed (as "present but omitted") so a reader can tell
// "null" from "not inlined" and fall back to the per-property rows.
//
// The summary is a cache, not the source of truth: every mutation other than a
// fresh insert removes it, and readers fall back to the canonical property rows
// when it is missing or incomplete.

constexpr uint32_t kVertexSummaryOmitted = 0xFFFFFFFFu;
constexpr size_t kVertexSummaryInlineMax = 32;
constexpr uint8_t kVertexSummaryVersion = 1;

void appendU16(std::string& out, uint16_t v) {
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
    out.push_back(static_cast<char>(v & 0xFF));
}

void appendU32(std::string& out, uint32_t v) {
    out.push_back(static_cast<char>((v >> 24) & 0xFF));
    out.push_back(static_cast<char>((v >> 16) & 0xFF));
    out.push_back(static_cast<char>((v >> 8) & 0xFF));
    out.push_back(static_cast<char>(v & 0xFF));
}

uint16_t readU16(std::string_view v, size_t off) {
    return static_cast<uint16_t>((static_cast<uint16_t>(static_cast<uint8_t>(v[off])) << 8) |
                                 static_cast<uint8_t>(v[off + 1]));
}

uint32_t readU32(std::string_view v, size_t off) {
    return (static_cast<uint32_t>(static_cast<uint8_t>(v[off])) << 24) |
           (static_cast<uint32_t>(static_cast<uint8_t>(v[off + 1])) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(v[off + 2])) << 8) |
           static_cast<uint32_t>(static_cast<uint8_t>(v[off + 3]));
}

std::string encodeVertexSummary(std::span<const std::pair<LabelId, Properties>> label_props) {
    std::string labels;
    std::string entries;
    uint16_t label_count = 0;
    uint16_t entry_count = 0;
    for (const auto& [label_id, props] : label_props) {
        if (label_id == INVALID_LABEL_ID)
            continue;
        appendU16(labels, label_id);
        ++label_count;
        for (uint16_t prop_id = 0; prop_id < props.size(); ++prop_id) {
            if (!props[prop_id].has_value())
                continue;
            auto encoded = ValueCodec::encode(props[prop_id].value());
            appendU16(entries, label_id);
            appendU16(entries, prop_id);
            if (encoded.size() <= kVertexSummaryInlineMax) {
                appendU32(entries, static_cast<uint32_t>(encoded.size()));
                entries.append(encoded);
            } else {
                appendU32(entries, kVertexSummaryOmitted);
            }
            ++entry_count;
        }
    }
    if (label_count == 0 && entry_count == 0)
        return {};
    std::string out;
    out.reserve(1 + 2 + labels.size() + 2 + entries.size());
    out.push_back(static_cast<char>(kVertexSummaryVersion));
    appendU16(out, label_count);
    out.append(labels);
    appendU16(out, entry_count);
    out.append(entries);
    return out;
}

struct DecodedVertexSummary {
    std::vector<LabelId> labels;
    // (prop_key, inlined bytes); empty view = present but not inlined.  A flat
    // vector beats a hash map here: a vertex has a handful of entries and the
    // structure is reused across tens of thousands of probes.
    std::vector<std::pair<uint32_t, std::string_view>> props;

    void reset() {
        labels.clear();
        props.clear();
    }
};

bool decodeVertexSummary(std::string_view value, DecodedVertexSummary& out) {
    out.reset();
    if (value.size() < 3 || static_cast<uint8_t>(value[0]) != kVertexSummaryVersion)
        return false;
    size_t off = 1;
    const uint16_t label_count = readU16(value, off);
    off += 2;
    if (off + static_cast<size_t>(label_count) * 2 > value.size())
        return false;
    for (uint16_t i = 0; i < label_count; ++i) {
        out.labels.push_back(readU16(value, off));
        off += 2;
    }
    if (off + 2 > value.size())
        return false;
    const uint16_t entry_count = readU16(value, off);
    off += 2;
    for (uint16_t i = 0; i < entry_count; ++i) {
        if (off + 8 > value.size())
            return false;
        const uint16_t label_id = readU16(value, off);
        const uint16_t prop_id = readU16(value, off + 2);
        const uint32_t len = readU32(value, off + 4);
        off += 8;
        std::string_view bytes;
        if (len != kVertexSummaryOmitted) {
            if (off + len > value.size())
                return false;
            bytes = value.substr(off, len);
            off += len;
        }
        out.props.emplace_back((static_cast<uint32_t>(label_id) << 16) | prop_id, bytes);
    }
    return true;
}

} // namespace

void setItem(WT_CURSOR* cursor, std::string_view data) {
    WT_ITEM item;
    std::memset(&item, 0, sizeof(item));
    item.data = data.data();
    item.size = data.size();
    cursor->set_key(cursor, &item);
}

void setValueItem(WT_CURSOR* cursor, std::string_view data) {
    WT_ITEM item;
    std::memset(&item, 0, sizeof(item));
    item.data = data.data();
    item.size = data.size();
    cursor->set_value(cursor, &item);
}

inline void encodeU64BEBuf(uint8_t* dst, uint64_t val) noexcept {
    for (int i = 7; i >= 0; --i) {
        dst[i] = static_cast<uint8_t>(val & 0xFF);
        val >>= 8;
    }
}

inline void encodeU16BEBuf(uint8_t* dst, uint16_t val) noexcept {
    dst[0] = static_cast<uint8_t>((val >> 8) & 0xFF);
    dst[1] = static_cast<uint8_t>(val & 0xFF);
}

std::string_view getKeyViewFromCursor(WT_CURSOR* cursor) {
    WT_ITEM item;
    std::memset(&item, 0, sizeof(item));
    cursor->get_key(cursor, &item);
    return std::string_view(static_cast<const char*>(item.data), item.size);
}

std::string_view getValueViewFromCursor(WT_CURSOR* cursor) {
    WT_ITEM item;
    std::memset(&item, 0, sizeof(item));
    cursor->get_value(cursor, &item);
    return std::string_view(static_cast<const char*>(item.data), item.size);
}

int getKeyChecked(WT_CURSOR* cursor, std::string& out) {
    WT_ITEM item;
    std::memset(&item, 0, sizeof(item));
    const int ret = cursor->get_key(cursor, &item);
    if (ret == 0)
        out.assign(static_cast<const char*>(item.data), item.size);
    return ret;
}

int getValueChecked(WT_CURSOR* cursor, std::string& out) {
    WT_ITEM item;
    std::memset(&item, 0, sizeof(item));
    const int ret = cursor->get_value(cursor, &item);
    if (ret == 0)
        out.assign(static_cast<const char*>(item.data), item.size);
    return ret;
}

/// 索引 key = sortable-value + 8 字节 entity_id；区间上界比较需剥掉该后缀 ✓
std::string_view stripEntityIdSuffix(std::string_view key) {
    return key.size() >= 8 ? key.substr(0, key.size() - 8) : key;
}

bool decodeUniqueIndexValueForScan(GraphSession& gs, std::string_view value, IndexKeyCodec::UniqueIndexValue& out) {
    auto decoded = IndexKeyCodec::decodeUniqueIndexValue(value);
    if (!decoded) {
        gs.fail_from_wt(EINVAL, "corrupt unique index value");
        return false;
    }
    out = *decoded;
    return true;
}

/// 唯一索引的 delta 重放：delta key 仍是 (values..., entity_id)，目标表 key 是 values。
/// 同一 values 的行连续存放；整组读完再计算最终 owner，避免把「换 owner」误判为冲突。
size_t replayUniqueDeltaBatch(GraphSession& gs, const std::string& index_table, const std::string& delta_table,
                              size_t max_rows, std::string_view start_after, std::string& last_key_out) {
    last_key_out.clear();
    if (max_rows == 0)
        return 0;

    CursorHandle cursor = gs.acquire_scan_cursor(delta_table);
    if (!cursor) {
        gs.fail_from_wt(cursor.error(), "replayDeltaBatch: cannot open cursor on " + delta_table);
        return 0;
    }
    WT_CURSOR* c = cursor.get();
    int ret = 0;
    if (!start_after.empty()) {
        setItem(c, start_after);
        int cmp = 0;
        ret = c->search_near(c, &cmp);
        if (ret == WT_NOTFOUND)
            return 0;
        if (ret != 0) {
            gs.fail_from_wt(ret, "replayDeltaBatch: search_near failed on " + delta_table);
            return 0;
        }
        if (cmp <= 0) {
            ret = c->next(c);
            if (ret == WT_NOTFOUND)
                return 0;
            if (ret != 0) {
                gs.fail_from_wt(ret, "replayDeltaBatch: next failed on " + delta_table);
                return 0;
            }
        }
    } else {
        ret = c->reset(c);
        if (ret != 0) {
            gs.fail_from_wt(ret, "replayDeltaBatch: reset failed on " + delta_table);
            return 0;
        }
        ret = c->next(c);
        if (ret == WT_NOTFOUND)
            return 0;
        if (ret != 0) {
            gs.fail_from_wt(ret, "replayDeltaBatch: next failed on " + delta_table);
            return 0;
        }
    }

    struct UniqueDeltaRow {
        std::string key;
        uint64_t entity_id = 0;
        bool is_delete = false;
        std::string payload;
    };

    auto read_row = [&](UniqueDeltaRow& row) -> bool {
        if ((ret = getKeyChecked(c, row.key)) != 0) {
            gs.fail_from_wt(ret, "replayDeltaBatch: get_key failed on " + delta_table);
            return false;
        }
        if (row.key.size() < 8) {
            gs.fail_from_wt(EINVAL, "replayDeltaBatch: corrupt delta key in " + delta_table);
            return false;
        }
        std::string raw_value;
        if ((ret = getValueChecked(c, raw_value)) != 0) {
            gs.fail_from_wt(ret, "replayDeltaBatch: get_value failed on " + delta_table);
            return false;
        }
        auto delta = decodeIndexDeltaValue(raw_value);
        if (!delta) {
            gs.fail_from_wt(EINVAL, "replayDeltaBatch: corrupt delta value in " + delta_table);
            return false;
        }
        row.entity_id = IndexKeyCodec::decodeEntityId(row.key);
        row.is_delete = delta->op == IndexDeltaOp::kDelete;
        row.payload = std::move(delta->payload);
        return true;
    };

    UniqueDeltaRow pending;
    bool has_pending = read_row(pending);
    if (!has_pending)
        return 0;

    size_t applied = 0;
    while (has_pending && applied < max_rows) {
        std::string group_key = pending.key.substr(0, pending.key.size() - 8);
        std::vector<UniqueDeltaRow> group;
        while (has_pending) {
            if (std::string_view(pending.key).substr(0, pending.key.size() - 8) != group_key)
                break;
            group.push_back(std::move(pending));
            ret = c->next(c);
            if (ret == WT_NOTFOUND) {
                has_pending = false;
                break;
            }
            if (ret != 0) {
                gs.fail_from_wt(ret, "replayDeltaBatch: next failed on " + delta_table);
                return applied;
            }
            if (!read_row(pending))
                return applied;
        }

        auto existing = wt::table_get(gs, index_table, group_key);
        if (!existing && gs.transaction_failed())
            return applied;
        std::optional<uint64_t> current_owner;
        std::string current_payload;
        if (existing.has_value()) {
            auto decoded = IndexKeyCodec::decodeUniqueIndexValue(*existing);
            if (!decoded) {
                gs.fail_from_wt(EINVAL, "replayDeltaBatch: corrupt unique index value on " + index_table);
                return applied;
            }
            current_owner = decoded->entity_id;
            current_payload = std::string(decoded->payload);
        }

        const UniqueDeltaRow* put_row = nullptr;
        size_t put_count = 0;
        bool current_deleted = false;
        for (const auto& row : group) {
            if (current_owner.has_value() && row.entity_id == *current_owner && row.is_delete)
                current_deleted = true;
            if (!row.is_delete) {
                ++put_count;
                if (put_row == nullptr)
                    put_row = &row;
            }
        }
        if (put_count > 1) {
            gs.fail(TxnErrorClass::UniqueConflict, WT_DUPLICATE_KEY,
                    "unique index delta contains duplicate values on " + index_table);
            return applied;
        }
        if (put_row != nullptr && current_owner.has_value() && *current_owner != put_row->entity_id &&
            !current_deleted) {
            gs.fail(TxnErrorClass::UniqueConflict, WT_DUPLICATE_KEY,
                    "unique index delta conflicts with existing value on " + index_table);
            return applied;
        }

        std::optional<uint64_t> final_owner;
        std::string final_payload;
        if (put_row != nullptr) {
            final_owner = put_row->entity_id;
            final_payload = put_row->payload;
        } else if (current_owner.has_value() && !current_deleted) {
            final_owner = current_owner;
            final_payload = current_payload;
        }

        if (current_owner.has_value() && (!final_owner.has_value() || *final_owner != *current_owner)) {
            if (!wt::table_del(gs, index_table, group_key))
                return applied;
        }
        if (final_owner.has_value()) {
            const bool unchanged =
                current_owner.has_value() && *current_owner == *final_owner && current_payload == final_payload;
            if (!unchanged) {
                auto encoded_value = IndexKeyCodec::encodeUniqueIndexValue(*final_owner, final_payload);
                if (!wt::table_put(gs, index_table, group_key, encoded_value))
                    return applied;
            }
        }

        for (const auto& row : group) {
            if (!wt::table_del(gs, delta_table, row.key))
                return applied;
        }
        applied += group.size();
        last_key_out = group.back().key;
    }
    return applied;
}

} // anonymous namespace

// ==================== DDL ====================

bool SyncGraphDataStore::ensure_tables() {
    if (!isOpen()) {
        spdlog::error("SyncGraphDataStore::ensure_tables: connection not bound");
        return false;
    }
    WtSession session = conn().make_session();
    return schema_ddl_.ensure_tables(session, {TABLE_VERTEX_DATA, TABLE_EDGE_INDEX, TABLE_VERTEX_EXISTENCE,
                                               TABLE_VERTEX_SUMMARY, TABLE_STATS_JOURNAL, TABLE_STATS_SNAPSHOT});
}

bool SyncGraphDataStore::createLabel(LabelId label_id) {
    if (!isOpen())
        return false;
    WtSession session = conn().make_session();
    return schema_ddl_.create_tables(session, {labelFwdTable(label_id)});
}

bool SyncGraphDataStore::dropLabel(LabelId label_id) {
    if (!isOpen())
        return false;
    WtSession session = conn().make_session();
    const std::string label_fwd = labelFwdTable(label_id);

    // Enumerate this label's vertices via label_fwd, then delete their
    // vertex_data label/property records. This avoids a full vertex_data scan.
    std::vector<VertexId> vids;
    wt::table_scan(session.get(), label_fwd, {}, [&](std::string_view key, std::string_view) {
        vids.push_back(KeyCodec::decodeLabelForwardKey(key));
        return true;
    });
    for (VertexId vid : vids) {
        wt::table_del(session.get(), TABLE_VERTEX_DATA, KeyCodec::encodeVertexDataLabelKey(vid, label_id));
        std::vector<std::string> prop_keys;
        wt::table_scan(session.get(), TABLE_VERTEX_DATA, KeyCodec::encodeVertexDataPropPrefix(vid, label_id),
                       [&](std::string_view key, std::string_view) {
                           prop_keys.emplace_back(key);
                           return true;
                       });
        for (const auto& key : prop_keys)
            wt::table_del(session.get(), TABLE_VERTEX_DATA, key);
        // The summary caches this label/property group; DROP LABEL bypasses
        // the per-vertex mutators, so invalidate it here explicitly.
        wt::table_del(session.get(), TABLE_VERTEX_SUMMARY, KeyCodec::encodeVertexSummaryKey(vid));
    }
    return schema_ddl_.drop_tables(session, {label_fwd}, SchemaDdl::DropMode::CheckpointFirst);
}

bool SyncGraphDataStore::createEdgeLabel(EdgeLabelId edge_label_id) {
    if (!isOpen())
        return false;
    WtSession session = conn().make_session();
    return schema_ddl_.create_tables(session, {etypeTable(edge_label_id), epropTable(edge_label_id)});
}

bool SyncGraphDataStore::dropEdgeLabel(EdgeLabelId edge_label_id) {
    if (!isOpen())
        return false;
    WtSession session = conn().make_session();

    // Remove this label's adjacency entries from vertex_data/edge_index before
    // dropping the per-label tables. etype enumerates every edge of the label.
    std::vector<KeyCodec::EdgeTypeIndexKey> edges;
    wt::table_scan(session.get(), etypeTable(edge_label_id), {}, [&](std::string_view key, std::string_view) {
        edges.push_back(KeyCodec::decodeEdgeTypeIndexKey(key));
        return true;
    });
    for (const auto& e : edges) {
        auto drop_one = [&](VertexId vid, Direction dir, VertexId neighbor) {
            auto st = getAdjacencyState(session.get(), vid, dir);
            if (st && st->state == KeyCodec::AdjacencyCacheState::COMPLETE) {
                KeyCodec::VertexDataAdjEdgeKey ck{vid, dir, edge_label_id, neighbor, e.edge_id};
                wt::table_del(session.get(), TABLE_VERTEX_DATA, KeyCodec::encodeVertexDataAdjEdgeKey(ck));
                uint32_t count = st->count > 0 ? st->count - 1 : 0;
                putAdjacencyState(session.get(), vid, dir, KeyCodec::AdjacencyCacheState::COMPLETE, count);
            } else {
                KeyCodec::EdgeIndexKey ik{vid, dir, edge_label_id, neighbor, e.edge_id};
                wt::table_del(session.get(), TABLE_EDGE_INDEX, KeyCodec::encodeEdgeIndexKey(ik));
            }
        };
        drop_one(e.src_vertex_id, Direction::OUT, e.dst_vertex_id);
        drop_one(e.dst_vertex_id, Direction::IN, e.src_vertex_id);
    }

    return schema_ddl_.drop_tables(session, {etypeTable(edge_label_id), epropTable(edge_label_id)},
                                   SchemaDdl::DropMode::CheckpointFirst);
}

bool SyncGraphDataStore::invalidateVertexSummary(GraphSession& gs, VertexId vid) {
    if (conn_ == nullptr)
        return false;
    const auto key = KeyCodec::encodeVertexSummaryKey(vid);
    // A summary written earlier in this same user transaction is visible to
    // gs but not to a separate session.  Do not call autocommit remove on that
    // uncommitted key; remove it through gs instead.
    if (gs.consumeSummaryWritten(vid))
        return wt::table_del(gs, TABLE_VERTEX_SUMMARY, key);
    if (!wt::table_get(gs, TABLE_VERTEX_SUMMARY, key).has_value())
        return true;
    std::lock_guard lock(summary_mu_);
    auto fail_invalidation = [&](int wt_error, const char* what) {
        gs.fail_from_wt(wt_error, what);
        spdlog::error("[vertex_summary] {} for vertex {}: {} ({})", what, vid, wt_error, wiredtiger_strerror(wt_error));
        return false;
    };
    constexpr int kAttempts = 3;
    for (int attempt = 0; attempt < kAttempts; ++attempt) {
        auto session = conn_->make_session();
        if (!session)
            return fail_invalidation(EINVAL, "cannot open invalidation session");
        const int ret = wt::table_remove_code(session.get(), TABLE_VERTEX_SUMMARY, key);
        if (ret == 0)
            return true;
        if (ret == WT_NOTFOUND) {
            // Another remover won.  Do NOT fall back to gs: deleting the
            // already-deleted committed row through the user transaction would
            // recreate the false write conflict we are removing.
            return true;
        }
        if (ret == WT_ROLLBACK || ret == WT_PREPARE_CONFLICT) {
            // Another writer is deleting the same disposable row.  Back off and
            // retry; the next attempt normally observes WT_NOTFOUND.
            std::this_thread::sleep_for(std::chrono::microseconds(200 * (attempt + 1)));
            continue;
        }
        return fail_invalidation(ret, "invalidation failed");
    }
    // Retry budget exhausted: make one final attempt and distinguish a real
    // remaining row from an already-deleted summary.
    {
        auto session = conn_->make_session();
        if (!session)
            return fail_invalidation(EINVAL, "cannot open final invalidation session");
        const int ret = wt::table_remove_code(session.get(), TABLE_VERTEX_SUMMARY, key);
        if (ret == 0 || ret == WT_NOTFOUND)
            return true;
        return fail_invalidation(ret, "invalidation still failing");
    }
}

void SyncGraphDataStore::attachStatsSink(GraphSession& session) {
    if (stats_store_ == nullptr)
        return;
    session.setStatsSink([this] { return nextStatsJournalSeq(); },
                         [this](WT_SESSION* wt_session, uint64_t seq, const StatsDelta& delta) {
                             return writeStatsJournal(wt_session, seq, delta);
                         },
                         [this](const StatsDelta& delta, uint64_t seq) {
                             if (stats_store_ != nullptr)
                                 stats_store_->applyCommitted(delta, seq);
                         },
                         [this] { return std::shared_lock<std::shared_mutex>(stats_checkpoint_mu_); });
}

uint64_t SyncGraphDataStore::nextStatsJournalSeq() {
    std::call_once(stats_seq_once_, [this] {
        WtSession session = conn().make_session();
        uint64_t max_seq = 0;
        wt::table_scan(session.get(), TABLE_STATS_JOURNAL, {}, [&](std::string_view key, std::string_view) {
            if (key.size() == 8) {
                uint64_t seq = 0;
                for (int i = 0; i < 8; ++i)
                    seq = (seq << 8) | static_cast<uint64_t>(static_cast<unsigned char>(key[i]));
                max_seq = std::max(max_seq, seq);
            }
            return true;
        });
        // snapshot 已压缩的 seq 不能回退，否则新 journal 会与恢复 offset 冲突。
        auto snapshot_value = wt::table_get(session.get(), TABLE_STATS_SNAPSHOT, "snapshot");
        if (snapshot_value.has_value()) {
            GraphStatsSnapshot snapshot;
            if (decodeStatsSnapshot(*snapshot_value, snapshot))
                max_seq = std::max(max_seq, snapshot.applied_journal_seq);
        }
        stats_seq_.store(max_seq, std::memory_order_relaxed);
    });
    return stats_seq_.fetch_add(1, std::memory_order_relaxed) + 1;
}

namespace {

bool decodeJournalSeq(std::string_view key, uint64_t& seq) {
    if (key.size() != 8)
        return false;
    seq = 0;
    for (int i = 0; i < 8; ++i)
        seq = (seq << 8) | static_cast<uint64_t>(static_cast<unsigned char>(key[i]));
    return true;
}

void applyDeltaToSnapshot(GraphStatsSnapshot& snapshot, const StatsDelta& delta) {
    for (const auto& [id, d] : delta.vertex_delta)
        snapshot.labels[id].vertices += d;
    for (const auto& [id, d] : delta.edge_delta)
        snapshot.edge_labels[id].edges += d;
    for (const auto& [id, d] : delta.index_delta) {
        snapshot.indexes[id].rows += d;
        snapshot.indexes[id].ready = true;
    }
}

} // namespace

void SyncGraphDataStore::replayStatsJournal(GraphStatsStore& stats, uint64_t since_seq) {
    WtSession session = conn().make_session();
    StatsDelta aggregate;
    uint64_t max_seq = since_seq;
    size_t rows = 0;
    wt::table_scan(session.get(), TABLE_STATS_JOURNAL, {}, [&](std::string_view key, std::string_view value) {
        if (key.size() != 8)
            return true;
        uint64_t seq = 0;
        for (int i = 0; i < 8; ++i)
            seq = (seq << 8) | static_cast<uint64_t>(static_cast<unsigned char>(key[i]));
        if (seq <= since_seq)
            return true;
        StatsDelta decoded;
        if (!decodeStatsDelta(value, decoded))
            return true;
        for (const auto& [id, d] : decoded.vertex_delta)
            aggregate.vertex_delta[id] += d;
        for (const auto& [id, d] : decoded.edge_delta)
            aggregate.edge_delta[id] += d;
        for (const auto& [id, d] : decoded.index_delta)
            aggregate.index_delta[id] += d;
        max_seq = std::max(max_seq, seq);
        ++rows;
        return true;
    });
    if (!aggregate.empty() || max_seq > since_seq)
        stats.applyCommitted(aggregate, max_seq);
    spdlog::info("[stats] replayed {} journal row(s) after seq {}", rows, since_seq);
}

bool SyncGraphDataStore::loadStatsSnapshot(GraphStatsSnapshot& out) {
    WtSession session = conn().make_session();
    auto value = wt::table_get(session.get(), TABLE_STATS_SNAPSHOT, "snapshot");
    return value.has_value() && decodeStatsSnapshot(*value, out);
}

bool SyncGraphDataStore::checkpointStats() {
    // checkpoint 调用之间串行；与写入事务的互斥只在 scan 阶段通过
    // stats_checkpoint_mu_（commit 路径持 shared lock 到 apply 结束）。
    std::lock_guard<std::mutex> run_lock(stats_checkpoint_run_mu_);
    WtSession session = conn().make_session();
    WT_SESSION* wt_session = session.get();
    if (wt_session == nullptr)
        return false;

    bool ok = true;
    bool had_snapshot = false;
    GraphStatsSnapshot snapshot;
    uint64_t max_seq = snapshot.applied_journal_seq;
    std::vector<std::string> covered_keys;

    {
        // 只有 snapshot/journal 扫描需要保证没有“已分配 seq 但尚未提交”的行；
        // 扫描结果固定后即可释放 unique lock，避免它在 WT commit/eviction
        // assist 期间阻塞写事务的提交（写事务需要同一把锁的 shared 模式）。
        std::unique_lock<std::shared_mutex> checkpoint_lock(stats_checkpoint_mu_);
        if (wt_session->begin_transaction(wt_session, "isolation=snapshot") != 0) {
            spdlog::error("[stats] checkpoint: begin_transaction failed");
            return false;
        }
        if (auto value = wt::table_get(wt_session, TABLE_STATS_SNAPSHOT, "snapshot"); value.has_value()) {
            had_snapshot = true;
            if (!decodeStatsSnapshot(*value, snapshot)) {
                spdlog::error("[stats] checkpoint: corrupt snapshot");
                ok = false;
            }
        }
        if (!ok) {
            wt_session->rollback_transaction(wt_session, nullptr);
            return false;
        }

        max_seq = snapshot.applied_journal_seq;
        wt::table_scan(wt_session, TABLE_STATS_JOURNAL, {}, [&](std::string_view key, std::string_view value) {
            if (!ok)
                return true;
            uint64_t seq = 0;
            if (!decodeJournalSeq(key, seq)) {
                spdlog::error("[stats] checkpoint: malformed journal key");
                ok = false;
                return true;
            }
            covered_keys.emplace_back(key);
            if (seq <= snapshot.applied_journal_seq)
                return true;
            StatsDelta delta;
            if (!decodeStatsDelta(value, delta)) {
                spdlog::error("[stats] checkpoint: corrupt journal row seq={}", seq);
                ok = false;
                return true;
            }
            applyDeltaToSnapshot(snapshot, delta);
            max_seq = std::max(max_seq, seq);
            return true;
        });
        if (!ok) {
            wt_session->rollback_transaction(wt_session, nullptr);
            return false;
        }
        if (wt_session->rollback_transaction(wt_session, nullptr) != 0) {
            spdlog::error("[stats] checkpoint: read transaction rollback failed");
            return false;
        }
    }

    if (!had_snapshot && covered_keys.empty())
        return true;

    // 扫描结果已固定：之后新提交的 journal seq 必然大于 max_seq，不会被
    // 本次 journal 删除误伤。写 snapshot/删除 journal 在独立事务里提交。
    stats_hooks::point("checkpoint.after_scan");
    if (wt_session->begin_transaction(wt_session, "isolation=snapshot") != 0) {
        spdlog::error("[stats] checkpoint: begin write transaction failed");
        return false;
    }
    if (had_snapshot || !covered_keys.empty()) {
        snapshot.applied_journal_seq = max_seq;
        snapshot.epoch += 1;
        snapshot.approximate = true;
        if (!wt::table_put(wt_session, TABLE_STATS_SNAPSHOT, "snapshot", encodeStatsSnapshot(snapshot))) {
            spdlog::error("[stats] checkpoint: snapshot write failed");
            ok = false;
        }
    }
    if (ok) {
        for (const auto& key : covered_keys) {
            if (!wt::table_del(wt_session, TABLE_STATS_JOURNAL, key)) {
                spdlog::error("[stats] checkpoint: journal delete failed");
                ok = false;
                break;
            }
        }
    }
    if (!ok) {
        wt_session->rollback_transaction(wt_session, nullptr);
        return false;
    }
    if (wt_session->commit_transaction(wt_session, nullptr) != 0) {
        spdlog::error("[stats] checkpoint: commit failed");
        wt_session->rollback_transaction(wt_session, nullptr);
        return false;
    }
    spdlog::info("[stats] checkpoint committed at seq {} ({} journal row(s) compacted)", max_seq, covered_keys.size());
    return true;
}

int SyncGraphDataStore::writeStatsJournal(WT_SESSION* session, uint64_t seq, const StatsDelta& delta) {
    if (session == nullptr || delta.empty())
        return 0;
    const std::string key = encodeStatsJournalKey(seq);
    const std::string value = encodeStatsDelta(delta);
    return wt::table_put_code(session, TABLE_STATS_JOURNAL, key, value);
}

bool SyncGraphDataStore::insertVertex(GraphSession& gs, VertexId vid,
                                      std::span<const std::pair<LabelId, Properties>> label_props) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;

    // 统计开启时，只有 vertex 已存在才需要读旧 label；新 vertex 的
    // existence key 是一次点查，避免每个导入顶点都做 label prefix scan。
    LabelIdSet existing_labels;
    const bool track_stats = gs.hasStatsSink();
    auto ve_key = KeyCodec::encodeVertexExistenceKey(vid);
    if (track_stats && wt::table_get(gs, TABLE_VERTEX_EXISTENCE, ve_key).has_value())
        existing_labels = getVertexLabels(gs, vid);

    if (!wt::table_put(gs, TABLE_VERTEX_EXISTENCE, ve_key, {}))
        return false;

    if (adjacency_cache_capacity_ > 0) {
        for (Direction dir : {Direction::OUT, Direction::IN}) {
            if (!wt::table_put(gs, TABLE_VERTEX_DATA, KeyCodec::encodeVertexDataAdjStateKey(vid, dir),
                               KeyCodec::encodeAdjacencyState(KeyCodec::AdjacencyCacheState::COMPLETE, 0)))
                return false;
        }
    }

    for (const auto& [label_id, props] : label_props) {
        if (label_id == INVALID_LABEL_ID)
            continue;
        auto lr_key = KeyCodec::encodeVertexDataLabelKey(vid, label_id);
        if (!wt::table_put(gs, TABLE_VERTEX_DATA, lr_key, {}))
            return false;

        auto lf_key = KeyCodec::encodeLabelForwardKey(vid);
        if (!wt::table_put(gs, labelFwdTable(label_id), lf_key, {}))
            return false;

        for (uint16_t prop_id = 0; prop_id < props.size(); ++prop_id) {
            if (props[prop_id].has_value()) {
                auto vp_key = KeyCodec::encodeVertexDataPropKey(vid, label_id, prop_id);
                auto vp_val = ValueCodec::encode(props[prop_id].value());
                if (!wt::table_put(gs, TABLE_VERTEX_DATA, vp_key, vp_val))
                    return false;
            }
        }
    }

    // Freshly inserted vertices need no further validation, so publish the
    // summary that lets a single point read serve coalesce probes.  Mutations
    // below remove it; readers then fall back to the canonical rows.
    // A second insertVertex for the same vid adds labels/properties (the test
    // and the multi-label CREATE path both do this).  The summary holds one
    // label/property group, so a merge would be required to stay complete -
    // cheaper and always correct: drop the cached summary and let readers fall
    // back to the canonical rows.
    auto summary_key = KeyCodec::encodeVertexSummaryKey(vid);
    if (wt::table_get(gs, TABLE_VERTEX_SUMMARY, summary_key).has_value()) {
        // A second insert for the same vid adds label/property groups; the
        // one-row summary cannot represent the merge.  Invalidate it outside
        // the user transaction so concurrent different-property/edge writes do
        // not contend on a shared summary key.
        if (!invalidateVertexSummary(gs, vid))
            return false;
    } else {
        auto summary = encodeVertexSummary(label_props);
        if (!summary.empty()) {
            if (!wt::table_put(gs, TABLE_VERTEX_SUMMARY, summary_key, summary))
                return false;
            gs.markSummaryWritten(vid);
        }
    }

    // CBO stats：同一事务 delta；commit 时与数据一起经 journal 持久化。
    if (track_stats) {
        auto& delta = gs.statsDelta();
        std::unordered_set<LabelId> added;
        for (const auto& [label_id, _] : label_props) {
            if (label_id != INVALID_LABEL_ID && existing_labels.find(label_id) == existing_labels.end() &&
                added.insert(label_id).second) {
                delta.vertex_delta[label_id] += 1;
            }
        }
    }
    return true;
}

bool SyncGraphDataStore::deleteVertex(GraphSession& gs, VertexId vid) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;
    if (!invalidateVertexSummary(gs, vid))
        return false;

    auto labels = getVertexLabels(gs, vid);
    for (LabelId label_id : labels) {
        wt::table_del(gs, TABLE_VERTEX_DATA, KeyCodec::encodeVertexDataLabelKey(vid, label_id));
        wt::table_del(gs, labelFwdTable(label_id), KeyCodec::encodeLabelForwardKey(vid));

        auto prefix = KeyCodec::encodeVertexDataPropPrefix(vid, label_id);
        wt::table_scan(gs, TABLE_VERTEX_DATA, prefix, [&](std::string_view key, std::string_view) {
            wt::table_del(gs, TABLE_VERTEX_DATA, key);
            return true;
        });
    }

    // Remove every remaining vertex_data record (state + cached adjacency).
    std::vector<std::string> data_keys;
    wt::table_scan(gs, TABLE_VERTEX_DATA, KeyCodec::encodeVertexDataVertexPrefix(vid),
                   [&](std::string_view key, std::string_view) {
                       data_keys.emplace_back(key);
                       return true;
                   });
    for (const auto& key : data_keys)
        wt::table_del(gs, TABLE_VERTEX_DATA, key);

    wt::table_del(gs, TABLE_VERTEX_EXISTENCE, KeyCodec::encodeVertexExistenceKey(vid));

    auto& delta = gs.statsDelta();
    for (LabelId label_id : labels)
        delta.vertex_delta[label_id] -= 1;
    return true;
}

// ==================== Vertex Properties ====================

std::optional<Properties> SyncGraphDataStore::getVertexProperties(GraphSession& gs, VertexId vid, LabelId label_id) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return std::nullopt;

    auto prefix = KeyCodec::encodeVertexDataPropPrefix(vid, label_id);
    Properties props;
    bool found_any = false;

    wt::table_scan(gs, TABLE_VERTEX_DATA, prefix, [&](std::string_view key, std::string_view value) {
        auto [_, __, prop_id] = KeyCodec::decodeVertexDataPropKey(key);
        if (prop_id >= props.size())
            props.resize(prop_id + 1);
        props[prop_id] = ValueCodec::decode(value);
        found_any = true;
        return true;
    });

    if (!found_any)
        return std::nullopt;
    return props;
}

std::vector<std::optional<Properties>> SyncGraphDataStore::getVertexPropertiesBatchProjected(
    GraphSession& gs, LabelId label_id, const std::vector<VertexId>& vids, const std::vector<uint16_t>& proj) {
    std::vector<std::optional<Properties>> out(vids.size());
    if (proj.empty())
        return out;
    if (vids.empty())
        return out;
    // One cursor for the whole batch (see the header comment for the measured rationale).
    // 同一个 vid 在批内重复很常见（见 getVertexLabelsBatch）：只按唯一 vid 扫。
    std::vector<size_t> unique_of(vids.size());
    std::vector<VertexId> unique;
    unique.reserve(vids.size());
    std::unordered_map<VertexId, size_t> seen;
    seen.reserve(vids.size() * 2);
    for (size_t i = 0; i < vids.size(); ++i) {
        auto [it, inserted] = seen.try_emplace(vids[i], unique.size());
        if (inserted)
            unique.push_back(vids[i]);
        unique_of[i] = it->second;
    }
    const bool all_unique = unique.size() == vids.size();
    std::vector<std::optional<Properties>> unique_out(all_unique ? 0 : unique.size());
    const std::string table = TABLE_VERTEX_DATA;
    CursorHandle cursor = gs.acquire_scan_cursor(table);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "getVertexPropertiesBatchProjected: cannot open cursor on " + table);
        return out;
    }
    auto* c = cursor.get();
    const size_t width = static_cast<size_t>(*std::max_element(proj.begin(), proj.end())) + 1;
    for (size_t i = 0; i < unique.size(); ++i) {
        std::optional<Properties>& slot = all_unique ? out[i] : unique_out[i];
        Properties props;
        props.resize(width);
        bool found = false;
        for (uint16_t pid : proj) {
            auto key = KeyCodec::encodeVertexDataPropKey(unique[i], label_id, pid);
            setItem(c, key);
            const int ret = (recordWtSearch(), c->search(c));
            if (ret == WT_NOTFOUND)
                continue;
            if (ret != 0) {
                gs.fail_from_wt(ret, "getVertexPropertiesBatchProjected: search failed");
                return out;
            }
            props[pid] = ValueCodec::decode(getValueViewFromCursor(c));
            found = true;
        }
        if (found)
            slot = std::move(props);
    }
    if (!all_unique) {
        for (size_t i = 0; i < vids.size(); ++i)
            out[i] = unique_out[unique_of[i]];
    }
    return out;
}

std::optional<PropertyValue> SyncGraphDataStore::getVertexProperty(GraphSession& gs, VertexId vid, LabelId label_id,
                                                                   uint16_t prop_id) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return std::nullopt;

    auto key = KeyCodec::encodeVertexDataPropKey(vid, label_id, prop_id);
    auto val = wt::table_get(gs, TABLE_VERTEX_DATA, key);
    if (!val)
        return std::nullopt;
    return ValueCodec::decode(*val);
}

bool SyncGraphDataStore::putVertexProperty(GraphSession& gs, VertexId vid, LabelId label_id, uint16_t prop_id,
                                           const PropertyValue& value) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;

    if (!invalidateVertexSummary(gs, vid))
        return false;
    auto key = KeyCodec::encodeVertexDataPropKey(vid, label_id, prop_id);
    return wt::table_put(gs, TABLE_VERTEX_DATA, key, ValueCodec::encode(value));
}

bool SyncGraphDataStore::putVertexProperties(GraphSession& gs, VertexId vid, LabelId label_id,
                                             const Properties& props) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;

    if (!invalidateVertexSummary(gs, vid))
        return false;
    for (uint16_t prop_id = 0; prop_id < props.size(); ++prop_id) {
        if (props[prop_id].has_value()) {
            auto key = KeyCodec::encodeVertexDataPropKey(vid, label_id, prop_id);
            if (!wt::table_put(gs, TABLE_VERTEX_DATA, key, ValueCodec::encode(props[prop_id].value())))
                return false;
        }
    }
    return true;
}

bool SyncGraphDataStore::deleteVertexProperty(GraphSession& gs, VertexId vid, LabelId label_id, uint16_t prop_id) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;

    if (!invalidateVertexSummary(gs, vid))
        return false;
    auto key = KeyCodec::encodeVertexDataPropKey(vid, label_id, prop_id);
    return wt::table_del(gs, TABLE_VERTEX_DATA, key);
}

// ==================== Vertex Labels ====================

LabelIdSet SyncGraphDataStore::getVertexLabels(GraphSession& gs, VertexId vid) {
    LabelIdSet labels;
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return labels;

    auto prefix = KeyCodec::encodeVertexDataLabelPrefix(vid);
    wt::table_scan(gs, TABLE_VERTEX_DATA, prefix, [&](std::string_view key, std::string_view) {
        auto [_, label_id] = KeyCodec::decodeVertexDataLabelKey(key);
        labels.insert(label_id);
        return true;
    });
    return labels;
}

std::vector<LabelIdSet> SyncGraphDataStore::getVertexLabelsBatch(GraphSession& gs, const std::vector<VertexId>& vids) {
    std::vector<LabelIdSet> out(vids.size());
    if (vids.empty())
        return out;
    // 批内同一个 vid 很常见（一个已绑定顶点被 Expand 复制到整批行，如 complex-3 的
    // friend/countryX/countryY）。按唯一 vid 扫一次，再映射回原顺序：WT 的每个
    // search_near 都不便宜，1024 个重复 id 做 1024 次扫描是纯浪费。
    std::vector<size_t> unique_of(vids.size());
    std::vector<VertexId> unique;
    unique.reserve(vids.size());
    std::unordered_map<VertexId, size_t> seen;
    seen.reserve(vids.size() * 2);
    for (size_t i = 0; i < vids.size(); ++i) {
        auto [it, inserted] = seen.try_emplace(vids[i], unique.size());
        if (inserted)
            unique.push_back(vids[i]);
        unique_of[i] = it->second;
    }
    const bool all_unique = unique.size() == vids.size();
    std::vector<LabelIdSet> unique_out(all_unique ? 0 : unique.size());
    CursorHandle cursor = gs.acquire_scan_cursor(TABLE_VERTEX_DATA);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, std::string("getVertexLabelsBatch: cannot open cursor on ") + TABLE_VERTEX_DATA);
        return out;
    }
    auto* c = cursor.get();
    CursorHandle summary_cursor = gs.acquire_scan_cursor(TABLE_VERTEX_SUMMARY);
    if (!summary_cursor) {
        const int error = summary_cursor.error();
        gs.fail_from_wt(error, "getVertexLabelsBatch: cannot open cursor on table:vertex_summary");
        return out;
    }
    auto* sc = summary_cursor.get();
    DecodedVertexSummary summary;
    summary.labels.reserve(8);
    summary.props.reserve(16);
    std::string prefix;
    for (size_t i = 0; i < unique.size(); ++i) {
        LabelIdSet& labels = all_unique ? out[i] : unique_out[i];
        // Labels are part of the vertex summary, so a single point read answers
        // the common case (Expand destination label filters, VLE neighbours).
        setItem(sc, KeyCodec::encodeVertexSummaryKey(unique[i]));
        int summary_exact = 0;
        int summary_ret = (recordWtSearchNear(), sc->search_near(sc, &summary_exact));
        if (summary_ret == 0 && summary_exact == 0) {
            if (decodeVertexSummary(getValueViewFromCursor(sc), summary)) {
                for (LabelId label_id : summary.labels)
                    labels.insert(label_id);
                continue;
            }
        } else if (summary_ret != 0 && summary_ret != WT_NOTFOUND) {
            gs.fail_from_wt(summary_ret, "getVertexLabelsBatch: summary search_near failed");
            return out;
        }
        prefix = KeyCodec::encodeVertexDataLabelPrefix(unique[i]);
        setItem(c, prefix);
        int exact = 0;
        int ret = (recordWtSearchNear(), c->search_near(c, &exact));
        if (ret == WT_NOTFOUND)
            continue;
        if (ret != 0) {
            gs.fail_from_wt(ret, "getVertexLabelsBatch: search_near failed");
            return out;
        }
        if (exact < 0)
            ret = c->next(c);
        while (ret == 0) {
            std::string_view key = getKeyViewFromCursor(c);
            if (!key.starts_with(prefix))
                break; // 正常结束：下一个 vid 的 key（ret == 0，不是错误）✓
            auto [_, label_id] = KeyCodec::decodeVertexDataLabelKey(key);
            labels.insert(label_id);
            ret = c->next(c);
        }
        if (ret != 0 && ret != WT_NOTFOUND) {
            gs.fail_from_wt(ret, "getVertexLabelsBatch: next failed");
            return out;
        }
    }
    if (!all_unique) {
        for (size_t i = 0; i < vids.size(); ++i)
            out[i] = unique_out[unique_of[i]];
    }
    return out;
}

std::vector<uint8_t> SyncGraphDataStore::matchVertexLabelsBatch(GraphSession& gs, const std::vector<VertexId>& vids,
                                                                const std::vector<LabelId>& required_labels) {
    if (vids.empty())
        return {};
    if (required_labels.empty())
        return std::vector<uint8_t>(vids.size(), 1);

    // A/B diagnostic: keep the old full-label summary read available in the
    // same binary. Results are identical; only the storage access path differs.
    const char* membership_path = std::getenv(config::kEnvLabelMembershipPath);
    if (membership_path != nullptr && std::strcmp(membership_path, "summary") == 0)
        return ISyncGraphDataStore::matchVertexLabelsBatch(gs, vids, required_labels);

    // Membership needs only "does this vertex have label L?", not the vertex's
    // full label set. The per-label forward table is the authoritative
    // (label, vid) index and is far smaller than vertex_summary, which also
    // carries inline properties. Probe it directly and avoid constructing a
    // LabelIdSet or heap std::string key for every candidate.
    std::vector<uint8_t> out(vids.size(), 1);
    uint8_t key_buf[8];
    const std::string_view key_view(reinterpret_cast<const char*>(key_buf), sizeof(key_buf));
    for (LabelId label_id : required_labels) {
        if (label_id == INVALID_LABEL_ID) {
            std::fill(out.begin(), out.end(), 0);
            return out;
        }
        const std::string table = labelFwdTable(label_id);
        CursorHandle cursor = gs.acquire_scan_cursor(table);
        if (!cursor) {
            const int error = cursor.error();
            gs.fail_from_wt(error, "matchVertexLabelsBatch: cannot open cursor on " + table);
            return std::vector<uint8_t>(vids.size(), 0);
        }
        auto* c = cursor.get();
        bool has_prev = false;
        VertexId prev_vid = INVALID_VERTEX_ID;
        uint8_t prev_match = 0;
        const size_t n = vids.size();
        for (size_t i = 0; i < n; ++i) {
            if (out[i] == 0)
                continue;
            const VertexId vid = vids[i];
            if (has_prev && vid == prev_vid) {
                out[i] = prev_match;
                continue;
            }
            encodeU64BEBuf(key_buf, vid);
            setItem(c, key_view);
            const int ret = (recordWtSearch(), c->search(c));
            if (ret == WT_NOTFOUND) {
                out[i] = 0;
                has_prev = true;
                prev_vid = vid;
                prev_match = 0;
                continue;
            }
            if (ret != 0) {
                gs.fail_from_wt(ret, "matchVertexLabelsBatch: label forward search failed");
                return std::vector<uint8_t>(vids.size(), 0);
            }
            has_prev = true;
            prev_vid = vid;
            prev_match = 1;
        }
    }
    return out;
}

std::vector<ISyncGraphDataStore::VertexDataBatchEntry>
SyncGraphDataStore::getVertexDataBatch(GraphSession& gs, const std::vector<VertexId>& vids) {
    std::vector<VertexDataBatchEntry> out(vids.size());
    if (vids.empty())
        return out;
    CursorHandle cursor = gs.acquire_scan_cursor(TABLE_VERTEX_DATA);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "getVertexDataBatch: cannot open cursor on table:vertex_data");
        return out;
    }
    auto* c = cursor.get();
    for (size_t i = 0; i < vids.size(); ++i) {
        const std::string label_prefix = KeyCodec::encodeVertexDataLabelPrefix(vids[i]);
        setItem(c, label_prefix);
        int exact = 0;
        int ret = c->search_near(c, &exact);
        if (ret != 0 && ret != WT_NOTFOUND) {
            gs.fail_from_wt(ret, "getVertexDataBatch: label search failed");
            return out;
        }
        if (ret == 0 && exact < 0)
            ret = c->next(c);
        while (ret == 0) {
            const auto key = getKeyViewFromCursor(c);
            if (!key.starts_with(label_prefix))
                break;
            auto [_, label_id] = KeyCodec::decodeVertexDataLabelKey(key);
            out[i].labels.insert(label_id);
            ret = c->next(c);
        }
        if (ret != 0 && ret != WT_NOTFOUND) {
            gs.fail_from_wt(ret, "getVertexDataBatch: label next failed");
            return out;
        }

        const std::string prop_prefix = KeyCodec::encodeVertexDataPropPrefix(vids[i]);
        setItem(c, prop_prefix);
        exact = 0;
        ret = (recordWtSearchNear(), c->search_near(c, &exact));
        if (ret != 0 && ret != WT_NOTFOUND) {
            gs.fail_from_wt(ret, "getVertexDataBatch: prop search failed");
            return out;
        }
        if (ret == 0 && exact < 0)
            ret = c->next(c);
        while (ret == 0) {
            const auto key = getKeyViewFromCursor(c);
            if (!key.starts_with(prop_prefix))
                break;
            auto [_, label_id, prop_id] = KeyCodec::decodeVertexDataPropKey(key);
            auto& props = out[i].properties[label_id];
            if (prop_id >= props.size())
                props.resize(prop_id + 1);
            props[prop_id] = ValueCodec::decode(getValueViewFromCursor(c));
            ret = c->next(c);
        }
        if (ret != 0 && ret != WT_NOTFOUND) {
            gs.fail_from_wt(ret, "getVertexDataBatch: prop next failed");
            return out;
        }
    }
    return out;
}

std::vector<std::optional<Properties>> SyncGraphDataStore::getVertexPropertiesBatch(GraphSession& gs, LabelId label_id,
                                                                                    const std::vector<VertexId>& vids) {
    std::vector<std::optional<Properties>> out(vids.size());
    if (vids.empty())
        return out;
    // 同一个 vid 在批内重复很常见（见 getVertexLabelsBatch）：只按唯一 vid 扫。
    std::vector<size_t> unique_of(vids.size());
    std::vector<VertexId> unique;
    unique.reserve(vids.size());
    std::unordered_map<VertexId, size_t> seen;
    seen.reserve(vids.size() * 2);
    for (size_t i = 0; i < vids.size(); ++i) {
        auto [it, inserted] = seen.try_emplace(vids[i], unique.size());
        if (inserted)
            unique.push_back(vids[i]);
        unique_of[i] = it->second;
    }
    const bool all_unique = unique.size() == vids.size();
    std::vector<std::optional<Properties>> unique_out(all_unique ? 0 : unique.size());
    const std::string table = TABLE_VERTEX_DATA;
    CursorHandle cursor = gs.acquire_scan_cursor(table);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "getVertexPropertiesBatch: cannot open cursor on " + table);
        return out;
    }
    auto* c = cursor.get();
    std::string prefix;
    for (size_t i = 0; i < unique.size(); ++i) {
        std::optional<Properties>& slot = all_unique ? out[i] : unique_out[i];
        prefix = KeyCodec::encodeVertexDataPropPrefix(unique[i], label_id);
        setItem(c, prefix);
        int exact = 0;
        int ret = (recordWtSearchNear(), c->search_near(c, &exact));
        if (ret == WT_NOTFOUND)
            continue;
        if (ret != 0) {
            gs.fail_from_wt(ret, "getVertexPropertiesBatch: search_near failed");
            return out;
        }
        if (exact < 0)
            ret = c->next(c);
        Properties props;
        bool found = false;
        while (ret == 0) {
            std::string_view key = getKeyViewFromCursor(c);
            if (!key.starts_with(prefix))
                break; // 正常结束：下一个 vid 的 key（ret == 0，不是错误）✓
            auto [_, __, prop_id] = KeyCodec::decodeVertexDataPropKey(key);
            if (prop_id >= props.size())
                props.resize(prop_id + 1);
            props[prop_id] = ValueCodec::decode(getValueViewFromCursor(c));
            found = true;
            ret = c->next(c);
        }
        if (ret != 0 && ret != WT_NOTFOUND) {
            gs.fail_from_wt(ret, "getVertexPropertiesBatch: next failed");
            return out;
        }
        if (found)
            slot = std::move(props);
    }
    if (!all_unique) {
        for (size_t i = 0; i < vids.size(); ++i)
            out[i] = unique_out[unique_of[i]];
    }
    return out;
}

std::vector<std::vector<PropertyValue>>
SyncGraphDataStore::getVertexCoalescePropertiesBatch(GraphSession& gs, const std::vector<VertexId>& vids,
                                                     const std::vector<std::pair<LabelId, uint16_t>>& candidates) {
    std::vector<std::vector<PropertyValue>> out(vids.size());
    if (vids.empty() || candidates.empty())
        return out;

    std::unordered_map<uint32_t, size_t> cand_index;
    cand_index.reserve(candidates.size() * 2);
    for (size_t i = 0; i < candidates.size(); ++i) {
        uint32_t key = (static_cast<uint32_t>(candidates[i].first) << 16) | candidates[i].second;
        cand_index.emplace(key, i);
    }

    CursorHandle cursor = gs.acquire_scan_cursor(TABLE_VERTEX_DATA);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "getVertexCoalescePropertiesBatch: cannot open cursor on table:vertex_data");
        return out;
    }
    auto* c = cursor.get();
    // Separate compact table: the summary keys live in a ~20 MB tree, so a
    // 53k-probe batch stays inside a shallow, fully cached B-tree instead of
    // descending the much larger vertex_data tree.
    CursorHandle summary_cursor = gs.acquire_scan_cursor(TABLE_VERTEX_SUMMARY);
    if (!summary_cursor) {
        const int error = summary_cursor.error();
        gs.fail_from_wt(error, "getVertexCoalescePropertiesBatch: cannot open cursor on table:vertex_summary");
        return out;
    }
    auto* sc = summary_cursor.get();
    // Sort the probe order, not the output: Expand produces message ids grouped
    // by friend, so the original order jumps around vertex_data. Reusing the
    // prefix buffer and probing in id order cuts allocations/page misses.
    std::vector<size_t> order(vids.size());
    std::iota(order.begin(), order.end(), size_t{0});
    if (vids.size() > 64) {
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return vids[a] < vids[b]; });
    }
    // Reuse one candidate buffer across all vids: c9 calls this for 53k vertices.
    std::vector<std::optional<PropertyValue>> found(candidates.size());
    DecodedVertexSummary summary;
    summary.labels.reserve(8);
    summary.props.reserve(16);
    std::string prefix;
    prefix.reserve(64);
    for (size_t out_index : order) {
        const VertexId vid = vids[out_index];
        std::fill(found.begin(), found.end(), std::nullopt);

        // Fast path: one point read of the vertex summary answers every
        // candidate that is small enough to be inlined.  Only fall back to the
        // per-property prefix scan when a requested property is large/omitted
        // or the summary is absent (old data, or a vertex mutated after load).
        bool resolved = true;
        {
            setItem(sc, KeyCodec::encodeVertexSummaryKey(vid));
            int summary_exact = 0;
            int summary_ret = (recordWtSearchNear(), sc->search_near(sc, &summary_exact));
            if (summary_ret == 0 && summary_exact == 0) {
                if (decodeVertexSummary(getValueViewFromCursor(sc), summary)) {
                    for (size_t i = 0; i < candidates.size(); ++i) {
                        const auto& cand = candidates[i];
                        if (std::find(summary.labels.begin(), summary.labels.end(), cand.first) == summary.labels.end())
                            continue; // label absent -> candidate is NULL
                        uint32_t key_id = (static_cast<uint32_t>(cand.first) << 16) | cand.second;
                        const std::string_view* bytes = nullptr;
                        for (const auto& [k, v] : summary.props) {
                            if (k == key_id) {
                                bytes = &v;
                                break;
                            }
                        }
                        if (!bytes)
                            continue; // property not set -> NULL
                        if (bytes->empty()) {
                            resolved = false; // present but not inlined: need the row
                            break;
                        }
                        found[i] = ValueCodec::decode(*bytes);
                    }
                } else {
                    resolved = false;
                }
            } else if (summary_ret != 0 && summary_ret != WT_NOTFOUND) {
                gs.fail_from_wt(summary_ret, "getVertexCoalescePropertiesBatch: summary search_near failed");
                return out;
            } else {
                resolved = false; // no summary
            }
        }
        if (resolved) {
            for (auto& v : found)
                if (v)
                    out[out_index].push_back(std::move(*v));
            continue;
        }

        std::fill(found.begin(), found.end(), std::nullopt);
        prefix = KeyCodec::encodeVertexDataPropPrefix(vid);
        setItem(c, prefix);
        int exact = 0;
        int ret = (recordWtSearchNear(), c->search_near(c, &exact));
        if (ret == WT_NOTFOUND)
            continue;
        if (ret != 0) {
            gs.fail_from_wt(ret, "getVertexCoalescePropertiesBatch: search_near failed");
            return out;
        }
        if (exact < 0)
            ret = c->next(c);
        while (ret == 0) {
            std::string_view key = getKeyViewFromCursor(c);
            if (!key.starts_with(prefix))
                break;
            auto [_, label_id, prop_id] = KeyCodec::decodeVertexDataPropKey(key);
            uint32_t key_id = (static_cast<uint32_t>(label_id) << 16) | prop_id;
            auto it = cand_index.find(key_id);
            if (it != cand_index.end())
                found[it->second] = ValueCodec::decode(getValueViewFromCursor(c));
            ret = c->next(c);
        }

        if (ret != 0 && ret != WT_NOTFOUND) {
            gs.fail_from_wt(ret, "getVertexCoalescePropertiesBatch: next failed");
            return out;
        }
        for (auto& v : found)
            if (v)
                out[out_index].push_back(std::move(*v));
    }
    return out;
}

std::vector<ISyncGraphDataStore::CoalescedVertexData>
SyncGraphDataStore::getVertexCoalesceDataBatch(GraphSession& gs, const std::vector<VertexId>& vids,
                                               const std::vector<std::pair<LabelId, uint16_t>>& candidates) {
    std::vector<CoalescedVertexData> out(vids.size());
    if (vids.empty())
        return out;

    std::unordered_map<uint32_t, size_t> cand_index;
    cand_index.reserve(candidates.size() * 2);
    for (size_t i = 0; i < candidates.size(); ++i) {
        uint32_t key = (static_cast<uint32_t>(candidates[i].first) << 16) | candidates[i].second;
        cand_index.emplace(key, i);
    }

    CursorHandle cursor = gs.acquire_scan_cursor(TABLE_VERTEX_DATA);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "getVertexCoalesceDataBatch: cannot open cursor on table:vertex_data");
        return out;
    }
    auto* c = cursor.get();
    CursorHandle summary_cursor = gs.acquire_scan_cursor(TABLE_VERTEX_SUMMARY);
    if (!summary_cursor) {
        const int error = summary_cursor.error();
        gs.fail_from_wt(error, "getVertexCoalesceDataBatch: cannot open cursor on table:vertex_summary");
        return out;
    }
    auto* sc = summary_cursor.get();
    std::vector<size_t> order(vids.size());
    std::iota(order.begin(), order.end(), size_t{0});
    if (vids.size() > 64) {
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return vids[a] < vids[b]; });
    }
    std::vector<std::optional<PropertyValue>> found(candidates.size());
    DecodedVertexSummary summary;
    summary.labels.reserve(8);
    summary.props.reserve(16);
    std::string prefix;
    prefix.reserve(64);
    for (size_t out_index : order) {
        const VertexId vid = vids[out_index];
        std::fill(found.begin(), found.end(), std::nullopt);

        // Fast path: summary row carries labels + inlined properties.
        bool summary_resolved = false;
        {
            setItem(sc, KeyCodec::encodeVertexSummaryKey(vid));
            int summary_exact = 0;
            int summary_ret = (recordWtSearchNear(), sc->search_near(sc, &summary_exact));
            if (summary_ret == 0 && summary_exact == 0 && decodeVertexSummary(getValueViewFromCursor(sc), summary)) {
                summary_resolved = true;
                for (LabelId label_id : summary.labels)
                    out[out_index].labels.insert(label_id);
                for (size_t i = 0; i < candidates.size(); ++i) {
                    const auto& cand = candidates[i];
                    if (std::find(summary.labels.begin(), summary.labels.end(), cand.first) == summary.labels.end())
                        continue;
                    uint32_t key_id = (static_cast<uint32_t>(cand.first) << 16) | cand.second;
                    const std::string_view* bytes = nullptr;
                    for (const auto& [k, v] : summary.props) {
                        if (k == key_id) {
                            bytes = &v;
                            break;
                        }
                    }
                    if (!bytes)
                        continue;
                    if (bytes->empty()) {
                        summary_resolved = false; // large/omitted -> full scan
                        break;
                    }
                    found[i] = ValueCodec::decode(*bytes);
                }
            } else if (summary_ret != 0 && summary_ret != WT_NOTFOUND) {
                gs.fail_from_wt(summary_ret, "getVertexCoalesceDataBatch: summary search_near failed");
                return out;
            }
        }
        if (summary_resolved) {
            for (auto& v : found)
                if (v)
                    out[out_index].values.push_back(std::move(*v));
            continue;
        }
        std::fill(found.begin(), found.end(), std::nullopt);
        prefix = KeyCodec::encodeVertexDataVertexPrefix(vid);
        setItem(c, prefix);
        int exact = 0;
        int ret = (recordWtSearchNear(), c->search_near(c, &exact));
        if (ret == WT_NOTFOUND)
            continue;
        if (ret != 0) {
            gs.fail_from_wt(ret, "getVertexCoalesceDataBatch: search_near failed");
            return out;
        }
        if (exact < 0)
            ret = c->next(c);
        while (ret == 0) {
            std::string_view key = getKeyViewFromCursor(c);
            if (!key.starts_with(prefix))
                break;
            const auto kind = KeyCodec::vertexDataKind(key);
            if (kind == KeyCodec::VertexDataKind::LABEL) {
                auto [_, label_id] = KeyCodec::decodeVertexDataLabelKey(key);
                if (label_id != INVALID_LABEL_ID)
                    out[out_index].labels.insert(label_id);
            } else if (kind == KeyCodec::VertexDataKind::PROPERTY) {
                auto [_, label_id, prop_id] = KeyCodec::decodeVertexDataPropKey(key);
                const uint32_t key_id = (static_cast<uint32_t>(label_id) << 16) | prop_id;
                auto it = cand_index.find(key_id);
                if (it != cand_index.end() && !found[it->second].has_value())
                    found[it->second] = ValueCodec::decode(getValueViewFromCursor(c));
            } else {
                break;
            }
            ret = c->next(c);
        }
        if (ret != 0 && ret != WT_NOTFOUND) {
            gs.fail_from_wt(ret, "getVertexCoalesceDataBatch: next failed");
            return out;
        }
        for (auto& v : found)
            if (v)
                out[out_index].values.push_back(std::move(*v));
    }
    return out;
}

bool SyncGraphDataStore::addVertexLabel(GraphSession& gs, VertexId vid, LabelId label_id) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;

    if (!invalidateVertexSummary(gs, vid))
        return false;
    auto lr_key = KeyCodec::encodeVertexDataLabelKey(vid, label_id);
    if (!wt::table_put(gs, TABLE_VERTEX_DATA, lr_key, {}))
        return false;

    auto lf_key = KeyCodec::encodeLabelForwardKey(vid);
    return wt::table_put(gs, labelFwdTable(label_id), lf_key, {});
}

bool SyncGraphDataStore::removeVertexLabel(GraphSession& gs, VertexId vid, LabelId label_id) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;

    if (!invalidateVertexSummary(gs, vid))
        return false;
    wt::table_del(gs, TABLE_VERTEX_DATA, KeyCodec::encodeVertexDataLabelKey(vid, label_id));
    wt::table_del(gs, labelFwdTable(label_id), KeyCodec::encodeLabelForwardKey(vid));

    auto prefix = KeyCodec::encodeVertexDataPropPrefix(vid, label_id);
    wt::table_scan(gs, TABLE_VERTEX_DATA, prefix, [&](std::string_view key, std::string_view) {
        wt::table_del(gs, TABLE_VERTEX_DATA, key);
        return true;
    });
    return true;
}

// ==================== Label Index Scan ====================

void SyncGraphDataStore::scanVerticesByLabel(GraphSession& gs, LabelId label_id,
                                             folly::FunctionRef<bool(VertexId)> callback) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return;

    wt::table_scan(gs, labelFwdTable(label_id), {}, [&](std::string_view key, std::string_view) {
        VertexId vid = KeyCodec::decodeLabelForwardKey(key);
        return callback(vid);
    });
}

// ==================== All-Vertex Scan ====================

void SyncGraphDataStore::scanAllVertices(GraphSession& gs, folly::FunctionRef<bool(VertexId)> callback) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return;

    wt::table_scan(gs, TABLE_VERTEX_EXISTENCE, {}, [&](std::string_view key, std::string_view) {
        VertexId vid = KeyCodec::decodeVertexExistenceKey(key);
        return callback(vid);
    });
}

// ==================== Edge ====================

std::optional<SyncGraphDataStore::AdjState> SyncGraphDataStore::getAdjacencyState(GraphSession& session, VertexId vid,
                                                                                  Direction direction) {
    auto val = wt::table_get(session, TABLE_VERTEX_DATA, KeyCodec::encodeVertexDataAdjStateKey(vid, direction));
    if (!val)
        return std::nullopt;
    auto [state, count] = KeyCodec::decodeAdjacencyState(*val);
    return AdjState{state, count};
}

std::optional<SyncGraphDataStore::AdjState> SyncGraphDataStore::getAdjacencyState(WT_SESSION* session, VertexId vid,
                                                                                  Direction direction) {
    auto val = wt::table_get(session, TABLE_VERTEX_DATA, KeyCodec::encodeVertexDataAdjStateKey(vid, direction));
    if (!val)
        return std::nullopt;
    auto [state, count] = KeyCodec::decodeAdjacencyState(*val);
    return AdjState{state, count};
}

bool SyncGraphDataStore::putAdjacencyState(GraphSession& session, VertexId vid, Direction direction,
                                           KeyCodec::AdjacencyCacheState state, uint32_t count) {
    return wt::table_put(session, TABLE_VERTEX_DATA, KeyCodec::encodeVertexDataAdjStateKey(vid, direction),
                         KeyCodec::encodeAdjacencyState(state, count));
}

bool SyncGraphDataStore::putAdjacencyState(WT_SESSION* session, VertexId vid, Direction direction,
                                           KeyCodec::AdjacencyCacheState state, uint32_t count) {
    return wt::table_put(session, TABLE_VERTEX_DATA, KeyCodec::encodeVertexDataAdjStateKey(vid, direction),
                         KeyCodec::encodeAdjacencyState(state, count));
}

bool SyncGraphDataStore::promoteAdjacency(GraphSession& session, VertexId vid, Direction direction,
                                          uint32_t cached_count) {
    (void)cached_count;
    const std::string prefix = KeyCodec::encodeVertexDataAdjPrefix(vid, direction);
    std::vector<std::string> keys;
    std::vector<std::pair<std::string, std::string>> entries; // edge_index key -> edge_id value
    wt::table_scan(session, TABLE_VERTEX_DATA, prefix, [&](std::string_view key, std::string_view value) {
        if (KeyCodec::isVertexDataAdjStateKey(key))
            return true;
        auto k = KeyCodec::decodeVertexDataAdjEdgeKey(key);
        KeyCodec::EdgeIndexKey idx{k.vertex_id, direction, k.edge_label_id, k.neighbor_id, k.edge_id};
        entries.emplace_back(KeyCodec::encodeEdgeIndexKey(idx), std::string(value));
        keys.emplace_back(key);
        return true;
    });
    if (session.transaction_failed())
        return false;
    for (const auto& [key, value] : entries)
        if (!wt::table_put(session, TABLE_EDGE_INDEX, key, value))
            return false;
    for (const auto& key : keys)
        if (!wt::table_del(session, TABLE_VERTEX_DATA, key))
            return false;
    return putAdjacencyState(session, vid, direction, KeyCodec::AdjacencyCacheState::OVERFLOWED, 0);
}

bool SyncGraphDataStore::insertAdjacencyEdge(GraphSession& session, VertexId vid, Direction direction,
                                             EdgeLabelId label_id, VertexId neighbor_id, EdgeId eid) {
    const std::string edge_val = ValueCodec::encodeU64(eid);
    if (adjacency_cache_capacity_ == 0) {
        KeyCodec::EdgeIndexKey idx{vid, direction, label_id, neighbor_id, eid};
        return wt::table_put(session, TABLE_EDGE_INDEX, KeyCodec::encodeEdgeIndexKey(idx), edge_val);
    }
    auto state = getAdjacencyState(session, vid, direction);
    if (session.transaction_failed())
        return false;
    if (!state || state->state == KeyCodec::AdjacencyCacheState::OVERFLOWED) {
        KeyCodec::EdgeIndexKey idx{vid, direction, label_id, neighbor_id, eid};
        return wt::table_put(session, TABLE_EDGE_INDEX, KeyCodec::encodeEdgeIndexKey(idx), edge_val);
    }
    if (state->count >= adjacency_cache_capacity_) {
        if (!promoteAdjacency(session, vid, direction, state->count))
            return false;
        KeyCodec::EdgeIndexKey idx{vid, direction, label_id, neighbor_id, eid};
        return wt::table_put(session, TABLE_EDGE_INDEX, KeyCodec::encodeEdgeIndexKey(idx), edge_val);
    }
    KeyCodec::VertexDataAdjEdgeKey key{vid, direction, label_id, neighbor_id, eid};
    if (!wt::table_put(session, TABLE_VERTEX_DATA, KeyCodec::encodeVertexDataAdjEdgeKey(key), edge_val))
        return false;
    return putAdjacencyState(session, vid, direction, KeyCodec::AdjacencyCacheState::COMPLETE, state->count + 1);
}

bool SyncGraphDataStore::deleteAdjacencyEdge(GraphSession& session, VertexId vid, Direction direction,
                                             EdgeLabelId label_id, VertexId neighbor_id, EdgeId eid) {
    (void)eid;
    if (adjacency_cache_capacity_ == 0) {
        KeyCodec::EdgeIndexKey idx{vid, direction, label_id, neighbor_id, eid};
        return wt::table_del(session, TABLE_EDGE_INDEX, KeyCodec::encodeEdgeIndexKey(idx));
    }
    auto state = getAdjacencyState(session, vid, direction);
    if (session.transaction_failed())
        return false;
    if (state && state->state == KeyCodec::AdjacencyCacheState::COMPLETE) {
        KeyCodec::VertexDataAdjEdgeKey key{vid, direction, label_id, neighbor_id, eid};
        if (!wt::table_del(session, TABLE_VERTEX_DATA, KeyCodec::encodeVertexDataAdjEdgeKey(key)))
            return false;
        uint32_t count = state->count > 0 ? state->count - 1 : 0;
        return putAdjacencyState(session, vid, direction, KeyCodec::AdjacencyCacheState::COMPLETE, count);
    }
    KeyCodec::EdgeIndexKey idx{vid, direction, label_id, neighbor_id, eid};
    return wt::table_del(session, TABLE_EDGE_INDEX, KeyCodec::encodeEdgeIndexKey(idx));
}

bool SyncGraphDataStore::collectCachedEdges(WT_SESSION* session, VertexId vid, Direction direction,
                                            std::optional<EdgeLabelId> label_filter,
                                            std::vector<ISyncGraphDataStore::EdgeIndexEntry>& out) {
    auto state = getAdjacencyState(session, vid, direction);
    if (!state || state->state != KeyCodec::AdjacencyCacheState::COMPLETE)
        return false;
    const std::string prefix = KeyCodec::encodeVertexDataAdjPrefix(vid, direction);
    wt::table_scan(session, TABLE_VERTEX_DATA, prefix, [&](std::string_view key, std::string_view value) {
        if (KeyCodec::isVertexDataAdjStateKey(key))
            return true;
        auto k = KeyCodec::decodeVertexDataAdjEdgeKey(key);
        if (label_filter && k.edge_label_id != *label_filter)
            return true;
        out.push_back({k.neighbor_id, k.edge_label_id, k.edge_id});
        return true;
    });
    return true;
}

bool SyncGraphDataStore::insertEdge(GraphSession& gs, EdgeId eid, VertexId src_id, VertexId dst_id,
                                    EdgeLabelId label_id, const Properties& props) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;

    const std::string edge_id_val = ValueCodec::encodeU64(eid);
    KeyCodec::EdgeTypeIndexKey type_key{src_id, dst_id, eid};
    if (!wt::table_put(gs, etypeTable(label_id), KeyCodec::encodeEdgeTypeIndexKey(type_key), edge_id_val))
        return false;

    for (uint16_t prop_id = 0; prop_id < props.size(); ++prop_id) {
        if (props[prop_id].has_value()) {
            auto ep_key = KeyCodec::encodeEPropKey(eid, prop_id);
            auto ep_val = ValueCodec::encode(props[prop_id].value());
            if (!wt::table_put(gs, epropTable(label_id), ep_key, ep_val))
                return false;
        }
    }

    if (!insertAdjacencyEdge(gs, src_id, Direction::OUT, label_id, dst_id, eid))
        return false;
    if (!insertAdjacencyEdge(gs, dst_id, Direction::IN, label_id, src_id, eid))
        return false;
    gs.statsDelta().edge_delta[label_id] += 1;
    return true;
}

bool SyncGraphDataStore::deleteEdge(GraphSession& gs, EdgeId eid, EdgeLabelId label_id, VertexId src_id,
                                    VertexId dst_id) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;

    if (!deleteAdjacencyEdge(gs, src_id, Direction::OUT, label_id, dst_id, eid))
        return false;
    if (!deleteAdjacencyEdge(gs, dst_id, Direction::IN, label_id, src_id, eid))
        return false;

    KeyCodec::EdgeTypeIndexKey type_key{src_id, dst_id, eid};
    wt::table_del(gs, etypeTable(label_id), KeyCodec::encodeEdgeTypeIndexKey(type_key));

    auto prefix = KeyCodec::encodeEPropPrefix(eid);
    wt::table_scan(gs, epropTable(label_id), prefix, [&](std::string_view key, std::string_view) {
        wt::table_del(gs, epropTable(label_id), key);
        return true;
    });

    gs.statsDelta().edge_delta[label_id] -= 1;
    return true;
}

// ==================== Edge Properties ====================

std::optional<Properties> SyncGraphDataStore::getEdgeProperties(GraphSession& gs, EdgeLabelId label_id, EdgeId eid) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return std::nullopt;

    auto prefix = KeyCodec::encodeEPropPrefix(eid);
    Properties props;
    bool found_any = false;

    wt::table_scan(gs, epropTable(label_id), prefix, [&](std::string_view key, std::string_view value) {
        auto [_, prop_id] = KeyCodec::decodeEPropKey(key);
        if (prop_id >= props.size())
            props.resize(prop_id + 1);
        props[prop_id] = ValueCodec::decode(value);
        found_any = true;
        return true;
    });

    if (!found_any)
        return std::nullopt;
    return props;
}

std::optional<PropertyValue> SyncGraphDataStore::getEdgeProperty(GraphSession& gs, EdgeLabelId label_id, EdgeId eid,
                                                                 uint16_t prop_id) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return std::nullopt;

    auto key = KeyCodec::encodeEPropKey(eid, prop_id);
    auto val = wt::table_get(gs, epropTable(label_id), key);
    if (!val)
        return std::nullopt;
    return ValueCodec::decode(*val);
}

std::vector<std::optional<PropertyValue>> SyncGraphDataStore::getEdgePropertyBatch(GraphSession& gs,
                                                                                   EdgeLabelId label_id,
                                                                                   const std::vector<EdgeId>& edge_ids,
                                                                                   uint16_t prop_id) {
    std::vector<std::optional<PropertyValue>> out;
    out.reserve(edge_ids.size());
    const std::string table = epropTable(label_id);
    CursorHandle cursor = gs.acquire_scan_cursor(table);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "getEdgePropertyBatch: cannot open cursor on " + table);
        out.resize(edge_ids.size());
        return out;
    }

    auto* c = cursor.get();
    // Expand produces edge ids in traversal order, not key order. Probe the
    // B-tree in sorted order so consecutive searches stay near each other;
    // the result is written back in the caller's order.
    std::vector<size_t> order(edge_ids.size());
    std::iota(order.begin(), order.end(), size_t{0});
    if (edge_ids.size() > 64) {
        std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return edge_ids[a] < edge_ids[b]; });
    }
    out.resize(edge_ids.size());
    std::string key;
    for (size_t out_index : order) {
        key = KeyCodec::encodeEPropKey(edge_ids[out_index], prop_id);
        setItem(c, key);
        int ret = (recordWtSearch(), c->search(c));
        if (ret == WT_NOTFOUND)
            continue;
        if (ret != 0) {
            gs.fail_from_wt(ret, "getEdgePropertyBatch: search failed");
            out.assign(edge_ids.size(), std::nullopt);
            return out;
        }
        out[out_index] = ValueCodec::decode(getValueViewFromCursor(c));
    }
    return out;
}

bool SyncGraphDataStore::putEdgeProperty(GraphSession& gs, EdgeLabelId label_id, EdgeId eid, uint16_t prop_id,
                                         const PropertyValue& value) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;

    auto key = KeyCodec::encodeEPropKey(eid, prop_id);
    return wt::table_put(gs, epropTable(label_id), key, ValueCodec::encode(value));
}

bool SyncGraphDataStore::deleteEdgeProperty(GraphSession& gs, EdgeLabelId label_id, EdgeId eid, uint16_t prop_id) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;

    auto key = KeyCodec::encodeEPropKey(eid, prop_id);
    return wt::table_del(gs, epropTable(label_id), key);
}

// ==================== Edge Traversal ====================

void SyncGraphDataStore::scanEdges(GraphSession& gs, VertexId vid, Direction direction,
                                   std::optional<EdgeLabelId> label_filter,
                                   folly::FunctionRef<bool(const EdgeIndexEntry&)> callback) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return;

    if (direction == Direction::BOTH) {
        scanEdges(gs, vid, Direction::OUT, label_filter, callback);
        scanEdges(gs, vid, Direction::IN, label_filter, callback);
        return;
    }

    auto state = adjacency_cache_capacity_ > 0 ? getAdjacencyState(gs.wt_session(), vid, direction) : std::nullopt;
    if (state && state->state == KeyCodec::AdjacencyCacheState::COMPLETE) {
        const std::string prefix = KeyCodec::encodeVertexDataAdjPrefix(vid, direction);
        wt::table_scan(gs, TABLE_VERTEX_DATA, prefix, [&](std::string_view key, std::string_view value) {
            if (KeyCodec::isVertexDataAdjStateKey(key))
                return true;
            auto k = KeyCodec::decodeVertexDataAdjEdgeKey(key);
            if (label_filter && k.edge_label_id != *label_filter)
                return true;
            EdgeIndexEntry entry{k.neighbor_id, k.edge_label_id, k.edge_id};
            return callback(entry);
        });
        return;
    }

    std::string prefix;
    if (label_filter) {
        prefix = KeyCodec::encodeEdgeIndexPrefix(vid, direction, *label_filter);
    } else {
        prefix = KeyCodec::encodeEdgeIndexPrefix(vid, direction);
    }

    wt::table_scan(gs, TABLE_EDGE_INDEX, prefix, [&](std::string_view key, std::string_view value) {
        auto decoded = KeyCodec::decodeEdgeIndexKey(key);
        EdgeIndexEntry entry{decoded.neighbor_id, decoded.edge_label_id, decoded.edge_id};
        return callback(entry);
    });
}

// Edge-index-only cursor factory used by `createEdgeScanCursor`'s overflow
// fallback.
std::unique_ptr<ISyncGraphDataStore::IEdgeScanCursor>
SyncGraphDataStore::createEdgeIndexScanCursor(GraphSession& gs, VertexId vid, Direction direction,
                                              std::optional<EdgeLabelId> label_filter) {
    if (!gs.wt_session() || direction == Direction::BOTH)
        return nullptr;
    const std::string prefix = label_filter ? KeyCodec::encodeEdgeIndexPrefix(vid, direction, *label_filter)
                                            : KeyCodec::encodeEdgeIndexPrefix(vid, direction);
    CursorHandle cursor = gs.acquire_scan_cursor(TABLE_EDGE_INDEX);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "cannot open cursor on table:edge_index");
        return nullptr;
    }
    return std::make_unique<EdgeScanCursorImpl>(gs, std::move(cursor), prefix);
}

void SyncGraphDataStore::scanEdgesBatch(GraphSession& gs, const std::vector<VertexId>& src_ids, Direction direction,
                                        std::optional<EdgeLabelId> label_filter,
                                        folly::FunctionRef<bool(VertexId, const EdgeIndexEntry&)> callback) {
    WT_SESSION* session = gs.wt_session();
    if (!session || src_ids.empty())
        return;
    if (direction == Direction::BOTH) {
        scanEdgesBatch(gs, src_ids, Direction::OUT, label_filter, callback);
        scanEdgesBatch(gs, src_ids, Direction::IN, label_filter, callback);
        return;
    }
    if (adjacency_cache_capacity_ > 0) {
        for (VertexId vid : src_ids) {
            auto cursor = createEdgeScanCursor(gs, vid, direction, label_filter);
            if (!cursor)
                continue;
            while (cursor->valid()) {
                if (!callback(vid, cursor->entry()))
                    return;
                cursor->next();
            }
        }
        return;
    }

    CursorHandle cursor = gs.acquire_scan_cursor(TABLE_EDGE_INDEX);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "scanEdgesBatch: cannot open cursor on table:edge_index");
        return;
    }
    auto* c = cursor.get();
    uint8_t prefix_buf[11];
    prefix_buf[8] = static_cast<uint8_t>(direction);
    size_t prefix_len = 9;
    if (label_filter) {
        encodeU16BEBuf(prefix_buf + 9, *label_filter);
        prefix_len = 11;
    }
    const std::string_view prefix(reinterpret_cast<const char*>(prefix_buf), prefix_len);
    for (VertexId vid : src_ids) {
        encodeU64BEBuf(prefix_buf, vid);
        setItem(c, prefix);
        int exact = 0;
        int ret = (recordWtSearchNear(), c->search_near(c, &exact));
        if (ret == WT_NOTFOUND)
            continue;
        if (ret != 0) {
            gs.fail_from_wt(ret, "scanEdgesBatch: search_near failed");
            return;
        }
        if (exact < 0)
            ret = c->next(c);
        while (ret == 0) {
            std::string_view key = getKeyViewFromCursor(c);
            if (!key.starts_with(prefix))
                break;
            auto decoded = KeyCodec::decodeEdgeIndexKey(key);
            EdgeIndexEntry entry{decoded.neighbor_id, decoded.edge_label_id, decoded.edge_id};
            if (!callback(vid, entry))
                return;
            ret = c->next(c);
        }
        if (ret != 0 && ret != WT_NOTFOUND) {
            gs.fail_from_wt(ret, "scanEdgesBatch: next failed");
            return;
        }
    }
}

void SyncGraphDataStore::scanEdgesExact(GraphSession& gs, VertexId vid, Direction direction, EdgeLabelId label_id,
                                        VertexId neighbor_id,
                                        folly::FunctionRef<bool(const EdgeIndexEntry&)> callback) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return;
    if (adjacency_cache_capacity_ > 0) {
        // COMPLETE adjacency lives outside edge_index; keep the old scan.
        scanEdges(gs, vid, direction, label_id, [&](const EdgeIndexEntry& e) {
            if (e.neighbor_id != neighbor_id)
                return true;
            return callback(e);
        });
        return;
    }
    auto prefix = KeyCodec::encodeEdgeIndexPrefix(vid, direction, label_id, neighbor_id);
    wt::table_scan(gs, TABLE_EDGE_INDEX, prefix, [&](std::string_view key, std::string_view value) {
        auto decoded = KeyCodec::decodeEdgeIndexKey(key);
        EdgeIndexEntry entry{decoded.neighbor_id, decoded.edge_label_id, decoded.edge_id};
        return callback(entry);
    });
}

void SyncGraphDataStore::scanEdgesExactBatch(GraphSession& gs, const std::vector<ExactEdgeQuery>& queries,
                                             folly::FunctionRef<bool(size_t, const EdgeIndexEntry&)> callback) {
    WT_SESSION* session = gs.wt_session();
    if (!session || queries.empty())
        return;
    if (adjacency_cache_capacity_ > 0) {
        // COMPLETE adjacency lives outside edge_index; keep the scan path but
        // still reject non-neighbours here instead of opening a cursor per row.
        for (size_t i = 0; i < queries.size(); ++i) {
            const auto& query = queries[i];
            scanEdges(gs, query.src_id, query.direction, query.label_id, [&](const EdgeIndexEntry& entry) {
                if (entry.neighbor_id != query.neighbor_id)
                    return true;
                return callback(i, entry);
            });
        }
        return;
    }

    CursorHandle cursor = gs.acquire_scan_cursor(TABLE_EDGE_INDEX);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "scanEdgesExactBatch: cannot open cursor on table:edge_index");
        return;
    }
    auto* c = cursor.get();
    auto seek = [&](size_t query_index, Direction direction) -> bool {
        const auto& query = queries[query_index];
        const std::string prefix =
            KeyCodec::encodeEdgeIndexPrefix(query.src_id, direction, query.label_id, query.neighbor_id);
        setItem(c, prefix);
        int exact = 0;
        int ret = (recordWtSearchNear(), c->search_near(c, &exact));
        if (ret == WT_NOTFOUND)
            return true;
        if (ret != 0) {
            gs.fail_from_wt(ret, "scanEdgesExactBatch: search_near failed");
            return false;
        }
        if (exact < 0) {
            // The cursor sits on the key just below the prefix range; the next
            // key is the first candidate (if any).
            ret = c->next(c);
            if (ret == WT_NOTFOUND)
                return true;
            if (ret != 0) {
                gs.fail_from_wt(ret, "scanEdgesExactBatch: next failed");
                return false;
            }
        }
        while (ret == 0) {
            std::string_view key = getKeyViewFromCursor(c);
            if (!key.starts_with(prefix))
                break;
            auto decoded = KeyCodec::decodeEdgeIndexKey(key);
            EdgeIndexEntry entry{decoded.neighbor_id, decoded.edge_label_id, decoded.edge_id};
            if (!callback(query_index, entry))
                return false;
            ret = c->next(c);
        }
        if (ret != 0 && ret != WT_NOTFOUND) {
            gs.fail_from_wt(ret, "scanEdgesExactBatch: next failed");
            return false;
        }
        return true;
    };

    for (size_t i = 0; i < queries.size(); ++i) {
        if (queries[i].direction == Direction::BOTH) {
            if (!seek(i, Direction::OUT) || !seek(i, Direction::IN))
                return;
        } else if (!seek(i, queries[i].direction)) {
            return;
        }
    }
}

void SyncGraphDataStore::scanEdgesByType(GraphSession& gs, EdgeLabelId label_id, std::optional<VertexId> src_filter,
                                         std::optional<VertexId> dst_filter,
                                         folly::FunctionRef<bool(const EdgeTypeIndexEntry&)> callback) {
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return;

    std::string prefix;
    if (src_filter && dst_filter) {
        prefix = KeyCodec::encodeEdgeTypeIndexPrefix(*src_filter, *dst_filter);
    } else if (src_filter) {
        prefix = KeyCodec::encodeEdgeTypeIndexPrefix(*src_filter);
    }

    wt::table_scan(gs, etypeTable(label_id), prefix, [&](std::string_view key, std::string_view value) {
        auto decoded = KeyCodec::decodeEdgeTypeIndexKey(key);
        EdgeTypeIndexEntry entry{decoded.src_vertex_id, decoded.dst_vertex_id, decoded.edge_id};
        return callback(entry);
    });
}

// ==================== Statistics ====================

uint64_t SyncGraphDataStore::countVerticesByLabel(GraphSession& gs, LabelId label_id) {
    uint64_t count = 0;
    scanVerticesByLabel(gs, label_id, [&](VertexId) {
        ++count;
        return true;
    });
    return count;
}

uint64_t SyncGraphDataStore::countDegree(GraphSession& gs, VertexId vid, Direction direction,
                                         std::optional<EdgeLabelId> label_filter) {
    if (adjacency_cache_capacity_ > 0 && direction != Direction::BOTH && !label_filter) {
        auto state = getAdjacencyState(gs.wt_session(), vid, direction);
        if (state && state->state == KeyCodec::AdjacencyCacheState::COMPLETE)
            return state->count;
    }
    uint64_t count = 0;
    scanEdges(gs, vid, direction, label_filter, [&](const EdgeIndexEntry&) {
        ++count;
        return true;
    });
    return count;
}

// ==================== Scan Cursor Factories ====================

std::unique_ptr<ISyncGraphDataStore::IVertexScanCursor> SyncGraphDataStore::createVertexScanCursor(GraphSession& gs,
                                                                                                   LabelId label_id) {
    if (label_id == INVALID_LABEL_ID)
        return nullptr;
    const std::string table = labelFwdTable(label_id);
    CursorHandle cursor = gs.acquire_scan_cursor(table);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "createVertexScanCursor: cannot open cursor on " + table);
        return nullptr;
    }
    return std::make_unique<VertexScanCursorImpl>(gs, std::move(cursor));
}

std::unique_ptr<ISyncGraphDataStore::IVertexScanCursor>
SyncGraphDataStore::createAllVertexScanCursor(GraphSession& gs) {
    const std::string table = TABLE_VERTEX_EXISTENCE;
    CursorHandle cursor = gs.acquire_scan_cursor(table);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "createAllVertexScanCursor: cannot open cursor on " + table);
        return nullptr;
    }
    return std::make_unique<VertexScanCursorImpl>(gs, std::move(cursor), /*existence_keys=*/true);
}

std::unique_ptr<ISyncGraphDataStore::IEdgeTypeScanCursor>
SyncGraphDataStore::createEdgeTypeScanCursor(GraphSession& gs, EdgeLabelId label_id, std::optional<VertexId> src_filter,
                                             std::optional<VertexId> dst_filter) {
    std::string prefix;
    if (src_filter && dst_filter) {
        prefix = KeyCodec::encodeEdgeTypeIndexPrefix(*src_filter, *dst_filter);
    } else if (src_filter) {
        prefix = KeyCodec::encodeEdgeTypeIndexPrefix(*src_filter);
    }

    const std::string table = etypeTable(label_id);
    CursorHandle cursor = gs.acquire_scan_cursor(table);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "createEdgeTypeScanCursor: cannot open cursor on " + table);
        return nullptr;
    }
    return std::make_unique<EdgeTypeScanCursorImpl>(gs, std::move(cursor), prefix);
}

// ==================== VertexScanCursorImpl ====================

VertexScanCursorImpl::VertexScanCursorImpl(GraphSession& session, CursorHandle cursor, bool existence_keys)
    : session_(session), cursor_(std::move(cursor)), existence_keys_(existence_keys) {
    if (!cursor_)
        return;

    const int ret = cursor_.get()->next(cursor_.get());
    if (ret == 0) {
        readCurrent();
    } else if (ret != WT_NOTFOUND) {
        session_.fail_from_wt(ret, "VertexScanCursor: failed to position cursor");
    }
}

VertexScanCursorImpl::~VertexScanCursorImpl() = default;

void VertexScanCursorImpl::readCurrent() {
    const auto key = getKeyViewFromCursor(cursor_.get());
    current_vid_ = existence_keys_ ? KeyCodec::decodeVertexExistenceKey(key) : KeyCodec::decodeLabelForwardKey(key);
    valid_ = true;
}

bool VertexScanCursorImpl::valid() const {
    return valid_;
}
VertexId VertexScanCursorImpl::vertexId() const {
    return current_vid_;
}

void VertexScanCursorImpl::next() {
    if (!cursor_) {
        valid_ = false;
        return;
    }
    const int ret = cursor_.get()->next(cursor_.get());
    if (ret == WT_NOTFOUND) {
        valid_ = false;
        return;
    }
    if (ret != 0) {
        valid_ = false;
        session_.fail_from_wt(ret, "VertexScanCursor: next failed");
        return;
    }
    readCurrent();
}

// ==================== EdgeScanCursorImpl ====================

EdgeScanCursorImpl::EdgeScanCursorImpl(GraphSession& session, CursorHandle cursor, std::string_view prefix)
    : session_(session), cursor_(std::move(cursor)), prefix_(prefix) {
    if (!cursor_)
        return;

    auto* c = cursor_.get();
    setItem(c, prefix_);
    int exact = 0;
    int ret = (recordWtSearchNear(), c->search_near(c, &exact));
    if (ret != 0 && ret != WT_NOTFOUND) {
        session_.fail_from_wt(ret, "EdgeScanCursor: search_near failed");
        return;
    }
    if (ret != 0 || exact < 0) {
        ret = c->next(c);
    }

    if (ret == 0) {
        readCurrent();
    } else if (ret != WT_NOTFOUND) {
        session_.fail_from_wt(ret, "EdgeScanCursor: failed to position cursor");
    }
}

EdgeScanCursorImpl::~EdgeScanCursorImpl() = default;

void EdgeScanCursorImpl::readCurrent() {
    auto* c = cursor_.get();
    const auto key = getKeyViewFromCursor(c);
    if (!key.starts_with(prefix_)) {
        valid_ = false;
        return;
    }

    const auto value = getValueViewFromCursor(c);
    auto decoded = KeyCodec::decodeEdgeIndexKey(key);
    current_ = {decoded.neighbor_id, decoded.edge_label_id, decoded.edge_id};
    valid_ = true;
}

bool EdgeScanCursorImpl::valid() const {
    return valid_;
}
const ISyncGraphDataStore::EdgeIndexEntry& EdgeScanCursorImpl::entry() const {
    return current_;
}

void EdgeScanCursorImpl::next() {
    if (!cursor_) {
        valid_ = false;
        return;
    }
    auto* c = cursor_.get();
    const int ret = c->next(c);
    if (ret == WT_NOTFOUND) {
        valid_ = false;
        return;
    }
    if (ret != 0) {
        valid_ = false;
        session_.fail_from_wt(ret, "EdgeScanCursor: next failed");
        return;
    }
    readCurrent();
}

// BOTH-direction cursor: merges OUT and IN scans into a single iterator.
class MergedEdgeScanCursor : public ISyncGraphDataStore::IEdgeScanCursor {
public:
    MergedEdgeScanCursor(GraphSession& session, CursorHandle first, CursorHandle second, VertexId vid,
                         std::optional<EdgeLabelId> label_filter)
        : cursor1_(session, std::move(first), makePrefix(vid, Direction::OUT, label_filter)),
          cursor2_(session, std::move(second), makePrefix(vid, Direction::IN, label_filter)), onFirst_(true) {}

    const EdgeScanCursorImpl& active() const {
        if (onFirst_ && cursor1_.valid())
            return cursor1_;
        return cursor2_;
    }
    EdgeScanCursorImpl& active() {
        if (onFirst_ && cursor1_.valid())
            return cursor1_;
        return cursor2_;
    }

    bool valid() const override {
        return active().valid();
    }
    const ISyncGraphDataStore::EdgeIndexEntry& entry() const override {
        return active().entry();
    }
    void next() override {
        auto& a = active();
        a.next();
        if (!a.valid() && onFirst_)
            onFirst_ = false;
    }

private:
    static std::string makePrefix(VertexId vid, Direction dir, std::optional<EdgeLabelId> label) {
        if (label)
            return KeyCodec::encodeEdgeIndexPrefix(vid, dir, *label);
        return KeyCodec::encodeEdgeIndexPrefix(vid, dir);
    }

    EdgeScanCursorImpl cursor1_, cursor2_;
    bool onFirst_;
};

std::unique_ptr<ISyncGraphDataStore::IEdgeScanCursor>
SyncGraphDataStore::createEdgeScanCursor(GraphSession& gs, VertexId vid, Direction direction,
                                         std::optional<EdgeLabelId> label_filter) {
    if (direction == Direction::BOTH) {
        std::vector<EdgeIndexEntry> entries;
        scanEdges(gs, vid, direction, label_filter, [&](const EdgeIndexEntry& e) {
            entries.push_back(e);
            return true;
        });
        return std::make_unique<VectorEdgeScanCursor>(std::move(entries));
    }

    if (adjacency_cache_capacity_ > 0) {
        CursorHandle cache_cursor = gs.acquire_scan_cursor(TABLE_VERTEX_DATA);
        if (!cache_cursor) {
            const int error = cache_cursor.error();
            gs.fail_from_wt(error, "createEdgeScanCursor: cannot open cursor on " + std::string(TABLE_VERTEX_DATA));
            return nullptr;
        }
        auto cached = std::make_unique<VertexDataEdgeScanCursor>(
            gs, std::move(cache_cursor), KeyCodec::encodeVertexDataAdjPrefix(vid, direction), label_filter);
        if (cached->cacheUsable())
            return cached;
    }

    return createEdgeIndexScanCursor(gs, vid, direction, label_filter);
}

// ==================== VertexDataEdgeScanCursorImpl ====================

VertexDataEdgeScanCursor::VertexDataEdgeScanCursor(GraphSession& session, CursorHandle cursor, std::string_view prefix,
                                                   std::optional<EdgeLabelId> label_filter)
    : session_(session), cursor_(std::move(cursor)), prefix_(prefix), label_filter_(label_filter) {
    if (!cursor_)
        return;
    auto* c = cursor_.get();
    setItem(c, prefix_);
    int exact = 0;
    int ret = (recordWtSearchNear(), c->search_near(c, &exact));
    if (ret == WT_NOTFOUND)
        return;
    if (ret != 0) {
        session_.fail_from_wt(ret, "VertexDataEdgeScanCursor: search_near failed");
        return;
    }
    if (exact < 0)
        ret = c->next(c);
    if (ret != 0)
        return;

    const auto state_key = getKeyViewFromCursor(c);
    if (!state_key.starts_with(prefix_)) {
        cache_usable_ = true; // COMPLETE with zero edges
        return;
    }
    if (!KeyCodec::isVertexDataAdjStateKey(state_key)) {
        cache_usable_ = false;
        return;
    }
    auto [state, count] = KeyCodec::decodeAdjacencyState(getValueViewFromCursor(c));
    (void)count;
    cache_usable_ = state == KeyCodec::AdjacencyCacheState::COMPLETE;
    if (!cache_usable_)
        return;

    ret = c->next(c);
    if (ret == WT_NOTFOUND) {
        valid_ = false;
        return;
    }
    if (ret != 0) {
        session_.fail_from_wt(ret, "VertexDataEdgeScanCursor: next failed");
        return;
    }
    readCurrent();
}

void VertexDataEdgeScanCursor::readCurrent() {
    if (!cursor_)
        return;
    auto* c = cursor_.get();
    while (true) {
        const auto key = getKeyViewFromCursor(c);
        if (!key.starts_with(prefix_)) {
            valid_ = false;
            return;
        }
        if (KeyCodec::isVertexDataAdjStateKey(key)) {
            const int ret = c->next(c);
            if (ret != 0) {
                valid_ = false;
                return;
            }
            continue;
        }
        auto k = KeyCodec::decodeVertexDataAdjEdgeKey(key);
        if (label_filter_ && k.edge_label_id != *label_filter_) {
            const int ret = c->next(c);
            if (ret != 0) {
                valid_ = false;
                return;
            }
            continue;
        }
        current_ = {k.neighbor_id, k.edge_label_id, k.edge_id};
        valid_ = true;
        return;
    }
}

void VertexDataEdgeScanCursor::next() {
    if (!cursor_ || !valid_)
        return;
    auto* c = cursor_.get();
    const int ret = c->next(c);
    if (ret != 0) {
        valid_ = false;
        return;
    }
    readCurrent();
}

// ==================== EdgeTypeScanCursorImpl ====================

EdgeTypeScanCursorImpl::EdgeTypeScanCursorImpl(GraphSession& session, CursorHandle cursor, std::string_view prefix)
    : session_(session), cursor_(std::move(cursor)), prefix_(prefix) {
    if (!cursor_)
        return;

    auto* c = cursor_.get();
    int ret;
    if (prefix_.empty()) {
        ret = c->next(c);
    } else {
        setItem(c, prefix_);
        int exact = 0;
        ret = (recordWtSearchNear(), c->search_near(c, &exact));
        if (ret != 0 && ret != WT_NOTFOUND) {
            session_.fail_from_wt(ret, "EdgeTypeScanCursor: search_near failed");
            return;
        }
        if (ret != 0 || exact < 0) {
            ret = c->next(c);
        }
    }

    if (ret == 0) {
        readCurrent();
    } else if (ret != WT_NOTFOUND) {
        session_.fail_from_wt(ret, "EdgeTypeScanCursor: failed to position cursor");
    }
}

EdgeTypeScanCursorImpl::~EdgeTypeScanCursorImpl() = default;

void EdgeTypeScanCursorImpl::readCurrent() {
    auto* c = cursor_.get();
    const auto key = getKeyViewFromCursor(c);
    if (!prefix_.empty() && !key.starts_with(prefix_)) {
        valid_ = false;
        return;
    }

    const auto value = getValueViewFromCursor(c);
    auto decoded = KeyCodec::decodeEdgeTypeIndexKey(key);
    current_ = {decoded.src_vertex_id, decoded.dst_vertex_id, decoded.edge_id};
    valid_ = true;
}

bool EdgeTypeScanCursorImpl::valid() const {
    return valid_;
}
const ISyncGraphDataStore::EdgeTypeIndexEntry& EdgeTypeScanCursorImpl::entry() const {
    return current_;
}

void EdgeTypeScanCursorImpl::next() {
    if (!cursor_) {
        valid_ = false;
        return;
    }
    auto* c = cursor_.get();
    const int ret = c->next(c);
    if (ret == WT_NOTFOUND) {
        valid_ = false;
        return;
    }
    if (ret != 0) {
        valid_ = false;
        session_.fail_from_wt(ret, "EdgeTypeScanCursor: next failed");
        return;
    }
    readCurrent();
}

// ==================== Index DDL ====================

bool SyncGraphDataStore::createIndex(const std::string& table_name) {
    if (!isOpen())
        return false;
    WtSession session = conn().make_session();
    return schema_ddl_.ensure_tables(session, {table_name});
}

bool SyncGraphDataStore::dropIndex(const std::string& table_name) {
    if (!isOpen())
        return false;
    WtSession session = conn().make_session();
    // ENOENT 视为成功 ⇒ drop 幂等 ✓
    return schema_ddl_.drop_tables(session, {table_name});
}

// ==================== Index Entry Operations ====================

bool SyncGraphDataStore::insertIndexEntry(GraphSession& gs, const std::string& table, const PropertyValue& value,
                                          uint64_t entity_id, bool ascending) {
    auto key = IndexKeyCodec::encodeIndexKey(value, entity_id, ascending);
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;
    return wt::table_put(gs, table, key, {});
}

bool SyncGraphDataStore::deleteIndexEntry(GraphSession& gs, const std::string& table, const PropertyValue& value,
                                          uint64_t entity_id, bool ascending) {
    auto key = IndexKeyCodec::encodeIndexKey(value, entity_id, ascending);
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;
    return wt::table_del(gs, table, key);
}

bool SyncGraphDataStore::insertIndexEntry(GraphSession& gs, const std::string& table, const PropertyValue& value,
                                          uint64_t entity_id, std::string_view payload, bool ascending) {
    auto key = IndexKeyCodec::encodeIndexKey(value, entity_id, ascending);
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;
    return wt::table_put(gs, table, key, payload);
}

bool SyncGraphDataStore::insertIndexEntry(GraphSession& gs, const std::string& table,
                                          const std::vector<PropertyValue>& values, uint64_t entity_id,
                                          const IndexAccessorDirections& directions) {
    auto key = IndexKeyCodec::encodeIndexKey(values, entity_id, directions);
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;
    return wt::table_put(gs, table, key, {});
}

bool SyncGraphDataStore::insertIndexEntry(GraphSession& gs, const std::string& table,
                                          const std::vector<PropertyValue>& values, uint64_t entity_id,
                                          std::string_view payload, const IndexAccessorDirections& directions) {
    auto key = IndexKeyCodec::encodeIndexKey(values, entity_id, directions);
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;
    return wt::table_put(gs, table, key, payload);
}

bool SyncGraphDataStore::deleteIndexEntry(GraphSession& gs, const std::string& table,
                                          const std::vector<PropertyValue>& values, uint64_t entity_id,
                                          const IndexAccessorDirections& directions) {
    auto key = IndexKeyCodec::encodeIndexKey(values, entity_id, directions);
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;
    return wt::table_del(gs, table, key);
}

UniqueIndexInsertResult SyncGraphDataStore::insertUniqueIndexEntry(GraphSession& gs, const std::string& table,
                                                                   const std::vector<PropertyValue>& values,
                                                                   uint64_t entity_id, std::string_view payload,
                                                                   const IndexAccessorDirections& directions) {
    auto key = IndexKeyCodec::encodeUniqueIndexKey(values, directions);
    auto value = IndexKeyCodec::encodeUniqueIndexValue(entity_id, payload);
    CursorHandle cursor = gs.acquire_no_overwrite_cursor(table);
    if (!cursor) {
        gs.fail_from_wt(cursor.error(), "insertUniqueIndexEntry: cannot open cursor on " + table);
        return UniqueIndexInsertResult::Failed;
    }
    WT_CURSOR* c = cursor.get();
    setItem(c, key);
    setValueItem(c, value);
    const int ret = c->insert(c);
    if (ret == 0)
        return UniqueIndexInsertResult::Applied;

    if (ret == WT_DUPLICATE_KEY) {
        std::string existing;
        if (getValueChecked(c, existing) != 0) {
            gs.fail(TxnErrorClass::UniqueConflict, WT_DUPLICATE_KEY, "unique index duplicate value unreadable");
            return UniqueIndexInsertResult::Failed;
        }
        auto decoded = IndexKeyCodec::decodeUniqueIndexValue(existing);
        if (!decoded) {
            gs.fail_from_wt(EINVAL, "corrupt unique index value in " + table);
            return UniqueIndexInsertResult::Failed;
        }
        if (decoded->entity_id != entity_id) {
            gs.fail(TxnErrorClass::UniqueConflict, WT_DUPLICATE_KEY, "unique index constraint violated on " + table);
            return UniqueIndexInsertResult::Duplicate;
        }
        // 同一实体的重复写入是索引更新（例如边 payload 变化），不是唯一冲突。
        if (decoded->payload == payload)
            return UniqueIndexInsertResult::Applied;
        if (!wt::table_put(gs, table, key, value))
            return UniqueIndexInsertResult::Failed;
        return UniqueIndexInsertResult::Applied;
    }

    if (ret == WT_ROLLBACK) {
        int err = 0;
        int sub_level = 0;
        const char* message = nullptr;
        gs.wt_session()->get_last_error(gs.wt_session(), &err, &sub_level, &message);
        if (sub_level == WT_WRITE_CONFLICT) {
            gs.fail(TxnErrorClass::UniqueConflict, WT_ROLLBACK,
                    "unique index conflict with a concurrent transaction on " + table);
            return UniqueIndexInsertResult::Duplicate;
        }
    }

    gs.fail_from_wt(ret, "insertUniqueIndexEntry failed on " + table);
    return UniqueIndexInsertResult::Failed;
}

bool SyncGraphDataStore::deleteUniqueIndexEntry(GraphSession& gs, const std::string& table,
                                                const std::vector<PropertyValue>& values, uint64_t entity_id,
                                                const IndexAccessorDirections& directions) {
    auto key = IndexKeyCodec::encodeUniqueIndexKey(values, directions);
    CursorHandle cursor = gs.acquire_cursor(table);
    if (!cursor) {
        gs.fail_from_wt(cursor.error(), "deleteUniqueIndexEntry: cannot open cursor on " + table);
        return false;
    }
    WT_CURSOR* c = cursor.get();
    setItem(c, key);
    const int search_ret = c->search(c);
    if (search_ret == WT_NOTFOUND)
        return true;
    if (search_ret != 0) {
        gs.fail_from_wt(search_ret, "deleteUniqueIndexEntry: search failed on " + table);
        return false;
    }
    std::string existing;
    if (getValueChecked(c, existing) != 0) {
        gs.fail_from_wt(EINVAL, "deleteUniqueIndexEntry: cannot read value on " + table);
        return false;
    }
    auto decoded = IndexKeyCodec::decodeUniqueIndexValue(existing);
    if (!decoded) {
        gs.fail_from_wt(EINVAL, "deleteUniqueIndexEntry: corrupt unique index value on " + table);
        return false;
    }
    if (decoded->entity_id != entity_id)
        return true; // 该 key 已不属于要删除的实体：不能误删
    const int remove_ret = c->remove(c);
    if (remove_ret != 0 && remove_ret != WT_NOTFOUND) {
        gs.fail_from_wt(remove_ret, "deleteUniqueIndexEntry: remove failed on " + table);
        return false;
    }
    return true;
}

bool SyncGraphDataStore::putDeltaEntry(GraphSession& gs, const std::string& delta_table,
                                       const std::vector<PropertyValue>& values, uint64_t entity_id, bool is_delete,
                                       std::string_view payload, const IndexAccessorDirections& directions) {
    auto key = IndexKeyCodec::encodeIndexKey(values, entity_id, directions);
    auto encoded = encodeIndexDeltaValue(is_delete ? IndexDeltaOp::kDelete : IndexDeltaOp::kPut, payload);
    return wt::table_put(gs, delta_table, key, encoded);
}

size_t SyncGraphDataStore::replayDeltaBatch(GraphSession& gs, const std::string& index_table,
                                            const std::string& delta_table, size_t max_rows,
                                            std::string_view start_after, std::string& last_key_out, bool unique) {
    if (unique)
        return replayUniqueDeltaBatch(gs, index_table, delta_table, max_rows, start_after, last_key_out);

    last_key_out.clear();
    if (max_rows == 0)
        return 0;

    CursorHandle cursor = gs.acquire_scan_cursor(delta_table);
    if (!cursor) {
        gs.fail_from_wt(cursor.error(), "replayDeltaBatch: cannot open cursor on " + delta_table);
        return 0;
    }
    WT_CURSOR* c = cursor.get();
    int ret = 0;
    if (!start_after.empty()) {
        setItem(c, start_after);
        int cmp = 0;
        ret = c->search_near(c, &cmp);
        if (ret == WT_NOTFOUND)
            return 0;
        if (ret != 0) {
            gs.fail_from_wt(ret, "replayDeltaBatch: search_near failed on " + delta_table);
            return 0;
        }
        if (cmp <= 0) { // 定位到 <= start_after：跳到下一个
            ret = c->next(c);
            if (ret == WT_NOTFOUND)
                return 0;
            if (ret != 0) {
                gs.fail_from_wt(ret, "replayDeltaBatch: next failed on " + delta_table);
                return 0;
            }
        }
    } else {
        ret = c->reset(c);
        if (ret != 0) {
            gs.fail_from_wt(ret, "replayDeltaBatch: reset failed on " + delta_table);
            return 0;
        }
        ret = c->next(c);
        if (ret == WT_NOTFOUND)
            return 0;
        if (ret != 0) {
            gs.fail_from_wt(ret, "replayDeltaBatch: next failed on " + delta_table);
            return 0;
        }
    }

    size_t applied = 0;
    while (applied < max_rows) {
        std::string key;
        if ((ret = getKeyChecked(c, key)) != 0) {
            gs.fail_from_wt(ret, "replayDeltaBatch: get_key failed on " + delta_table);
            return applied;
        }
        std::string raw_value;
        if ((ret = getValueChecked(c, raw_value)) != 0) {
            gs.fail_from_wt(ret, "replayDeltaBatch: get_value failed on " + delta_table);
            return applied;
        }
        auto delta = decodeIndexDeltaValue(raw_value);
        if (!delta) {
            gs.fail_from_wt(EINVAL, "replayDeltaBatch: corrupt delta value in " + delta_table);
            return applied;
        }

        // delta 的 key 与索引表 key 布局完全一致 ⇒ 直接按原始 key 应用（不解码属性值）。
        const bool ok = delta->op == IndexDeltaOp::kPut ? wt::table_put(gs, index_table, key, delta->payload)
                                                        : wt::table_del(gs, index_table, key);
        if (!ok)
            return applied; // 错误已由 table_put/table_del 粘到会话上（禁止提交）

        // 应用后删掉该 delta 行（同一事务）：变更表始终只装"未应用的变更"。
        ret = c->remove(c);
        if (ret != 0 && ret != WT_NOTFOUND) {
            gs.fail_from_wt(ret, "replayDeltaBatch: remove failed on " + delta_table);
            return applied;
        }
        last_key_out = std::move(key);
        ++applied;

        ret = c->next(c);
        if (ret == WT_NOTFOUND)
            break;
        if (ret != 0) {
            gs.fail_from_wt(ret, "replayDeltaBatch: next failed on " + delta_table);
            return applied;
        }
    }
    return applied;
}

std::optional<bool> SyncGraphDataStore::indexHasDuplicateKeys(GraphSession& gs, const std::string& table) {
    CursorHandle cursor = gs.acquire_scan_cursor(table);
    if (!cursor) {
        gs.fail_from_wt(cursor.error(), "indexHasDuplicateKeys: cannot open cursor on " + table);
        return std::nullopt;
    }
    WT_CURSOR* c = cursor.get();
    int ret = c->reset(c);
    if (ret != 0) {
        gs.fail_from_wt(ret, "indexHasDuplicateKeys: reset failed on " + table);
        return std::nullopt;
    }
    ret = c->next(c);
    if (ret == WT_NOTFOUND)
        return false;
    if (ret != 0) {
        gs.fail_from_wt(ret, "indexHasDuplicateKeys: next failed on " + table);
        return std::nullopt;
    }

    std::string previous;
    while (true) {
        std::string key;
        if ((ret = getKeyChecked(c, key)) != 0) {
            gs.fail_from_wt(ret, "indexHasDuplicateKeys: get_key failed on " + table);
            return std::nullopt;
        }
        if (!previous.empty() && key.size() >= 8 && previous.size() >= 8) {
            const std::string_view previous_value(previous.data(), previous.size() - 8);
            const std::string_view current_value(key.data(), key.size() - 8);
            if (previous_value == current_value)
                return true; // 同键不同实体 ⇒ 唯一索引冲突
        }
        previous = std::move(key);
        ret = c->next(c);
        if (ret == WT_NOTFOUND)
            return false;
        if (ret != 0) {
            gs.fail_from_wt(ret, "indexHasDuplicateKeys: next failed on " + table);
            return std::nullopt;
        }
    }
}

bool SyncGraphDataStore::checkUniqueConstraint(GraphSession& gs, const std::string& table, const PropertyValue& value,
                                               bool ascending) {
    auto prefix = IndexKeyCodec::encodeEqualityPrefix(value, ascending);
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;
    bool found = false;
    wt::table_scan(gs, table, prefix, [&](std::string_view key, std::string_view /*val*/) {
        if (key.size() >= prefix.size()) {
            found = true;
            return false;
        }
        return true;
    });
    return !found;
}

bool SyncGraphDataStore::checkUniqueConstraint(GraphSession& gs, const std::string& table,
                                               const std::vector<PropertyValue>& values,
                                               const IndexAccessorDirections& directions) {
    auto prefix = IndexKeyCodec::encodeEqualityPrefix(values, directions);
    WT_SESSION* session = gs.wt_session();
    if (!session)
        return false;
    bool found = false;
    wt::table_scan(gs, table, prefix, [&](std::string_view key, std::string_view /*val*/) {
        if (key.size() >= prefix.size()) {
            found = true;
            return false;
        }
        return true;
    });
    return !found;
}

// ==================== Index Scan ====================

void SyncGraphDataStore::scanIndexEquality(GraphSession& gs, const std::string& table, const PropertyValue& value,
                                           folly::FunctionRef<bool(uint64_t)> callback, bool ascending, bool unique) {
    auto prefix = IndexKeyCodec::encodeEqualityPrefix(value, ascending);
    wt::table_scan(gs, table, prefix, [&](std::string_view key, std::string_view val) {
        if (unique) {
            IndexKeyCodec::UniqueIndexValue decoded;
            if (!decodeUniqueIndexValueForScan(gs, val, decoded))
                return false;
            return callback(decoded.entity_id);
        }
        return callback(IndexKeyCodec::decodeEntityId(key));
    });
}

void SyncGraphDataStore::scanIndexEquality(GraphSession& gs, const std::string& table,
                                           const std::vector<PropertyValue>& values,
                                           folly::FunctionRef<bool(uint64_t)> callback,
                                           const IndexAccessorDirections& directions, bool unique) {
    auto prefix = IndexKeyCodec::encodeEqualityPrefix(values, directions);
    wt::table_scan(gs, table, prefix, [&](std::string_view key, std::string_view val) {
        if (unique) {
            IndexKeyCodec::UniqueIndexValue decoded;
            if (!decodeUniqueIndexValueForScan(gs, val, decoded))
                return false;
            return callback(decoded.entity_id);
        }
        return callback(IndexKeyCodec::decodeEntityId(key));
    });
}

void SyncGraphDataStore::scanIndexRange(GraphSession& gs, const std::string& table,
                                        const std::optional<PropertyValue>& start,
                                        const std::optional<PropertyValue>& end,
                                        folly::FunctionRef<bool(uint64_t)> callback, bool ascending, bool unique) {
    // 回调式 range 的语义：start 为排他下界、end 为排他上界（value-space）。
    const IndexAccessorDirections directions{ascending};
    const auto bounds = IndexKeyCodec::encodeRangeBounds({}, start, /*lower_inclusive=*/false, end,
                                                         /*upper_inclusive=*/false, directions,
                                                         /*entity_id_suffix=*/!unique);

    CursorHandle cursor = gs.acquire_scan_cursor(table);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "scanIndexRange: cannot open cursor on " + table);
        return;
    }
    const int ret = wt::scan_range(
        cursor.get(), bounds.start, /*exclusive_start=*/true, bounds.end,
        unique ? folly::FunctionRef<std::string_view(std::string_view)>([](std::string_view key) { return key; })
               : folly::FunctionRef<std::string_view(std::string_view)>(stripEntityIdSuffix),
        [&](std::string_view key, std::string_view value) {
            if (unique) {
                IndexKeyCodec::UniqueIndexValue decoded;
                if (!decodeUniqueIndexValueForScan(gs, value, decoded))
                    return false;
                return callback(decoded.entity_id);
            }
            return callback(IndexKeyCodec::decodeEntityId(key));
        });
    if (ret != 0)
        gs.fail_from_wt(ret, "scanIndexRange failed on " + table);
}

void SyncGraphDataStore::scanIndexRange(GraphSession& gs, const std::string& table,
                                        const std::optional<std::vector<PropertyValue>>& start,
                                        const std::optional<std::vector<PropertyValue>>& end,
                                        folly::FunctionRef<bool(uint64_t)> callback,
                                        const IndexAccessorDirections& directions, bool unique) {
    // 复合向量：最后一个是 range 分量，前面是等值前缀；start/end 均为排他。
    const std::vector<PropertyValue>* shape = start.has_value() ? &*start : (end.has_value() ? &*end : nullptr);
    std::vector<PropertyValue> eq_prefix;
    if (shape != nullptr && !shape->empty())
        eq_prefix.assign(shape->begin(), shape->end() - 1);
    std::optional<PropertyValue> lower;
    if (start.has_value() && !start->empty())
        lower = start->back();
    std::optional<PropertyValue> upper;
    if (end.has_value() && !end->empty())
        upper = end->back();
    const auto bounds = IndexKeyCodec::encodeRangeBounds(eq_prefix, lower, /*lower_inclusive=*/false, upper,
                                                         /*upper_inclusive=*/false, directions,
                                                         /*entity_id_suffix=*/!unique);

    CursorHandle cursor = gs.acquire_scan_cursor(table);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "scanIndexRange: cannot open cursor on " + table);
        return;
    }
    const int ret = wt::scan_range(
        cursor.get(), bounds.start, /*exclusive_start=*/true, bounds.end,
        unique ? folly::FunctionRef<std::string_view(std::string_view)>([](std::string_view key) { return key; })
               : folly::FunctionRef<std::string_view(std::string_view)>(stripEntityIdSuffix),
        [&](std::string_view key, std::string_view value) {
            if (unique) {
                IndexKeyCodec::UniqueIndexValue decoded;
                if (!decodeUniqueIndexValueForScan(gs, value, decoded))
                    return false;
                return callback(decoded.entity_id);
            }
            return callback(IndexKeyCodec::decodeEntityId(key));
        });
    if (ret != 0)
        gs.fail_from_wt(ret, "scanIndexRange failed on " + table);
}

void SyncGraphDataStore::scanIndexEqualityWithValue(GraphSession& gs, const std::string& table,
                                                    const PropertyValue& value,
                                                    folly::FunctionRef<bool(uint64_t, std::string_view)> callback,
                                                    bool ascending, bool unique) {
    auto prefix = IndexKeyCodec::encodeEqualityPrefix(value, ascending);
    wt::table_scan(gs, table, prefix, [&](std::string_view key, std::string_view val) {
        if (unique) {
            IndexKeyCodec::UniqueIndexValue decoded;
            if (!decodeUniqueIndexValueForScan(gs, val, decoded))
                return false;
            return callback(decoded.entity_id, decoded.payload);
        }
        return callback(IndexKeyCodec::decodeEntityId(key), val);
    });
}

void SyncGraphDataStore::scanIndexEqualityWithValue(GraphSession& gs, const std::string& table,
                                                    const std::vector<PropertyValue>& values,
                                                    folly::FunctionRef<bool(uint64_t, std::string_view)> callback,
                                                    const IndexAccessorDirections& directions, bool unique) {
    auto prefix = IndexKeyCodec::encodeEqualityPrefix(values, directions);
    wt::table_scan(gs, table, prefix, [&](std::string_view key, std::string_view val) {
        if (unique) {
            IndexKeyCodec::UniqueIndexValue decoded;
            if (!decodeUniqueIndexValueForScan(gs, val, decoded))
                return false;
            return callback(decoded.entity_id, decoded.payload);
        }
        return callback(IndexKeyCodec::decodeEntityId(key), val);
    });
}

void SyncGraphDataStore::scanIndexRangeWithValue(GraphSession& gs, const std::string& table,
                                                 const std::optional<PropertyValue>& start,
                                                 const std::optional<PropertyValue>& end,
                                                 folly::FunctionRef<bool(uint64_t, std::string_view)> callback,
                                                 bool ascending, bool unique) {
    const IndexAccessorDirections directions{ascending};
    const auto bounds = IndexKeyCodec::encodeRangeBounds({}, start, /*lower_inclusive=*/false, end,
                                                         /*upper_inclusive=*/false, directions,
                                                         /*entity_id_suffix=*/!unique);

    CursorHandle cursor = gs.acquire_scan_cursor(table);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "scanIndexRangeWithValue: cannot open cursor on " + table);
        return;
    }
    const int ret = wt::scan_range(
        cursor.get(), bounds.start, /*exclusive_start=*/true, bounds.end,
        unique ? folly::FunctionRef<std::string_view(std::string_view)>([](std::string_view key) { return key; })
               : folly::FunctionRef<std::string_view(std::string_view)>(stripEntityIdSuffix),
        [&](std::string_view key, std::string_view value) {
            if (unique) {
                IndexKeyCodec::UniqueIndexValue decoded;
                if (!decodeUniqueIndexValueForScan(gs, value, decoded))
                    return false;
                return callback(decoded.entity_id, decoded.payload);
            }
            return callback(IndexKeyCodec::decodeEntityId(key), value);
        });
    if (ret != 0)
        gs.fail_from_wt(ret, "scanIndexRangeWithValue failed on " + table);
}

void SyncGraphDataStore::scanIndexRangeWithValue(GraphSession& gs, const std::string& table,
                                                 const std::optional<std::vector<PropertyValue>>& start,
                                                 const std::optional<std::vector<PropertyValue>>& end,
                                                 folly::FunctionRef<bool(uint64_t, std::string_view)> callback,
                                                 const IndexAccessorDirections& directions, bool unique) {
    const std::vector<PropertyValue>* shape = start.has_value() ? &*start : (end.has_value() ? &*end : nullptr);
    std::vector<PropertyValue> eq_prefix;
    if (shape != nullptr && !shape->empty())
        eq_prefix.assign(shape->begin(), shape->end() - 1);
    std::optional<PropertyValue> lower;
    if (start.has_value() && !start->empty())
        lower = start->back();
    std::optional<PropertyValue> upper;
    if (end.has_value() && !end->empty())
        upper = end->back();
    const auto bounds = IndexKeyCodec::encodeRangeBounds(eq_prefix, lower, /*lower_inclusive=*/false, upper,
                                                         /*upper_inclusive=*/false, directions,
                                                         /*entity_id_suffix=*/!unique);

    CursorHandle cursor = gs.acquire_scan_cursor(table);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "scanIndexRangeWithValue: cannot open cursor on " + table);
        return;
    }
    const int ret = wt::scan_range(
        cursor.get(), bounds.start, /*exclusive_start=*/true, bounds.end,
        unique ? folly::FunctionRef<std::string_view(std::string_view)>([](std::string_view key) { return key; })
               : folly::FunctionRef<std::string_view(std::string_view)>(stripEntityIdSuffix),
        [&](std::string_view key, std::string_view value) {
            if (unique) {
                IndexKeyCodec::UniqueIndexValue decoded;
                if (!decodeUniqueIndexValueForScan(gs, value, decoded))
                    return false;
                return callback(decoded.entity_id, decoded.payload);
            }
            return callback(IndexKeyCodec::decodeEntityId(key), value);
        });
    if (ret != 0)
        gs.fail_from_wt(ret, "scanIndexRangeWithValue failed on " + table);
}

// ==================== Index Scan Cursor ====================

IndexScanCursorImpl::IndexScanCursorImpl(GraphSession& session, CursorHandle cursor, Spec spec)
    : session_(session), cursor_(std::move(cursor)), spec_(std::move(spec)) {
    if (!cursor_)
        return;
    position();
}

IndexScanCursorImpl::~IndexScanCursorImpl() = default;

void IndexScanCursorImpl::fail(int wt_error, const char* what) {
    valid_ = false;
    session_.fail_from_wt(wt_error, std::string("IndexScanCursor: ") + what);
}

void IndexScanCursorImpl::position() {
    auto* c = cursor_.get();
    int ret = 0;
    if (spec_.reverse) {
        if (!spec_.end_key.empty()) {
            setItem(c, spec_.end_key);
            int cmp = 0;
            ret = c->search_near(c, &cmp);
            if (ret == WT_NOTFOUND)
                return;
            if (ret != 0) {
                fail(ret, "search_near failed");
                return;
            }
            // Non-unique range bounds encode inclusive uppers with an 8×0xFF
            // entity-id suffix, so the valid key space is always key < end_key.
            // Unique bounds may include end_key itself.
            const bool move_prev = (spec_.unique_layout && spec_.end_inclusive) ? (cmp > 0) : (cmp >= 0);
            if (move_prev) {
                ret = c->prev(c);
                if (ret == WT_NOTFOUND)
                    return;
                if (ret != 0) {
                    fail(ret, "prev failed");
                    return;
                }
            }
            readCurrent();
            return;
        }
        // No upper bound: position at the last record. Reverse candidates are
        // created with an upper range bound; this slower path only keeps the
        // cursor contract valid if one is ever built without it.
        ret = c->reset(c);
        if (ret != 0) {
            fail(ret, "reset failed");
            return;
        }
        std::string last_key;
        bool have = false;
        while (true) {
            ret = c->next(c);
            if (ret == WT_NOTFOUND)
                break;
            if (ret != 0) {
                fail(ret, "next failed");
                return;
            }
            std::string key;
            if (getKeyChecked(c, key) != 0) {
                fail(EINVAL, "get_key failed");
                return;
            }
            last_key = std::move(key);
            have = true;
        }
        if (!have)
            return;
        setItem(c, last_key);
        int cmp = 0;
        ret = c->search_near(c, &cmp);
        if (ret == WT_NOTFOUND)
            return;
        if (ret != 0) {
            fail(ret, "search_near failed");
            return;
        }
        if (cmp > 0) {
            ret = c->prev(c);
        } else if (cmp < 0) {
            ret = c->next(c);
        }
        if (ret == WT_NOTFOUND)
            return;
        if (ret != 0) {
            fail(ret, "position at last key failed");
            return;
        }
        readCurrent();
        return;
    }
    if (!spec_.start_key.empty()) {
        setItem(c, spec_.start_key);
        int cmp = 0;
        ret = (recordWtSearchNear(), c->search_near(c, &cmp));
        if (ret == WT_NOTFOUND)
            return; // 没有命中
        if (ret != 0) {
            fail(ret, "search_near failed");
            return;
        }
        const bool advance = spec_.prefix_mode ? (cmp < 0) : (spec_.exclusive_start ? cmp <= 0 : cmp < 0);
        if (advance) {
            ret = c->next(c);
            if (ret == WT_NOTFOUND)
                return;
            if (ret != 0) {
                fail(ret, "next failed");
                return;
            }
        }
    } else {
        ret = c->reset(c);
        if (ret != 0) {
            fail(ret, "reset failed");
            return;
        }
        ret = c->next(c);
        if (ret == WT_NOTFOUND)
            return;
        if (ret != 0) {
            fail(ret, "next failed");
            return;
        }
    }
    readCurrent();
}

void IndexScanCursorImpl::readCurrent() {
    auto* c = cursor_.get();
    std::string key;
    int ret = getKeyChecked(c, key);
    if (ret != 0) {
        fail(ret, "get_key failed");
        return;
    }
    if (spec_.prefix_mode) {
        if (!key.starts_with(spec_.start_key))
            return; // 前缀结束（正常）
    }
    if (spec_.reverse && !spec_.start_key.empty()) {
        // Reverse traversal reaches the lower bound from the high end. For a
        // non-unique index, actual keys carry an 8B entity suffix, so even an
        // inclusive value bound is strictly below every key of that value.
        const bool below = spec_.unique_layout
                               ? (spec_.exclusive_start ? key <= spec_.start_key : key < spec_.start_key)
                               : (key <= spec_.start_key);
        if (below)
            return;
    }
    if (!spec_.unique_layout && !spec_.end_key.empty()) {
        const std::string_view sortable =
            key.size() >= 8 ? std::string_view(key).substr(0, key.size() - 8) : std::string_view(key);
        if (sortable >= spec_.end_key)
            return; // 上界结束（正常）
    }
    if (spec_.unique_layout && !spec_.end_key.empty()) {
        if (spec_.end_inclusive ? key > spec_.end_key : key >= spec_.end_key)
            return;
    }
    std::string value;
    ret = getValueChecked(c, value);
    if (ret != 0) {
        fail(ret, "get_value failed");
        return;
    }
    if (spec_.unique_layout) {
        auto decoded = IndexKeyCodec::decodeUniqueIndexValue(value);
        if (!decoded) {
            fail(EINVAL, "corrupt unique index value");
            return;
        }
        entity_id_ = decoded->entity_id;
        value_ = std::string(decoded->payload);
    } else {
        entity_id_ = IndexKeyCodec::decodeEntityId(key);
        value_ = std::move(value);
    }
    valid_ = true;
}

void IndexScanCursorImpl::next() {
    if (!valid_)
        return;
    valid_ = false;
    auto* c = cursor_.get();
    const int ret = spec_.reverse ? c->prev(c) : c->next(c);
    if (ret == WT_NOTFOUND)
        return;
    if (ret != 0) {
        fail(ret, "next failed");
        return;
    }
    readCurrent();
}

bool IndexScanCursorImpl::valid() const {
    return valid_;
}

uint64_t IndexScanCursorImpl::entityId() const {
    return entity_id_;
}

std::string_view IndexScanCursorImpl::value() const {
    return value_;
}

// ==================== Index Scan Cursor Factories ====================

std::unique_ptr<ISyncGraphDataStore::IIndexScanCursor>
SyncGraphDataStore::createIndexEqualityCursor(GraphSession& gs, const std::string& table, const PropertyValue& value,
                                              bool ascending, bool unique) {
    auto prefix = IndexKeyCodec::encodeEqualityPrefix(value, ascending);
    CursorHandle cursor = gs.acquire_scan_cursor(table);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "createIndexEqualityCursor: cannot open cursor on " + table);
        return nullptr;
    }
    return std::make_unique<IndexScanCursorImpl>(
        gs, std::move(cursor), IndexScanCursorImpl::Spec{prefix, {}, false, /*prefix_mode=*/true, false, unique});
}

std::unique_ptr<ISyncGraphDataStore::IIndexScanCursor>
SyncGraphDataStore::createIndexEqualityCursor(GraphSession& gs, const std::string& table,
                                              const std::vector<PropertyValue>& values,
                                              const IndexAccessorDirections& directions, bool unique) {
    auto prefix = IndexKeyCodec::encodeEqualityPrefix(values, directions);
    CursorHandle cursor = gs.acquire_scan_cursor(table);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "createIndexEqualityCursor: cannot open cursor on " + table);
        return nullptr;
    }
    return std::make_unique<IndexScanCursorImpl>(
        gs, std::move(cursor), IndexScanCursorImpl::Spec{prefix, {}, false, /*prefix_mode=*/true, false, unique});
}

std::unique_ptr<ISyncGraphDataStore::IIndexScanCursor>
SyncGraphDataStore::createIndexPrefixCursor(GraphSession& gs, const std::string& table, const std::string& prefix,
                                            bool unique) {
    CursorHandle cursor = gs.acquire_scan_cursor(table);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "createIndexPrefixCursor: cannot open cursor on " + table);
        return nullptr;
    }
    return std::make_unique<IndexScanCursorImpl>(
        gs, std::move(cursor), IndexScanCursorImpl::Spec{prefix, {}, false, /*prefix_mode=*/true, false, unique});
}

std::unique_ptr<ISyncGraphDataStore::IIndexScanCursor> SyncGraphDataStore::createIndexRangeCursor(
    GraphSession& gs, const std::string& table, const std::optional<PropertyValue>& start,
    const std::optional<PropertyValue>& end, bool start_inclusive, bool end_inclusive, bool ascending, bool unique) {
    const IndexAccessorDirections directions{ascending};
    const auto bounds = IndexKeyCodec::encodeRangeBounds({}, start, start_inclusive, end, end_inclusive, directions,
                                                         /*entity_id_suffix=*/!unique);

    CursorHandle cursor = gs.acquire_scan_cursor(table);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "createIndexRangeCursor: cannot open cursor on " + table);
        return nullptr;
    }
    return std::make_unique<IndexScanCursorImpl>(
        gs, std::move(cursor),
        IndexScanCursorImpl::Spec{bounds.start, bounds.end, bounds.start_exclusive, /*prefix_mode=*/false,
                                  unique && bounds.end_inclusive, unique});
}

std::unique_ptr<ISyncGraphDataStore::IIndexScanCursor> SyncGraphDataStore::createIndexRangeCursor(
    GraphSession& gs, const std::string& table, const std::optional<std::vector<PropertyValue>>& start,
    const std::optional<std::vector<PropertyValue>>& end, bool start_inclusive, bool end_inclusive,
    const IndexAccessorDirections& directions, bool unique, bool reverse) {
    // 复合向量：最后一个是 range 分量，前面是等值前缀（方向按 accessor 顺序）。
    const std::vector<PropertyValue>* shape = start.has_value() ? &*start : (end.has_value() ? &*end : nullptr);
    std::vector<PropertyValue> eq_prefix;
    if (shape != nullptr && !shape->empty())
        eq_prefix.assign(shape->begin(), shape->end() - 1);
    std::optional<PropertyValue> lower;
    if (start.has_value() && !start->empty())
        lower = start->back();
    std::optional<PropertyValue> upper;
    if (end.has_value() && !end->empty())
        upper = end->back();
    const auto bounds = IndexKeyCodec::encodeRangeBounds(eq_prefix, lower, start_inclusive, upper, end_inclusive,
                                                         directions, /*entity_id_suffix=*/!unique);

    CursorHandle cursor = gs.acquire_scan_cursor(table);
    if (!cursor) {
        const int error = cursor.error();
        gs.fail_from_wt(error, "createIndexRangeCursor: cannot open cursor on " + table);
        return nullptr;
    }
    return std::make_unique<IndexScanCursorImpl>(
        gs, std::move(cursor),
        IndexScanCursorImpl::Spec{bounds.start, bounds.end, bounds.start_exclusive, /*prefix_mode=*/false,
                                  unique && bounds.end_inclusive, unique, reverse});
}

} // namespace eugraph
