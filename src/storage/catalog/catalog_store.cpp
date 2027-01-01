#include "storage/catalog/catalog_store.hpp"

#include "common/types/constants.hpp"
#include "storage/wt_table_ops.hpp"

#include <spdlog/spdlog.h>

#include <chrono>
#include <cstring>

namespace eugraph {

namespace {

constexpr uint32_t byteSwap32(uint32_t value) noexcept {
    return ((value & 0x000000FFu) << 24) | ((value & 0x0000FF00u) << 8) | ((value & 0x00FF0000u) >> 8) |
           ((value & 0xFF000000u) >> 24);
}

constexpr uint64_t byteSwap64(uint64_t value) noexcept {
    return (static_cast<uint64_t>(byteSwap32(static_cast<uint32_t>(value))) << 32) |
           static_cast<uint64_t>(byteSwap32(static_cast<uint32_t>(value >> 32)));
}

} // namespace

CatalogStore::~CatalogStore() {
    close();
}

bool CatalogStore::open(const std::string& db_path) {
    if (!conn_.open(db_path))
        return false;
    WtSession session = conn_.make_session();
    return schema_ddl_.ensure_tables(session, {TABLE_METADATA});
}

void CatalogStore::close() {
    conn_.close();
}

std::optional<GraphEntry> CatalogStore::createGraph(const std::string& name) {
    WtSession session = conn_.make_session();
    if (!session)
        return std::nullopt;
    std::string key = std::string(kGraphPrefix) + name;
    auto existing = wt::table_get(session.get(), TABLE_METADATA, key);
    if (existing.has_value())
        return std::nullopt;

    uint32_t id = allocateNextId();
    if (id == UINT32_MAX)
        return std::nullopt;

    GraphEntry entry;
    entry.graph_id = id;
    entry.name = name;
    auto now = std::chrono::system_clock::now();
    entry.created_at = std::chrono::duration_cast<std::chrono::seconds>(now.time_since_epoch()).count();

    std::string value = encodeGraphEntry(entry);
    if (!wt::table_put(session.get(), TABLE_METADATA, key, value))
        return std::nullopt;

    return entry;
}

bool CatalogStore::dropGraph(const std::string& name) {
    WtSession session = conn_.make_session();
    if (!session)
        return false;
    std::string key = std::string(kGraphPrefix) + name;
    return wt::table_del(session.get(), TABLE_METADATA, key);
}

std::optional<GraphEntry> CatalogStore::getGraph(const std::string& name) {
    WtSession session = conn_.make_session();
    if (!session)
        return std::nullopt;
    std::string key = std::string(kGraphPrefix) + name;
    auto data = wt::table_get(session.get(), TABLE_METADATA, key);
    if (!data.has_value())
        return std::nullopt;
    return decodeGraphEntry(*data);
}

std::vector<GraphEntry> CatalogStore::listGraphs() {
    std::vector<GraphEntry> entries;
    WtSession session = conn_.make_session();
    if (!session)
        return entries;
    wt::table_scan(session.get(), TABLE_METADATA, kGraphPrefix, [&](std::string_view key, std::string_view value) {
        auto entry = decodeGraphEntry(value);
        entry.name = std::string(key.substr(kGraphPrefix.size()));
        entries.push_back(std::move(entry));
        return true;
    });
    return entries;
}

std::string CatalogStore::encodeGraphEntry(const GraphEntry& entry) {
    std::string buf;
    buf.resize(4 + 8);
    uint32_t id_be = byteSwap32(entry.graph_id);
    uint64_t ts_be = byteSwap64(entry.created_at);
    std::memcpy(buf.data(), &id_be, 4);
    std::memcpy(buf.data() + 4, &ts_be, 8);
    return buf;
}

GraphEntry CatalogStore::decodeGraphEntry(std::string_view data) {
    GraphEntry entry;
    uint32_t id_be;
    uint64_t ts_be;
    std::memcpy(&id_be, data.data(), 4);
    std::memcpy(&ts_be, data.data() + 4, 8);
    entry.graph_id = byteSwap32(id_be);
    entry.created_at = byteSwap64(ts_be);
    return entry;
}

uint32_t CatalogStore::allocateNextId() {
    WtSession session = conn_.make_session();
    if (!session)
        return UINT32_MAX;
    auto existing = wt::table_get(session.get(), TABLE_METADATA, std::string(kNextIdKey));
    uint32_t next_id = 0;
    if (existing.has_value() && existing->size() >= 4) {
        uint32_t val;
        std::memcpy(&val, existing->data(), 4);
        next_id = byteSwap32(val);
    }

    uint32_t new_id = next_id;
    uint32_t new_next = next_id + 1;
    uint32_t new_next_be = byteSwap32(new_next);
    std::string val_buf(reinterpret_cast<const char*>(&new_next_be), 4);
    if (!wt::table_put(session.get(), TABLE_METADATA, std::string(kNextIdKey), val_buf))
        return UINT32_MAX;

    return new_id;
}

} // namespace eugraph
