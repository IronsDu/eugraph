#pragma once

#include "common/types/graph_types.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace eugraph {

/// 索引键编码：value-space ↔ key-space 映射。
///
///   * 每个分量按 accessor 方向编码：ASC 分量保持原有 order-preserving 编码，
///     DESC 分量把**整个分量编码**逐字节取反（含类型 tag、string escape/终止符）；
///   * 复合键按 accessor 顺序拼接；entity_id 后缀始终 ASC，只做同值 tie-breaker，
///     用户可见顺序只由显式 accessor 决定；
///   * 方向编码后索引表的**正向**字典序就是 accessor 顺序（混合方向），不需要
///     reverse cursor；range 只需把 value-space 的上下界映射到 key-space。
class IndexKeyCodec {
public:
    static std::string encodeSortableValue(const PropertyValue& value);
    static std::string encodeSortableValue(const PropertyValue& value, bool ascending);
    static std::string encodeSortableValues(const std::vector<PropertyValue>& values);
    static std::string encodeSortableValues(const std::vector<PropertyValue>& values,
                                            const IndexAccessorDirections& directions);
    static std::string encodeIndexKey(const PropertyValue& value, uint64_t entity_id);
    static std::string encodeIndexKey(const PropertyValue& value, uint64_t entity_id, bool ascending);
    static std::string encodeIndexKey(const std::vector<PropertyValue>& values, uint64_t entity_id);
    static std::string encodeIndexKey(const std::vector<PropertyValue>& values, uint64_t entity_id,
                                      const IndexAccessorDirections& directions);
    static uint64_t decodeEntityId(std::string_view key);
    /// 唯一索引的 key 只编码索引值（不含 entity_id），value = entity_id + payload。
    static std::string encodeUniqueIndexKey(const std::vector<PropertyValue>& values,
                                            const IndexAccessorDirections& directions = {});
    static std::string encodeUniqueIndexValue(uint64_t entity_id, std::string_view payload = {});
    struct UniqueIndexValue {
        uint64_t entity_id = 0;
        std::string_view payload;
    };
    static std::optional<UniqueIndexValue> decodeUniqueIndexValue(std::string_view value);
    static std::string encodeEqualityPrefix(const PropertyValue& value);
    static std::string encodeEqualityPrefix(const PropertyValue& value, bool ascending);
    static std::string encodeEqualityPrefix(const std::vector<PropertyValue>& values);
    static std::string encodeEqualityPrefix(const std::vector<PropertyValue>& values,
                                            const IndexAccessorDirections& directions);
    /// String-prefix encoding used by `STARTS WITH`: the encoded value has no
    /// string terminator, so it remains a proper prefix of longer strings.
    /// DESC 分量取反后仍是复合 key 的字节前缀（取反不改变长度与前缀关系）。
    static std::string encodePrefix(const PropertyValue& value);
    static std::string encodePrefix(const PropertyValue& value, bool ascending);
    /// Encode exact components before `prefix_col` and a raw prefix for that
    /// component. `prefix_col` must be < values.size().
    static std::string encodePrefix(const std::vector<PropertyValue>& values, size_t prefix_col);
    static std::string encodePrefix(const std::vector<PropertyValue>& values, size_t prefix_col,
                                    const IndexAccessorDirections& directions);

    /// key-space 边界（不含 entity_id 后缀）。`end` 为空 = 无上界；
    /// `start_exclusive=true` = 跳过所有 "start 分量 + entity_id" 的条目。
    struct KeyRange {
        std::string start;
        bool start_exclusive = false;
        std::string end;
        bool end_inclusive = false; ///< 仅无 entity_id 后缀的唯一索引使用
    };

    /// 把 value-space 的 [lower, upper] 映射为 key-space 边界，inclusive 语义在
    /// value-space 定义（DESC 分量交换上下界）。`equality_prefix` 是 range 分量前的
    /// 等值分量；range 分量方向取 `directions[equality_prefix.size()]`，缺省 ASC。
    ///
    /// 这是**唯一**的 value→key 边界映射点：optimizer/lowering 不得各自实现。
    static KeyRange encodeRangeBounds(const std::vector<PropertyValue>& equality_prefix,
                                      const std::optional<PropertyValue>& lower, bool lower_inclusive,
                                      const std::optional<PropertyValue>& upper, bool upper_inclusive,
                                      const IndexAccessorDirections& directions, bool entity_id_suffix = true);

    /// directions 为空或越界 ⇒ ASC（历史定义/唯一索引）。
    static bool isAscending(const IndexAccessorDirections& directions, size_t column);
};

} // namespace eugraph
