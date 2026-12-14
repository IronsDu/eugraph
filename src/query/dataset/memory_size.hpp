#pragma once

#include "common/types/graph_types.hpp"
#include "query/dataset/data_chunk.hpp"
#include "query/dataset/row.hpp"
#include "query/dataset/row_identity.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace eugraph {
namespace compute {

/// Approximate logical memory of runtime values and operator-owned containers.
///
/// These helpers deliberately count container storage plus the heap payload
/// they own. They are conservative (a shared heavy payload may be counted once
/// per reference) and are used only for budget/spill decisions, never for
/// semantic behavior.
namespace memory_detail {

inline uint64_t add(uint64_t a, uint64_t b) noexcept {
    constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
    return a > kMax - b ? kMax : a + b;
}

inline uint64_t mul(uint64_t a, uint64_t b) noexcept {
    constexpr uint64_t kMax = std::numeric_limits<uint64_t>::max();
    if (a == 0 || b == 0)
        return 0;
    return a > kMax / b ? kMax : a * b;
}

inline uint64_t estimatePropertyValuePayload(const PropertyValue& value, int depth);
inline uint64_t estimatePropertiesBytes(const Properties& properties, int depth);
inline uint64_t estimateValuePayloadBytes(const Value& value, int depth);

inline uint64_t estimatePropertyValuePayload(const PropertyValue& value, int depth) {
    return std::visit(
        [&](const auto& item) -> uint64_t {
            using T = std::decay_t<decltype(item)>;
            if constexpr (std::is_same_v<T, std::string>) {
                return item.capacity();
            } else if constexpr (std::is_same_v<T, std::vector<int64_t>> ||
                                 std::is_same_v<T, std::vector<double>> ||
                                 std::is_same_v<T, std::vector<uint8_t>> ||
                                 std::is_same_v<T, std::vector<DateTimeValue>> ||
                                 std::is_same_v<T, std::vector<TimeValue>> ||
                                 std::is_same_v<T, std::vector<DurationValue>>) {
                return mul(item.capacity(), sizeof(typename T::value_type));
            } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
                uint64_t total = mul(item.capacity(), sizeof(std::string));
                for (const auto& element : item)
                    total = add(total, element.capacity());
                return total;
            } else {
                (void)depth;
                return 0;
            }
        },
        value);
}

inline uint64_t estimatePropertiesBytes(const Properties& properties, int depth) {
    uint64_t total = mul(properties.capacity(), sizeof(std::optional<PropertyValue>));
    for (const auto& property : properties) {
        if (property)
            total = add(total, estimatePropertyValuePayload(*property, depth));
    }
    return total;
}

inline uint64_t estimateValuePayloadBytes(const Value& value, int depth) {
    if (auto* text = std::get_if<std::string>(&value))
        return text->capacity();
    if (auto* topology = std::get_if<PathTopologyPtr>(&value)) {
        if (!*topology)
            return 0;
        uint64_t total = sizeof(PathTopology);
        total = add(total, mul((*topology)->vertex_ids.capacity(), sizeof(VertexId)));
        total = add(total, mul((*topology)->edge_ids.capacity(), sizeof(EdgeId)));
        total = add(total, mul((*topology)->edge_label_ids.capacity(), sizeof(EdgeLabelId)));
        total = add(total, mul((*topology)->edge_src_ids.capacity(), sizeof(VertexId)));
        total = add(total, mul((*topology)->edge_dst_ids.capacity(), sizeof(VertexId)));
        return total;
    }
    if (auto* vertex = std::get_if<VertexValuePtr>(&value)) {
        if (!*vertex)
            return 0;
        uint64_t total = sizeof(VertexValue);
        total = add(total, mul((*vertex)->properties.bucket_count(), sizeof(void*)));
        total = add(total, mul((*vertex)->properties.size(),
                               sizeof(std::pair<const LabelId, Properties>) + sizeof(void*)));
        for (const auto& [label, properties] : (*vertex)->properties)
            total = add(total, estimatePropertiesBytes(properties, depth));
        if ((*vertex)->labels)
            total = add(total, mul((*vertex)->labels->size(), sizeof(LabelId) + sizeof(void*)));
        return total;
    }
    if (auto* edge = std::get_if<EdgeValuePtr>(&value)) {
        if (!*edge)
            return 0;
        uint64_t total = sizeof(EdgeValue);
        if ((*edge)->properties)
            total = add(total, estimatePropertiesBytes(*(*edge)->properties, depth));
        return total;
    }
    if (auto* list = std::get_if<ListValuePtr>(&value)) {
        if (!*list)
            return 0;
        uint64_t total = sizeof(ListValue);
        total = add(total, mul((*list)->elements.capacity(), sizeof(ValueStorage)));
        if (depth > 0) {
            for (const auto& element : (*list)->elements)
                total = add(total, estimateValuePayloadBytes(element.value, depth - 1));
        }
        return total;
    }
    if (auto* path = std::get_if<PathValuePtr>(&value)) {
        if (!*path)
            return 0;
        uint64_t total = sizeof(PathValue);
        total = add(total, mul((*path)->elements.capacity(), sizeof(ValueStorage)));
        if (depth > 0) {
            for (const auto& element : (*path)->elements)
                total = add(total, estimateValuePayloadBytes(element.value, depth - 1));
        }
        return total;
    }
    if (auto* map = std::get_if<MapValuePtr>(&value)) {
        if (!*map)
            return 0;
        uint64_t total = sizeof(MapValue);
        total = add(total, mul((*map)->entries.capacity(), sizeof(std::pair<std::string, ValueStorage>)));
        if (depth > 0) {
            for (const auto& [key, element] : (*map)->entries) {
                total = add(total, key.capacity());
                total = add(total, estimateValuePayloadBytes(element.value, depth - 1));
            }
        }
        return total;
    }
    if (auto* bytes = std::get_if<BytesValuePtr>(&value)) {
        if (!*bytes)
            return 0;
        return add(sizeof(BytesValue), (*bytes)->data.capacity());
    }
    return 0;
}

inline uint64_t estimateColumnBufferBytes(const ColumnBuffer& buffer) {
    uint64_t total = sizeof(ColumnBuffer);
    total = add(total, buffer.validity.capacity());
    switch (buffer.type) {
    case binder::BoundTypeKind::BOOL:
        total = add(total, buffer.bool_data.capacity());
        break;
    case binder::BoundTypeKind::INT64:
        total = add(total, mul(buffer.int64_data.capacity(), sizeof(int64_t)));
        break;
    case binder::BoundTypeKind::DOUBLE:
        total = add(total, mul(buffer.double_data.capacity(), sizeof(double)));
        break;
    case binder::BoundTypeKind::STRING:
        total = add(total, mul(buffer.string_data.capacity(), sizeof(std::string)));
        for (const auto& value : buffer.string_data)
            total = add(total, value.capacity());
        break;
    case binder::BoundTypeKind::VERTEX_REF:
        total = add(total, mul(buffer.vertex_ref_data.capacity(), sizeof(VertexRef)));
        break;
    case binder::BoundTypeKind::EDGE_KEY:
        total = add(total, mul(buffer.edge_key_data.capacity(), sizeof(EdgeKey)));
        break;
    case binder::BoundTypeKind::PATH_TOPOLOGY:
        total = add(total, mul(buffer.path_topology_data.capacity(), sizeof(PathTopologyPtr)));
        break;
    case binder::BoundTypeKind::VERTEX:
        total = add(total, mul(buffer.vertex_data.capacity(), sizeof(VertexValuePtr)));
        break;
    case binder::BoundTypeKind::EDGE:
        total = add(total, mul(buffer.edge_data.capacity(), sizeof(EdgeValuePtr)));
        break;
    case binder::BoundTypeKind::PATH:
        total = add(total, mul(buffer.path_data.capacity(), sizeof(PathValuePtr)));
        break;
    case binder::BoundTypeKind::LIST:
        total = add(total, mul(buffer.list_data.capacity(), sizeof(ListValuePtr)));
        break;
    case binder::BoundTypeKind::MAP:
        total = add(total, mul(buffer.map_data.capacity(), sizeof(MapValuePtr)));
        break;
    case binder::BoundTypeKind::DATETIME:
    case binder::BoundTypeKind::TIME:
    case binder::BoundTypeKind::DURATION:
    case binder::BoundTypeKind::ANY:
    case binder::BoundTypeKind::NULL_TYPE:
        total = add(total, mul(buffer.any_data.capacity(), sizeof(Value)));
        for (const auto& value : buffer.any_data)
            total = add(total, estimateValuePayloadBytes(value, 3));
        break;
    }
    return total;
}

inline uint64_t estimateColumnBytes(const Column& column) {
    uint64_t total = sizeof(Column);
    if (column.form == VectorForm::CONSTANT) {
        total = add(total, estimateValuePayloadBytes(column.constant_value, 3));
        return total;
    }
    if (column.buffer)
        total = add(total, estimateColumnBufferBytes(*column.buffer));
    total = add(total, mul(column.dict_sel.indices.capacity(), sizeof(uint32_t)));
    return total;
}

inline uint64_t estimateDataChunkBytes(const DataChunk& chunk) {
    uint64_t total = sizeof(DataChunk);
    total = add(total, mul(chunk.columns.capacity(), sizeof(Column)));
    for (const auto& column : chunk.columns)
        total = add(total, estimateColumnBytes(column));
    total = add(total, mul(chunk.sel.indices.capacity(), sizeof(uint32_t)));
    return total;
}

} // namespace memory_detail

inline uint64_t estimateValuePayloadBytes(const Value& value, int depth = 6) {
    return memory_detail::estimateValuePayloadBytes(value, depth);
}

inline uint64_t estimatePropertyValueBytes(const PropertyValue& value, int depth = 2) {
    return memory_detail::add(sizeof(PropertyValue), memory_detail::estimatePropertyValuePayload(value, depth));
}

/// Storage owned by a vector<Value> (Row is an alias of that vector).
inline uint64_t estimateRowBytes(const Row& row) {
    uint64_t total = sizeof(Row);
    total = memory_detail::add(total, memory_detail::mul(row.capacity(), sizeof(Value)));
    for (const auto& value : row)
        total = memory_detail::add(total, memory_detail::estimateValuePayloadBytes(value, 4));
    return total;
}

inline uint64_t estimateDigestBytes(const RowDigest& digest) {
    uint64_t total = sizeof(RowDigest);
    total = memory_detail::add(total, memory_detail::mul(digest.cells.capacity(), sizeof(uint64_t)));
    total = memory_detail::add(total, digest.is_entity.capacity());
    return total;
}

inline uint64_t estimateDataChunkBytes(const DataChunk& chunk) {
    return memory_detail::estimateDataChunkBytes(chunk);
}

inline uint64_t estimateColumnsBytes(const std::vector<Column>& columns) {
    uint64_t total = sizeof(std::vector<Column>);
    total = memory_detail::add(total, memory_detail::mul(columns.capacity(), sizeof(Column)));
    for (const auto& column : columns)
        total = memory_detail::add(total, memory_detail::estimateColumnBytes(column));
    return total;
}

} // namespace compute
} // namespace eugraph
