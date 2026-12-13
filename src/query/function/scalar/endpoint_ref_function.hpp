#pragma once

#include "common/types/graph_types.hpp"
#include "query/dataset/data_chunk.hpp"
#include "query/dataset/row.hpp"
#include "query/function/function_def.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <vector>

namespace eugraph {
namespace function {
namespace scalar {

/// Pure structural endpoint access. Reads only the edge's stored src/dst id;
/// never touches storage, never constructs a property-bearing vertex.
///
/// `endpointRef(r, START/END)` returns an id-only VertexRef; `.id` on it is a
/// structural field and `.p` is expected to be materialised by a downstream
/// ProjectionExtract from the VertexRef column.
///
/// `endpointId(r, START/END)` returns the same id as INT64, for the common
/// `startNode(r).id` / `endNode(r).id` shape without a VertexRef column.

inline VertexId endpointIdOf(const Value& arg, bool start) {
    if (std::holds_alternative<EdgeKey>(arg)) {
        const auto& ek = std::get<EdgeKey>(arg);
        return start ? ek.src_id : ek.dst_id;
    }
    if (std::holds_alternative<EdgeValuePtr>(arg)) {
        const auto& ev = (*std::get<EdgeValuePtr>(arg));
        return start ? ev.src_id : ev.dst_id;
    }
    if (std::holds_alternative<std::monostate>(arg))
        return INVALID_VERTEX_ID;
    throw std::runtime_error("TypeError: InvalidArgumentValue idx=" + std::to_string(arg.index()));
}

inline std::optional<VertexId> endpointIdOrNull(const Value& arg, bool start) {
    if (std::holds_alternative<std::monostate>(arg))
        return std::nullopt;
    VertexId id = endpointIdOf(arg, start);
    if (id == INVALID_VERTEX_ID)
        return std::nullopt;
    return id;
}

template <bool Start>
void endpointRefBatchFn(const std::vector<const Column*>& args, Column& result, size_t count,
                        const EvalContext& /*ctx*/) {
    if (args.empty())
        return;
    const auto& arg_col = *args[0];
    for (size_t i = 0; i < count; ++i) {
        auto id = endpointIdOrNull(arg_col.getValue(i), Start);
        if (!id.has_value())
            result.setValue(i, Value{});
        else
            result.setVertexRef(i, VertexRef{*id});
    }
}

template <bool Start>
void endpointIdBatchFn(const std::vector<const Column*>& args, Column& result, size_t count,
                       const EvalContext& /*ctx*/) {
    if (args.empty())
        return;
    const auto& arg_col = *args[0];
    for (size_t i = 0; i < count; ++i) {
        auto id = endpointIdOrNull(arg_col.getValue(i), Start);
        if (!id.has_value())
            result.setValue(i, Value{});
        else
            result.setInt64(i, static_cast<int64_t>(*id));
    }
}

inline const FunctionDef* endpointRefDef(bool start) {
    static const FunctionDef start_def = [] {
        FunctionDef d;
        d.name = "endpointRefStart";
        d.arg_types = {binder::BoundType::Edge()};
        d.return_type = binder::BoundType::VertexRef();
        d.fn = endpointRefBatchFn<true>;
        return d;
    }();
    static const FunctionDef end_def = [] {
        FunctionDef d;
        d.name = "endpointRefEnd";
        d.arg_types = {binder::BoundType::Edge()};
        d.return_type = binder::BoundType::VertexRef();
        d.fn = endpointRefBatchFn<false>;
        return d;
    }();
    return start ? &start_def : &end_def;
}

inline const FunctionDef* endpointIdDef(bool start) {
    static const FunctionDef start_def = [] {
        FunctionDef d;
        d.name = "endpointIdStart";
        d.arg_types = {binder::BoundType::Edge()};
        d.return_type = binder::BoundType::Int64();
        d.fn = endpointIdBatchFn<true>;
        return d;
    }();
    static const FunctionDef end_def = [] {
        FunctionDef d;
        d.name = "endpointIdEnd";
        d.arg_types = {binder::BoundType::Edge()};
        d.return_type = binder::BoundType::Int64();
        d.fn = endpointIdBatchFn<false>;
        return d;
    }();
    return start ? &start_def : &end_def;
}

} // namespace scalar
} // namespace function
} // namespace eugraph
