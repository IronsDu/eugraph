#include "query/physical_plan/spill/runtime_value_codec.hpp"

#include "common/types/query_error.hpp"

#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

namespace eugraph {
namespace compute {

namespace {

[[noreturn]] void corruptRecord() {
    throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: corrupt runtime value record");
}

class Encoder {
public:
    void u8(uint8_t value) {
        bytes_.push_back(static_cast<char>(value));
    }
    void u32(uint32_t value) {
        append(&value, sizeof(value));
    }
    void u64(uint64_t value) {
        append(&value, sizeof(value));
    }
    void i64(int64_t value) {
        append(&value, sizeof(value));
    }
    void i32(int32_t value) {
        append(&value, sizeof(value));
    }
    void f64(double value) {
        append(&value, sizeof(value));
    }
    void str(std::string_view value) {
        if (value.size() > std::numeric_limits<uint32_t>::max())
            throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: spill value is too large");
        u32(static_cast<uint32_t>(value.size()));
        bytes_.append(value.data(), value.size());
    }
    void count(uint64_t value) {
        if (value > std::numeric_limits<uint32_t>::max())
            throw QueryException(QueryErrorKind::ExecutionFailed, "SpillIoError: spill container is too large");
        u32(static_cast<uint32_t>(value));
    }
    std::string take() {
        return std::move(bytes_);
    }

private:
    void append(const void* data, size_t size) {
        bytes_.append(static_cast<const char*>(data), size);
    }

    std::string bytes_;
};

class Decoder {
public:
    explicit Decoder(std::string_view data) : data_(data) {}

    uint8_t u8() {
        return pod<uint8_t>();
    }
    uint32_t u32() {
        return pod<uint32_t>();
    }
    uint64_t u64() {
        return pod<uint64_t>();
    }
    int64_t i64() {
        return pod<int64_t>();
    }
    int32_t i32() {
        return pod<int32_t>();
    }
    double f64() {
        return pod<double>();
    }
    std::string str() {
        const uint32_t length = u32();
        if (length > remaining())
            corruptRecord();
        std::string result(data_.data() + pos_, length);
        pos_ += length;
        return result;
    }
    void checkCount(uint32_t count, size_t min_item_bytes = 1) {
        if (min_item_bytes != 0 && count > remaining() / min_item_bytes)
            corruptRecord();
    }
    size_t remaining() const {
        return data_.size() - pos_;
    }
    bool atEnd() const {
        return pos_ == data_.size();
    }

private:
    template <typename T> T pod() {
        if (sizeof(T) > remaining())
            corruptRecord();
        T value{};
        std::memcpy(&value, data_.data() + pos_, sizeof(T));
        pos_ += sizeof(T);
        return value;
    }

    std::string_view data_;
    size_t pos_ = 0;
};

void encodeTzName(Encoder& enc, const TzNamePtr& tz) {
    if (tz) {
        enc.u8(1);
        enc.str(*tz);
    } else {
        enc.u8(0);
    }
}

TzNamePtr decodeTzName(Decoder& dec) {
    if (dec.u8() == 0)
        return nullptr;
    return std::make_shared<const std::string>(dec.str());
}

void encodeDateTime(Encoder& enc, const DateTimeValue& value) {
    enc.i32(value.year);
    enc.i32(value.nanos);
    enc.i32(value.tz_offset_sec);
    enc.u8(static_cast<uint8_t>(value.month));
    enc.u8(static_cast<uint8_t>(value.day));
    enc.u8(static_cast<uint8_t>(value.hour));
    enc.u8(static_cast<uint8_t>(value.minute));
    enc.u8(static_cast<uint8_t>(value.second));
    enc.u8(static_cast<uint8_t>(value.kind));
    encodeTzName(enc, value.tz_name);
}

DateTimeValue decodeDateTime(Decoder& dec) {
    DateTimeValue value;
    value.year = dec.i32();
    value.nanos = dec.i32();
    value.tz_offset_sec = dec.i32();
    value.month = static_cast<int8_t>(dec.u8());
    value.day = static_cast<int8_t>(dec.u8());
    value.hour = static_cast<int8_t>(dec.u8());
    value.minute = static_cast<int8_t>(dec.u8());
    value.second = static_cast<int8_t>(dec.u8());
    value.kind = static_cast<DateTimeKind>(dec.u8());
    value.tz_name = decodeTzName(dec);
    return value;
}

void encodeTime(Encoder& enc, const TimeValue& value) {
    enc.i32(value.nanos);
    enc.i32(value.tz_offset_sec);
    enc.u8(static_cast<uint8_t>(value.hour));
    enc.u8(static_cast<uint8_t>(value.minute));
    enc.u8(static_cast<uint8_t>(value.second));
    enc.u8(static_cast<uint8_t>(value.kind));
    encodeTzName(enc, value.tz_name);
}

TimeValue decodeTime(Decoder& dec) {
    TimeValue value;
    value.nanos = dec.i32();
    value.tz_offset_sec = dec.i32();
    value.hour = static_cast<int8_t>(dec.u8());
    value.minute = static_cast<int8_t>(dec.u8());
    value.second = static_cast<int8_t>(dec.u8());
    value.kind = static_cast<TimeKind>(dec.u8());
    value.tz_name = decodeTzName(dec);
    return value;
}

void encodeDuration(Encoder& enc, const DurationValue& value) {
    enc.i64(value.months);
    enc.i64(value.days);
    enc.i64(value.seconds);
    enc.i64(value.nanos);
}

DurationValue decodeDuration(Decoder& dec) {
    DurationValue value;
    value.months = dec.i64();
    value.days = dec.i64();
    value.seconds = dec.i64();
    value.nanos = dec.i64();
    return value;
}

void encodeProperties(Encoder& enc, const Properties& properties) {
    enc.count(properties.size());
    for (const auto& property : properties) {
        if (!property) {
            enc.u8(0);
            continue;
        }
        enc.u8(1);
        const PropertyValue& property_value = *property;
        enc.u8(static_cast<uint8_t>(property_value.index()));
        std::visit(
            [&](const auto& value) {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, std::monostate>) {
                } else if constexpr (std::is_same_v<T, bool>) {
                    enc.u8(value ? 1 : 0);
                } else if constexpr (std::is_same_v<T, int64_t>) {
                    enc.i64(value);
                } else if constexpr (std::is_same_v<T, double>) {
                    enc.f64(value);
                } else if constexpr (std::is_same_v<T, std::string>) {
                    enc.str(value);
                } else if constexpr (std::is_same_v<T, std::vector<int64_t>>) {
                    enc.count(value.size());
                    for (const auto item : value)
                        enc.i64(item);
                } else if constexpr (std::is_same_v<T, std::vector<double>>) {
                    enc.count(value.size());
                    for (const auto item : value)
                        enc.f64(item);
                } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
                    enc.count(value.size());
                    for (const auto& item : value)
                        enc.str(item);
                } else if constexpr (std::is_same_v<T, std::vector<uint8_t>>) {
                    enc.count(value.size());
                    for (const auto item : value)
                        enc.u8(item);
                } else if constexpr (std::is_same_v<T, DateTimeValue>) {
                    encodeDateTime(enc, value);
                } else if constexpr (std::is_same_v<T, TimeValue>) {
                    encodeTime(enc, value);
                } else if constexpr (std::is_same_v<T, DurationValue>) {
                    encodeDuration(enc, value);
                } else if constexpr (std::is_same_v<T, std::vector<DateTimeValue>>) {
                    enc.count(value.size());
                    for (const auto& item : value)
                        encodeDateTime(enc, item);
                } else if constexpr (std::is_same_v<T, std::vector<TimeValue>>) {
                    enc.count(value.size());
                    for (const auto& item : value)
                        encodeTime(enc, item);
                } else if constexpr (std::is_same_v<T, std::vector<DurationValue>>) {
                    enc.count(value.size());
                    for (const auto& item : value)
                        encodeDuration(enc, item);
                }
            },
            property_value);
    }
}

Properties decodeProperties(Decoder& dec) {
    Properties properties;
    const uint32_t count = dec.u32();
    dec.checkCount(count, 1);
    properties.reserve(count);
    for (uint32_t i = 0; i < count; ++i) {
        if (dec.u8() == 0) {
            properties.push_back(std::nullopt);
            continue;
        }
        const uint8_t tag = dec.u8();
        PropertyValue value;
        switch (tag) {
        case 0:
            value = std::monostate{};
            break;
        case 1:
            value = dec.u8() != 0;
            break;
        case 2:
            value = dec.i64();
            break;
        case 3:
            value = dec.f64();
            break;
        case 4:
            value = dec.str();
            break;
        case 5: {
            std::vector<int64_t> items;
            const uint32_t n = dec.u32();
            dec.checkCount(n, sizeof(int64_t));
            items.reserve(n);
            for (uint32_t j = 0; j < n; ++j)
                items.push_back(dec.i64());
            value = std::move(items);
            break;
        }
        case 6: {
            std::vector<double> items;
            const uint32_t n = dec.u32();
            dec.checkCount(n, sizeof(double));
            items.reserve(n);
            for (uint32_t j = 0; j < n; ++j)
                items.push_back(dec.f64());
            value = std::move(items);
            break;
        }
        case 7: {
            std::vector<std::string> items;
            const uint32_t n = dec.u32();
            dec.checkCount(n, 1);
            items.reserve(n);
            for (uint32_t j = 0; j < n; ++j)
                items.push_back(dec.str());
            value = std::move(items);
            break;
        }
        case 8:
            value = decodeDateTime(dec);
            break;
        case 9:
            value = decodeTime(dec);
            break;
        case 10:
            value = decodeDuration(dec);
            break;
        case 11: {
            std::vector<DateTimeValue> items;
            const uint32_t n = dec.u32();
            dec.checkCount(n, 1);
            items.reserve(n);
            for (uint32_t j = 0; j < n; ++j)
                items.push_back(decodeDateTime(dec));
            value = std::move(items);
            break;
        }
        case 12: {
            std::vector<TimeValue> items;
            const uint32_t n = dec.u32();
            dec.checkCount(n, 1);
            items.reserve(n);
            for (uint32_t j = 0; j < n; ++j)
                items.push_back(decodeTime(dec));
            value = std::move(items);
            break;
        }
        case 13: {
            std::vector<DurationValue> items;
            const uint32_t n = dec.u32();
            dec.checkCount(n, 1);
            items.reserve(n);
            for (uint32_t j = 0; j < n; ++j)
                items.push_back(decodeDuration(dec));
            value = std::move(items);
            break;
        }
        case 14: {
            std::vector<uint8_t> items;
            const uint32_t n = dec.u32();
            dec.checkCount(n, 1);
            items.reserve(n);
            for (uint32_t j = 0; j < n; ++j)
                items.push_back(dec.u8());
            value = std::move(items);
            break;
        }
        default:
            corruptRecord();
        }
        properties.emplace_back(std::move(value));
    }
    return properties;
}

void encodeRuntimeValue(Encoder& enc, const Value& value);
Value decodeRuntimeValue(Decoder& dec);

void encodeVertex(Encoder& enc, const VertexValue& vertex) {
    enc.u64(vertex.id);
    enc.u8(vertex.labels.has_value() ? 1 : 0);
    if (vertex.labels) {
        enc.count(vertex.labels->size());
        for (const LabelId label : *vertex.labels)
            enc.u64(label);
    }
    enc.count(vertex.properties.size());
    for (const auto& [label, properties] : vertex.properties) {
        enc.u64(label);
        encodeProperties(enc, properties);
    }
    enc.u8(vertex.deleted ? 1 : 0);
}

VertexValue decodeVertex(Decoder& dec) {
    auto vertex = mk<VertexValue>();
    vertex->id = dec.u64();
    if (dec.u8() != 0) {
        LabelIdSet labels;
        const uint32_t count = dec.u32();
        dec.checkCount(count, sizeof(uint64_t));
        for (uint32_t i = 0; i < count; ++i)
            labels.insert(static_cast<LabelId>(dec.u64()));
        vertex->labels = std::move(labels);
    }
    const uint32_t property_count = dec.u32();
    dec.checkCount(property_count, 1);
    for (uint32_t i = 0; i < property_count; ++i) {
        const LabelId label = static_cast<LabelId>(dec.u64());
        vertex->properties.emplace(label, decodeProperties(dec));
    }
    vertex->deleted = dec.u8() != 0;
    return *vertex;
}

void encodeEdge(Encoder& enc, const EdgeValue& edge) {
    enc.u64(edge.id);
    enc.u64(edge.src_id);
    enc.u64(edge.dst_id);
    enc.u64(edge.label_id);
    if (edge.properties) {
        enc.u8(1);
        encodeProperties(enc, *edge.properties);
    } else {
        enc.u8(0);
    }
    enc.u8(edge.deleted ? 1 : 0);
}

EdgeValue decodeEdge(Decoder& dec) {
    auto edge = mk<EdgeValue>();
    edge->id = dec.u64();
    edge->src_id = dec.u64();
    edge->dst_id = dec.u64();
    edge->label_id = static_cast<EdgeLabelId>(dec.u64());
    if (dec.u8() != 0)
        edge->properties = decodeProperties(dec);
    edge->deleted = dec.u8() != 0;
    return *edge;
}

void encodePathTopology(Encoder& enc, const PathTopology& topology) {
    auto encode_u64_vector = [&](const auto& values) {
        enc.count(values.size());
        for (const auto value : values)
            enc.u64(static_cast<uint64_t>(value));
    };
    encode_u64_vector(topology.vertex_ids);
    encode_u64_vector(topology.edge_ids);
    encode_u64_vector(topology.edge_label_ids);
    encode_u64_vector(topology.edge_src_ids);
    encode_u64_vector(topology.edge_dst_ids);
}

PathTopology decodePathTopology(Decoder& dec) {
    PathTopology topology;
    auto decode_u64_vector = [&](auto& values) {
        const uint32_t count = dec.u32();
        dec.checkCount(count, sizeof(uint64_t));
        values.reserve(count);
        for (uint32_t i = 0; i < count; ++i)
            values.push_back(static_cast<typename std::decay_t<decltype(values)>::value_type>(dec.u64()));
    };
    decode_u64_vector(topology.vertex_ids);
    decode_u64_vector(topology.edge_ids);
    decode_u64_vector(topology.edge_label_ids);
    decode_u64_vector(topology.edge_src_ids);
    decode_u64_vector(topology.edge_dst_ids);
    return topology;
}

void encodeRuntimeValue(Encoder& enc, const Value& value) {
    std::visit(
        [&](const auto& item) {
            using T = std::decay_t<decltype(item)>;
            enc.u8(static_cast<uint8_t>(value.index()));
            if constexpr (std::is_same_v<T, std::monostate>) {
            } else if constexpr (std::is_same_v<T, bool>) {
                enc.u8(item ? 1 : 0);
            } else if constexpr (std::is_same_v<T, int64_t>) {
                enc.i64(item);
            } else if constexpr (std::is_same_v<T, double>) {
                enc.f64(item);
            } else if constexpr (std::is_same_v<T, std::string>) {
                enc.str(item);
            } else if constexpr (std::is_same_v<T, VertexRef>) {
                enc.u64(item.id);
            } else if constexpr (std::is_same_v<T, EdgeKey>) {
                enc.u64(item.id);
                enc.u64(item.src_id);
                enc.u64(item.dst_id);
                enc.u64(item.label_id);
            } else if constexpr (std::is_same_v<T, PathTopologyPtr>) {
                enc.u8(item ? 1 : 0);
                if (item)
                    encodePathTopology(enc, *item);
            } else if constexpr (std::is_same_v<T, VertexValuePtr>) {
                enc.u8(item ? 1 : 0);
                if (item)
                    encodeVertex(enc, *item);
            } else if constexpr (std::is_same_v<T, EdgeValuePtr>) {
                enc.u8(item ? 1 : 0);
                if (item)
                    encodeEdge(enc, *item);
            } else if constexpr (std::is_same_v<T, PathValuePtr>) {
                enc.u8(item ? 1 : 0);
                if (item) {
                    enc.count(item->elements.size());
                    for (const auto& element : item->elements)
                        encodeRuntimeValue(enc, element.value);
                }
            } else if constexpr (std::is_same_v<T, DateTimeValue>) {
                encodeDateTime(enc, item);
            } else if constexpr (std::is_same_v<T, TimeValue>) {
                encodeTime(enc, item);
            } else if constexpr (std::is_same_v<T, DurationValue>) {
                encodeDuration(enc, item);
            } else if constexpr (std::is_same_v<T, ListValuePtr>) {
                enc.u8(item ? 1 : 0);
                if (item) {
                    enc.count(item->elements.size());
                    for (const auto& element : item->elements)
                        encodeRuntimeValue(enc, element.value);
                }
            } else if constexpr (std::is_same_v<T, MapValuePtr>) {
                enc.u8(item ? 1 : 0);
                if (item) {
                    enc.count(item->entries.size());
                    for (const auto& [key, element] : item->entries) {
                        enc.str(key);
                        encodeRuntimeValue(enc, element.value);
                    }
                }
            } else if constexpr (std::is_same_v<T, BytesValuePtr>) {
                enc.u8(item ? 1 : 0);
                if (item) {
                    enc.count(item->data.size());
                    for (const auto byte : item->data)
                        enc.u8(byte);
                }
            }
        },
        value);
}

Value decodeRuntimeValue(Decoder& dec) {
    const uint8_t tag = dec.u8();
    switch (tag) {
    case 0:
        return Value{};
    case 1:
        return Value(dec.u8() != 0);
    case 2:
        return Value(dec.i64());
    case 3:
        return Value(dec.f64());
    case 4:
        return Value(dec.str());
    case 5:
        return Value(VertexRef{dec.u64()});
    case 6: {
        EdgeKey edge;
        edge.id = dec.u64();
        edge.src_id = dec.u64();
        edge.dst_id = dec.u64();
        edge.label_id = static_cast<EdgeLabelId>(dec.u64());
        return Value(edge);
    }
    case 7:
        if (dec.u8() == 0)
            return Value(PathTopologyPtr{});
        return Value(mk<PathTopology>(decodePathTopology(dec)));
    case 8:
        if (dec.u8() == 0)
            return Value(VertexValuePtr{});
        return Value(mk<VertexValue>(decodeVertex(dec)));
    case 9:
        if (dec.u8() == 0)
            return Value(EdgeValuePtr{});
        return Value(mk<EdgeValue>(decodeEdge(dec)));
    case 10:
        if (dec.u8() == 0)
            return Value(PathValuePtr{});
        {
            auto path = mk<PathValue>();
            const uint32_t count = dec.u32();
            dec.checkCount(count, 1);
            path->elements.reserve(count);
            for (uint32_t i = 0; i < count; ++i)
                path->elements.push_back(ValueStorage{decodeRuntimeValue(dec)});
            return Value(path);
        }
    case 11:
        return Value(decodeDateTime(dec));
    case 12:
        return Value(decodeTime(dec));
    case 13:
        return Value(decodeDuration(dec));
    case 14:
        if (dec.u8() == 0)
            return Value(ListValuePtr{});
        {
            auto list = mk<ListValue>();
            const uint32_t count = dec.u32();
            dec.checkCount(count, 1);
            list->elements.reserve(count);
            for (uint32_t i = 0; i < count; ++i)
                list->elements.push_back(ValueStorage{decodeRuntimeValue(dec)});
            return Value(list);
        }
    case 15:
        if (dec.u8() == 0)
            return Value(MapValuePtr{});
        {
            auto map = mk<MapValue>();
            const uint32_t count = dec.u32();
            dec.checkCount(count, 1);
            map->entries.reserve(count);
            for (uint32_t i = 0; i < count; ++i) {
                std::string key = dec.str();
                map->entries.emplace_back(std::move(key), ValueStorage{decodeRuntimeValue(dec)});
            }
            return Value(map);
        }
    case 16:
        if (dec.u8() == 0)
            return Value(BytesValuePtr{});
        {
            auto bytes = mk<BytesValue>();
            const uint32_t count = dec.u32();
            dec.checkCount(count, 1);
            bytes->data.reserve(count);
            for (uint32_t i = 0; i < count; ++i)
                bytes->data.push_back(dec.u8());
            return Value(bytes);
        }
    default:
        corruptRecord();
    }
}

} // namespace

std::string RuntimeValueCodec::encodeValue(const Value& value) {
    Encoder enc;
    encodeRuntimeValue(enc, value);
    return enc.take();
}

Value RuntimeValueCodec::decodeValue(std::string_view data) {
    Decoder dec(data);
    Value value = decodeRuntimeValue(dec);
    if (!dec.atEnd())
        corruptRecord();
    return value;
}

std::string RuntimeValueCodec::encodeRow(const Row& row) {
    Encoder enc;
    for (const auto& value : row)
        encodeRuntimeValue(enc, value);
    return enc.take();
}

Row RuntimeValueCodec::decodeRow(std::string_view data, size_t expected_cells) {
    Decoder dec(data);
    Row row;
    row.reserve(expected_cells);
    for (size_t i = 0; i < expected_cells; ++i)
        row.push_back(decodeRuntimeValue(dec));
    if (!dec.atEnd())
        corruptRecord();
    return row;
}

} // namespace compute
} // namespace eugraph
