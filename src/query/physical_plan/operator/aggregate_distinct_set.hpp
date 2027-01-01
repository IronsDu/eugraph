#pragma once

#include "query/dataset/cell_access.hpp"
#include "query/dataset/data_chunk.hpp"
#include "query/dataset/memory_size.hpp"

#include <cstdint>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <variant>

namespace eugraph {
namespace compute {

/// DISTINCT key set for one aggregate argument.
///
/// The aggregate operator evaluates each argument into a typed Column whenever
/// the physical planner has resolved a concrete representation (scalars, and
/// entity arguments whose representation is known). Entity kinds preserve the
/// representation (`VertexRef` / `Vertex` / `EdgeKey` / `Edge`) for spill
/// rebuilds while deduplicating by VertexId / EdgeId. Kinds whose runtime
/// representation is not stable (lists, maps, temporals, ANY, unresolved
/// entities) keep the generic Value set, preserving the previous semantics.
///
/// The set is intentionally value-type: GroupState stores it inline and the
/// selected alternative is fixed when the group is created.
class AggregateDistinctSet {
public:
    enum class Kind : uint8_t {
        Generic,
        Int64,
        Double,
        Bool,
        String,
        VertexRef,
        Vertex,
        EdgeKey,
        Edge,
    };

    /// Map an aggregate argument's storage kind to the matching set kind.
    static Kind kindFor(binder::BoundTypeKind storage_kind) noexcept {
        switch (storage_kind) {
        case binder::BoundTypeKind::INT64:
            return Kind::Int64;
        case binder::BoundTypeKind::DOUBLE:
            return Kind::Double;
        case binder::BoundTypeKind::BOOL:
            return Kind::Bool;
        case binder::BoundTypeKind::STRING:
            return Kind::String;
        case binder::BoundTypeKind::VERTEX_REF:
            return Kind::VertexRef;
        case binder::BoundTypeKind::VERTEX:
            return Kind::Vertex;
        case binder::BoundTypeKind::EDGE_KEY:
            return Kind::EdgeKey;
        case binder::BoundTypeKind::EDGE:
            return Kind::Edge;
        default:
            return Kind::Generic;
        }
    }

    static const char* kindName(Kind kind) noexcept {
        switch (kind) {
        case Kind::Int64:
            return "Int64";
        case Kind::Double:
            return "Double";
        case Kind::Bool:
            return "Bool";
        case Kind::String:
            return "String";
        case Kind::VertexRef:
            return "VertexRef";
        case Kind::Vertex:
            return "Vertex";
        case Kind::EdgeKey:
            return "EdgeKey";
        case Kind::Edge:
            return "Edge";
        case Kind::Generic:
            return "Generic";
        }
        return "Generic";
    }

    explicit AggregateDistinctSet(Kind kind = Kind::Generic) {
        switch (kind) {
        case Kind::Int64:
            set_.emplace<IntSet>();
            break;
        case Kind::Double:
            set_.emplace<DoubleSet>();
            break;
        case Kind::Bool:
            set_.emplace<BoolSet>();
            break;
        case Kind::String:
            set_.emplace<StringSet>();
            break;
        case Kind::VertexRef:
            set_.emplace<VertexRefSet>();
            break;
        case Kind::Vertex:
            set_.emplace<VertexSet>();
            break;
        case Kind::EdgeKey:
            set_.emplace<EdgeKeySet>();
            break;
        case Kind::Edge:
            set_.emplace<EdgeSet>();
            break;
        case Kind::Generic:
            set_.emplace<GenericSet>();
            break;
        }
    }

    /// Insert the non-NULL key at `col[row]`. Returns false when it was already
    /// present. The caller filters NULLs before calling (DISTINCT always skips
    /// them), matching the previous Value-based path.
    bool insert(const Column& col, size_t row) {
        if (col.isNull(row))
            return false;
        if (auto* set = std::get_if<IntSet>(&set_)) {
            if (!set->insert(col.getInt64(row)).second)
                return false;
            bytes_ += sizeof(int64_t) + kEntryOverhead;
            return true;
        }
        if (auto* set = std::get_if<DoubleSet>(&set_)) {
            if (!set->insert(col.getDouble(row)).second)
                return false;
            bytes_ += sizeof(double) + kEntryOverhead;
            return true;
        }
        if (auto* set = std::get_if<BoolSet>(&set_)) {
            if (!set->insert(col.getBool(row) ? uint8_t{1} : uint8_t{0}).second)
                return false;
            bytes_ += sizeof(uint8_t) + kEntryOverhead;
            return true;
        }
        if (auto* set = std::get_if<StringSet>(&set_)) {
            const std::string_view value = columnStringView(col, row);
            if (set->find(value) != set->end())
                return false;
            set->emplace(std::string(value));
            bytes_ += sizeof(std::string) + value.size() + kEntryOverhead;
            return true;
        }
        if (auto* set = std::get_if<VertexRefSet>(&set_)) {
            if (!set->insert(columnVertexId(col, row)).second)
                return false;
            bytes_ += sizeof(VertexId) + kEntryOverhead;
            return true;
        }
        if (auto* set = std::get_if<VertexSet>(&set_)) {
            VertexValuePtr value = columnVertexValue(col, row);
            if (!value || !set->insert(value).second)
                return false;
            bytes_ += sizeof(VertexValuePtr) + estimateValuePayloadBytes(Value(value), 4) + kEntryOverhead;
            return true;
        }
        if (auto* set = std::get_if<EdgeKeySet>(&set_)) {
            if (!set->insert(columnEdgeKey(col, row)).second)
                return false;
            bytes_ += sizeof(EdgeKey) + kEntryOverhead;
            return true;
        }
        if (auto* set = std::get_if<EdgeSet>(&set_)) {
            EdgeValuePtr value = columnEdgeValue(col, row);
            if (!value || !set->insert(value).second)
                return false;
            bytes_ += sizeof(EdgeValuePtr) + estimateValuePayloadBytes(Value(value), 4) + kEntryOverhead;
            return true;
        }
        Value value = col.getValue(row);
        const uint64_t entry_bytes = sizeof(Value) + compute::estimateValuePayloadBytes(value, 4) + kEntryOverhead;
        if (!std::get<GenericSet>(set_).insert(std::move(value)).second)
            return false;
        bytes_ += entry_bytes;
        return true;
    }

    /// Insert the degenerate empty key. Only reachable for an aggregate with no
    /// arguments; keeps the previous "one empty key" behaviour.
    bool insertEmpty() {
        if (!std::get<GenericSet>(set_).insert(Value{}).second)
            return false;
        bytes_ += sizeof(Value) + kEntryOverhead;
        return true;
    }

    uint64_t memoryBytes() const noexcept {
        return bytes_;
    }

    /// Remove and return up to `limit` keys. Used when converting the inline
    /// set into a spillable distinct table in bounded batches.
    std::vector<Value> takeKeys(size_t limit) {
        std::vector<Value> values;
        values.reserve(limit);
        std::visit(
            [&](auto& set) {
                using Set = std::decay_t<decltype(set)>;
                auto it = set.begin();
                while (it != set.end() && values.size() < limit) {
                    if constexpr (std::is_same_v<Set, IntSet>) {
                        values.emplace_back(*it);
                    } else if constexpr (std::is_same_v<Set, DoubleSet>) {
                        values.emplace_back(*it);
                    } else if constexpr (std::is_same_v<Set, BoolSet>) {
                        values.emplace_back(*it != 0);
                    } else if constexpr (std::is_same_v<Set, StringSet>) {
                        values.emplace_back(*it);
                    } else if constexpr (std::is_same_v<Set, VertexRefSet>) {
                        values.emplace_back(VertexRef{*it});
                    } else if constexpr (std::is_same_v<Set, VertexSet>) {
                        values.emplace_back(*it);
                    } else if constexpr (std::is_same_v<Set, EdgeKeySet>) {
                        values.emplace_back(*it);
                    } else if constexpr (std::is_same_v<Set, EdgeSet>) {
                        values.emplace_back(*it);
                    } else {
                        values.push_back(std::move(*it));
                    }
                    it = set.erase(it);
                }
            },
            set_);
        return values;
    }

    /// Release all inline keys and the container's bucket storage.
    void clear() {
        std::visit(
            [](auto& set) {
                using Set = std::decay_t<decltype(set)>;
                set = Set{};
            },
            set_);
        bytes_ = 0;
    }

private:
    static constexpr uint64_t kEntryOverhead = 48;
    struct VertexValuePtrHash {
        size_t operator()(const VertexValuePtr& value) const noexcept {
            return value ? std::hash<VertexId>{}(value->id) : 0;
        }
    };
    struct VertexValuePtrEqual {
        bool operator()(const VertexValuePtr& lhs, const VertexValuePtr& rhs) const noexcept {
            if (!lhs || !rhs)
                return lhs == rhs;
            return lhs->id == rhs->id;
        }
    };
    struct EdgeValuePtrHash {
        size_t operator()(const EdgeValuePtr& value) const noexcept {
            return value ? std::hash<EdgeId>{}(value->id) : 0;
        }
    };
    struct EdgeValuePtrEqual {
        bool operator()(const EdgeValuePtr& lhs, const EdgeValuePtr& rhs) const noexcept {
            if (!lhs || !rhs)
                return lhs == rhs;
            return lhs->id == rhs->id;
        }
    };
    struct EdgeKeyIdHash {
        size_t operator()(const EdgeKey& key) const noexcept {
            return std::hash<EdgeId>{}(key.id);
        }
    };
    struct EdgeKeyIdEqual {
        bool operator()(const EdgeKey& lhs, const EdgeKey& rhs) const noexcept {
            return lhs.id == rhs.id;
        }
    };
    struct StringHash {
        using is_transparent = void;
        size_t operator()(std::string_view value) const noexcept {
            return std::hash<std::string_view>{}(value);
        }
    };

    /// Hash that keeps int64 and double keys in the same bucket when Cypher
    /// considers them equal (ValueContentEqual promotes int to double). The old
    /// ValueHash hashed the two alternatives differently, so a generic-DISTINCT
    /// key set could hold both 1 and 1.0 even though valueEquals() says they are
    /// equal. Hashing each numeric alternative through the same double hash
    /// restores the unordered_set contract; equality stays ValueContentEqual.
    struct NumericAwareValueHash {
        size_t operator()(const Value& value) const noexcept {
            if (const auto* i = std::get_if<int64_t>(&value))
                return std::hash<double>{}(static_cast<double>(*i));
            if (const auto* d = std::get_if<double>(&value))
                return std::hash<double>{}(*d);
            return ValueHash{}(value);
        }
    };

    using IntSet = std::unordered_set<int64_t>;
    using DoubleSet = std::unordered_set<double>;
    using BoolSet = std::unordered_set<uint8_t>;
    using StringSet = std::unordered_set<std::string, StringHash, std::equal_to<>>;
    using VertexRefSet = std::unordered_set<VertexId>;
    using VertexSet = std::unordered_set<VertexValuePtr, VertexValuePtrHash, VertexValuePtrEqual>;
    using EdgeKeySet = std::unordered_set<EdgeKey, EdgeKeyIdHash, EdgeKeyIdEqual>;
    using EdgeSet = std::unordered_set<EdgeValuePtr, EdgeValuePtrHash, EdgeValuePtrEqual>;
    using GenericSet = std::unordered_set<Value, NumericAwareValueHash, ValueContentEqual>;

    uint64_t bytes_ = 0;
    std::variant<IntSet, DoubleSet, BoolSet, StringSet, VertexRefSet, VertexSet, EdgeKeySet, EdgeSet, GenericSet> set_;
};

} // namespace compute
} // namespace eugraph
