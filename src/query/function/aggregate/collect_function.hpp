#pragma once

#include "query/dataset/data_chunk.hpp"
#include "query/dataset/memory_size.hpp"
#include "query/dataset/row.hpp"
#include "query/function/function_def.hpp"

namespace eugraph {
namespace function {
namespace aggregate {

/// Running state for collect aggregation.
///
/// The list is built in place: cells are appended straight into the final
/// ListValue instead of accumulating a parallel std::vector<Value> and copying
/// it again in finalize(). finalize() shares the payload (Value holds a
/// ListValuePtr); the aggregate operator never updates the state afterwards.
struct CollectState : AggStateBase {
    ListValuePtr list = mk<ListValue>();
    uint64_t payload_bytes_ = 0;

    /// Per openCypher TCK (Pattern2 [4], Aggregation8), collect() includes
    /// null values in the resulting list. The aggregate physical operator
    /// routes null inputs here only because collect's FunctionDef has
    /// keeps_nulls=true; the internal collect used by pattern/list
    /// comprehension is the case that observes them. DISTINCT collect filters
    /// nulls at the physical op.
    void add(const Column& col, size_t row) {
        auto& elements = list->elements;
        if (col.isNull(row)) {
            elements.push_back(ValueStorage{Value{}});
            return;
        }
        // Typed columns already hold the payload; write it into the variant
        // directly instead of building a Value and moving it through getValue().
        switch (col.type) {
        case binder::BoundTypeKind::INT64:
            elements.emplace_back();
            elements.back().value = col.getInt64(row);
            return;
        case binder::BoundTypeKind::DOUBLE:
            elements.emplace_back();
            elements.back().value = col.getDouble(row);
            return;
        case binder::BoundTypeKind::BOOL:
            elements.emplace_back();
            elements.back().value = col.getBool(row);
            return;
        default:
        {
            Value value = col.getValue(row);
            payload_bytes_ += compute::estimateValuePayloadBytes(value, 4);
            elements.push_back(ValueStorage{std::move(value)});
            return;
        }
        }
    }

    /// Whole-chunk append used by the operator's batch path (global,
    /// non-DISTINCT aggregation). `rows` has already been filtered by the
    /// operator's null policy, so a selected row never needs another null check.
    void addBatch(const Column& col, const AggregateBatchRows& rows) {
        auto& elements = list->elements;
        const size_t n = rows.count;
        const bool flat_int64 = col.form == VectorForm::FLAT && col.type == binder::BoundTypeKind::INT64 && col.buffer;
        if (flat_int64 && (rows.indices != nullptr || allValidPrefix(*col.buffer, n))) {
            const int64_t* data = col.buffer->int64_data.data();
            for (size_t i = 0; i < n; ++i) {
                const size_t row = rows.indices != nullptr ? rows.indices[i] : i;
                elements.emplace_back();
                elements.back().value = data[row];
            }
            return;
        }
        for (size_t i = 0; i < n; ++i)
            add(col, rows.indices != nullptr ? rows.indices[i] : i);
    }

    Value finalize() const {
        return Value(list);
    }

    uint64_t memoryBytes() const {
        return sizeof(ListValue) + list->elements.capacity() * sizeof(ValueStorage) + payload_bytes_;
    }

    void reset() {
        list = mk<ListValue>();
        payload_bytes_ = 0;
    }

private:
    static bool allValidPrefix(const ColumnBuffer& buffer, size_t n) {
        if (buffer.validity.empty())
            return true;
        const size_t full_bytes = n / 8;
        for (size_t i = 0; i < full_bytes; ++i) {
            if (buffer.validity[i] != 0xFF)
                return false;
        }
        const size_t remainder = n % 8;
        if (remainder != 0) {
            const uint8_t mask = static_cast<uint8_t>((1U << remainder) - 1U);
            if (full_bytes >= buffer.validity.size() || (buffer.validity[full_bytes] & mask) != mask)
                return false;
        }
        return true;
    }
};

} // namespace aggregate
} // namespace function
} // namespace eugraph
