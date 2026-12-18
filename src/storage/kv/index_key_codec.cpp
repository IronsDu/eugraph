#include "storage/kv/index_key_codec.hpp"

#include <cmath>
#include <cstring>

namespace eugraph {

// Encoding scheme for sortable index keys (ASC components):
//   null:    1 byte  = 0x00
//   bool:    2 bytes = 0x01 + (0x00=false / 0x01=true)
//   int64:   9 bytes = 0x02 + sign-flipped big-endian
//   double:  9 bytes = 0x03 + IEEE sign-flipped big-endian
//   string: 1+N+2   = 0x04 + escaped bytes + 0x00 0x00
//
// String escaping is order-preserving and self-delimiting:
//   0x00 byte -> 0x00 0xFF
//   end       -> 0x00 0x00
// The terminator lets equality scans use an exact value prefix while prefix
// scans can deliberately stop before the terminator.
//
// DESC components invert every byte of the ASC component encoding (type tag,
// escaped bytes and terminator included). order-preserving encoding means byte
// order == value order, so the inverted byte order == reversed value order, and
// concatenating inverted components still yields a lexicographic key. The
// entity_id suffix stays ASC and only breaks ties between equal values.

namespace {

void flipBytes(std::string& bytes) {
    for (char& ch : bytes)
        ch = static_cast<char>(static_cast<unsigned char>(~static_cast<unsigned char>(ch)));
}

} // namespace

bool IndexKeyCodec::isAscending(const IndexAccessorDirections& directions, size_t column) {
    if (column >= directions.size())
        return true;
    return directions[column];
}

std::string IndexKeyCodec::encodeSortableValue(const PropertyValue& value) {
    return encodeSortableValue(value, true);
}

std::string IndexKeyCodec::encodeSortableValue(const PropertyValue& value, bool ascending) {
    std::string buf;
    buf.reserve(16);

    std::visit(
        [&buf](auto&& arg) {
            using T = std::decay_t<decltype(arg)>;
            if constexpr (std::is_same_v<T, std::monostate>) {
                buf.push_back(static_cast<char>(0x00));
            } else if constexpr (std::is_same_v<T, bool>) {
                buf.push_back(static_cast<char>(0x01));
                buf.push_back(static_cast<char>(arg ? 1 : 0));
            } else if constexpr (std::is_same_v<T, int64_t>) {
                buf.push_back(static_cast<char>(0x02));
                uint64_t flipped = static_cast<uint64_t>(arg) ^ 0x8000000000000000ULL;
                for (int i = 7; i >= 0; --i)
                    buf.push_back(static_cast<char>((flipped >> (i * 8)) & 0xFF));
            } else if constexpr (std::is_same_v<T, double>) {
                buf.push_back(static_cast<char>(0x03));
                uint64_t bits;
                std::memcpy(&bits, &arg, sizeof(double));
                if (bits & 0x8000000000000000ULL) {
                    bits = ~bits;
                } else {
                    bits ^= 0x8000000000000000ULL;
                }
                for (int i = 7; i >= 0; --i)
                    buf.push_back(static_cast<char>((bits >> (i * 8)) & 0xFF));
            } else if constexpr (std::is_same_v<T, std::string>) {
                buf.push_back(static_cast<char>(0x04));
                for (unsigned char ch : arg) {
                    if (ch == 0x00) {
                        buf.push_back(static_cast<char>(0x00));
                        buf.push_back(static_cast<char>(0xFF));
                    } else {
                        buf.push_back(static_cast<char>(ch));
                    }
                }
                buf.push_back(static_cast<char>(0x00));
                buf.push_back(static_cast<char>(0x00));
            } else {
                // array types not indexable
                buf.push_back(static_cast<char>(0xFE));
            }
        },
        value);

    if (!ascending)
        flipBytes(buf);
    return buf;
}

std::string IndexKeyCodec::encodeSortableValues(const std::vector<PropertyValue>& values) {
    return encodeSortableValues(values, {});
}

std::string IndexKeyCodec::encodeSortableValues(const std::vector<PropertyValue>& values,
                                                const IndexAccessorDirections& directions) {
    std::string buf;
    buf.reserve(values.size() * 16);
    for (size_t i = 0; i < values.size(); ++i)
        buf.append(encodeSortableValue(values[i], isAscending(directions, i)));
    return buf;
}

std::string IndexKeyCodec::encodeIndexKey(const PropertyValue& value, uint64_t entity_id) {
    return encodeIndexKey(value, entity_id, true);
}

std::string IndexKeyCodec::encodeIndexKey(const PropertyValue& value, uint64_t entity_id, bool ascending) {
    auto buf = encodeSortableValue(value, ascending);
    for (int i = 7; i >= 0; --i)
        buf.push_back(static_cast<char>((entity_id >> (i * 8)) & 0xFF));
    return buf;
}

uint64_t IndexKeyCodec::decodeEntityId(std::string_view key) {
    if (key.size() < 8)
        return 0;
    uint64_t id = 0;
    size_t off = key.size() - 8;
    for (int i = 0; i < 8; ++i)
        id = (id << 8) | static_cast<uint8_t>(key[off + i]);
    return id;
}

std::string IndexKeyCodec::encodeIndexKey(const std::vector<PropertyValue>& values, uint64_t entity_id) {
    return encodeIndexKey(values, entity_id, {});
}

std::string IndexKeyCodec::encodeIndexKey(const std::vector<PropertyValue>& values, uint64_t entity_id,
                                          const IndexAccessorDirections& directions) {
    auto buf = encodeSortableValues(values, directions);
    for (int i = 7; i >= 0; --i)
        buf.push_back(static_cast<char>((entity_id >> (i * 8)) & 0xFF));
    return buf;
}

std::string IndexKeyCodec::encodeUniqueIndexKey(const std::vector<PropertyValue>& values,
                                                const IndexAccessorDirections& directions) {
    return encodeSortableValues(values, directions);
}

std::string IndexKeyCodec::encodeUniqueIndexValue(uint64_t entity_id, std::string_view payload) {
    std::string value;
    value.reserve(8 + payload.size());
    for (int i = 7; i >= 0; --i)
        value.push_back(static_cast<char>((entity_id >> (i * 8)) & 0xFF));
    value.append(payload.data(), payload.size());
    return value;
}

std::optional<IndexKeyCodec::UniqueIndexValue> IndexKeyCodec::decodeUniqueIndexValue(std::string_view value) {
    if (value.size() < 8)
        return std::nullopt;
    uint64_t entity_id = 0;
    for (size_t i = 0; i < 8; ++i)
        entity_id = (entity_id << 8) | static_cast<uint8_t>(value[i]);
    return UniqueIndexValue{entity_id, value.substr(8)};
}

std::string IndexKeyCodec::encodeEqualityPrefix(const PropertyValue& value) {
    return encodeEqualityPrefix(value, true);
}

std::string IndexKeyCodec::encodeEqualityPrefix(const PropertyValue& value, bool ascending) {
    return encodeSortableValue(value, ascending);
}

std::string IndexKeyCodec::encodeEqualityPrefix(const std::vector<PropertyValue>& values) {
    return encodeEqualityPrefix(values, {});
}

std::string IndexKeyCodec::encodeEqualityPrefix(const std::vector<PropertyValue>& values,
                                                const IndexAccessorDirections& directions) {
    return encodeSortableValues(values, directions);
}

std::string IndexKeyCodec::encodePrefix(const PropertyValue& value) {
    return encodePrefix(value, true);
}

std::string IndexKeyCodec::encodePrefix(const PropertyValue& value, bool ascending) {
    if (!std::holds_alternative<std::string>(value))
        return encodeSortableValue(value, ascending);
    std::string buf;
    buf.reserve(16);
    buf.push_back(static_cast<char>(0x04));
    for (unsigned char ch : std::get<std::string>(value)) {
        if (ch == 0x00) {
            buf.push_back(static_cast<char>(0x00));
            buf.push_back(static_cast<char>(0xFF));
        } else {
            buf.push_back(static_cast<char>(ch));
        }
    }
    if (!ascending)
        flipBytes(buf);
    return buf;
}

std::string IndexKeyCodec::encodePrefix(const std::vector<PropertyValue>& values, size_t prefix_col) {
    return encodePrefix(values, prefix_col, {});
}

std::string IndexKeyCodec::encodePrefix(const std::vector<PropertyValue>& values, size_t prefix_col,
                                        const IndexAccessorDirections& directions) {
    if (prefix_col >= values.size())
        return {};
    std::string buf;
    for (size_t i = 0; i < prefix_col; ++i)
        buf.append(encodeSortableValue(values[i], isAscending(directions, i)));
    buf.append(encodePrefix(values[prefix_col], isAscending(directions, prefix_col)));
    return buf;
}

IndexKeyCodec::KeyRange
IndexKeyCodec::encodeRangeBounds(const std::vector<PropertyValue>& equality_prefix,
                                 const std::optional<PropertyValue>& lower, bool lower_inclusive,
                                 const std::optional<PropertyValue>& upper, bool upper_inclusive,
                                 const IndexAccessorDirections& directions, bool entity_id_suffix) {
    KeyRange out;
    const std::string prefix = encodeSortableValues(equality_prefix, directions);
    const bool ascending = isAscending(directions, equality_prefix.size());

    // 排他下界必须越过该值所有 entity_id：在 key 下界后补 8×0xFF（entity_id 后缀
    // always ASC），否则 search_near 会停在 "值前缀 + 最小 entity_id" 上。上界不需要
    // 后缀（游标按去掉 entity 后缀的前缀比较），包含上界才补 8×0xFF。
    if (ascending) {
        // value 序 = key 序：lower → key 下界，upper → key 上界。
        if (lower.has_value()) {
            out.start = prefix + encodeSortableValue(*lower, true);
            if (!lower_inclusive) {
                if (entity_id_suffix)
                    out.start.append(8, '\xFF');
                out.start_exclusive = true;
            }
        }
        if (upper.has_value()) {
            out.end = prefix + encodeSortableValue(*upper, true);
            if (upper_inclusive) {
                if (entity_id_suffix)
                    out.end.append(8, '\xFF');
                else
                    out.end_inclusive = true;
            }
        }
        return out;
    }

    // DESC 分量：value 序反转 ⇒ value 上界变 key 下界、value 下界变 key 上界。
    if (upper.has_value()) {
        out.start = prefix + encodeSortableValue(*upper, false);
        if (!upper_inclusive) {
            if (entity_id_suffix)
                out.start.append(8, '\xFF');
            out.start_exclusive = true;
        }
    }
    if (lower.has_value()) {
        out.end = prefix + encodeSortableValue(*lower, false);
        if (lower_inclusive) {
            if (entity_id_suffix)
                out.end.append(8, '\xFF');
            else
                out.end_inclusive = true;
        }
    }
    return out;
}

} // namespace eugraph
