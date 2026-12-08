#include "query/evaluator/expression_evaluator.hpp"

#include <algorithm>
#include <utility>
#include <variant>
#include <vector>

namespace eugraph {
namespace compute {

namespace {

using BTK = binder::BoundTypeKind;

/// Fill rows [0, n) of a FLAT INT64 column from list elements [begin, begin+n).
///
/// Mirrors ColumnBuffer::setValueImpl's INT64 coercion exactly: int64 passes
/// through, double is truncated, NULL becomes NULL, and any other payload leaves
/// the cell at 0 (the value resetFlat() would have left behind). The buffer must
/// have been prepared by Column::resetFlatUninitialized, which only guarantees
/// capacity and all-valid validity; every row is written here.
void fillInt64LoopColumn(Column& col, const ListValue& list, size_t begin, size_t n) {
    ColumnBuffer& buf = *col.buffer;
    if (buf.int64_data.size() < n)
        buf.int64_data.resize(n, 0);
    const size_t validity_bytes = (n + 7) / 8;
    if (buf.validity.size() < validity_bytes)
        buf.validity.resize(validity_bytes, 0xFF);
    if (validity_bytes > 0)
        std::fill_n(buf.validity.begin(), validity_bytes, uint8_t{0xFF});

    for (size_t i = 0; i < n; ++i) {
        const Value& v = list.elements[begin + i].value;
        if (const auto* iv = std::get_if<int64_t>(&v)) {
            buf.int64_data[i] = *iv;
        } else if (const auto* dv = std::get_if<double>(&v)) {
            buf.int64_data[i] = static_cast<int64_t>(*dv);
        } else if (std::holds_alternative<std::monostate>(v)) {
            buf.int64_data[i] = 0;
            buf.setNull(i);
        } else {
            buf.int64_data[i] = 0;
        }
    }
}

/// Append `n` logical rows of `col` to a list element vector.
///
/// The typed FLAT paths write the variant payload directly instead of routing
/// through getValue() (which constructs a Value by value and dispatches on the
/// alternative); other forms/kinds keep the getValue() round-trip unchanged.
void appendColumnToElements(const Column& col, size_t n, std::vector<ValueStorage>& out) {
    if (col.form == VectorForm::FLAT && col.buffer) {
        switch (col.type) {
        case BTK::INT64:
            for (size_t i = 0; i < n; ++i) {
                if (col.isNull(i))
                    out.push_back(ValueStorage{Value{}});
                else
                    out.push_back(ValueStorage{Value(col.buffer->int64_data[i])});
            }
            return;
        case BTK::DOUBLE:
            for (size_t i = 0; i < n; ++i) {
                if (col.isNull(i))
                    out.push_back(ValueStorage{Value{}});
                else
                    out.push_back(ValueStorage{Value(col.buffer->double_data[i])});
            }
            return;
        case BTK::BOOL:
            for (size_t i = 0; i < n; ++i) {
                if (col.isNull(i))
                    out.push_back(ValueStorage{Value{}});
                else
                    out.push_back(ValueStorage{Value(col.buffer->bool_data[i] != 0)});
            }
            return;
        default:
            break;
        }
    }
    for (size_t i = 0; i < n; ++i)
        out.push_back(ValueStorage{col.getValue(i)});
}

} // namespace

void ExpressionEvaluator::evalListComprehension(const binder::BoundListComprehension& lc, const DataChunk& input,
                                                Column& result, size_t count) {
    auto list_eval = evaluateInternal(lc.list_expr, input);
    const size_t temp_mark = tempMark();
    EvalScratch& s = scratch();

    const size_t total_cols = std::max(static_cast<size_t>(lc.loop_column_index) + 1, input.columns.size() + 1);
    const auto loop_kind =
        lc.loop_type.kind == binder::BoundTypeKind::NULL_TYPE ? binder::BoundTypeKind::ANY : lc.loop_type.kind;
    const bool typed_int64_loop = loop_kind == binder::BoundTypeKind::INT64;

    // `[x IN list | x]` is the identity comprehension. Avoid running the
    // projection evaluator per element/chunk: without a filter the payload is
    // shared, with a filter the selected elements are copied directly.
    const auto* identity_proj = std::get_if<binder::BoundColumnRef>(&lc.projection);
    const bool identity_projection = identity_proj != nullptr && identity_proj->column_index == lc.loop_column_index;

    // One reused 1-row chunk per evaluation depth. The old shape built a fresh
    // DataChunk and copied every input column for *each element*; only the loop
    // column changes between elements of the same outer row.
    DataChunk& temp_chunk = s.single_row_chunk;
    if (temp_chunk.columns.size() < total_cols)
        temp_chunk.columns.resize(total_cols);
    temp_chunk.count = 1;
    temp_chunk.sel = SelectionVector::identity(1);

    for (size_t i = 0; i < count; ++i) {
        if (!list_eval.column || list_eval.column->isNull(i)) {
            result.setValue(i, Value(mk<ListValue>()));
            continue;
        }

        // Identity comprehension without a filter is observationally a copy of the
        // source list. Values are immutable once published, so share the payload
        // instead of materialising 1M ValueStorage copies. A later mutable borrow
        // (Column::borrowList()) checks use_count and declines shared payloads.
        if (identity_projection && !lc.where_pred) {
            Value list_val = list_eval.column->getValue(i);
            if (!std::holds_alternative<ListValuePtr>(list_val)) {
                result.setValue(i, Value(mk<ListValue>()));
                continue;
            }
            result.setValue(i, std::move(list_val));
            continue;
        }

        // borrowList() is the zero-copy read, but it trusts the column's declared
        // type. Operators that pass a value through (notably UNWIND's CONSTANT
        // pass-through columns) can hold a ListValue under a NULL_TYPE/ANY column,
        // so a declined borrow must fall back to the Value read rather than
        // treating the row as "not a list".
        Value owned_list;
        const ListValue* lv = list_eval.column->borrowList(i);
        if (!lv) {
            owned_list = list_eval.column->getValue(i);
            if (auto* ptr = std::get_if<ListValuePtr>(&owned_list))
                lv = ptr->get();
        }
        if (!lv) {
            result.setValue(i, Value(mk<ListValue>()));
            continue;
        }

        ListValue result_list;
        result_list.elements.reserve(lv->elements.size());

        // Input columns are constant for the whole outer row; set them once.
        for (size_t c = 0; c < input.columns.size(); ++c)
            temp_chunk.columns[c].resetConstant(binder::BoundTypeKind::NULL_TYPE, input.columns[c].getValue(i));
        for (size_t c = input.columns.size(); c < total_cols; ++c)
            temp_chunk.columns[c].resetConstant(binder::BoundTypeKind::NULL_TYPE, Value{});

        // For a large list, evaluate a chunk of elements at a time. The
        // per-element path below pays evaluator dispatch twice per element; a
        // batch amortises that over the whole chunk while preserving element
        // order and null/predicate semantics.
        constexpr size_t kBatchThreshold = 256;
        constexpr size_t kBatchSize = 1u << 16;
        if (lv->elements.size() >= kBatchThreshold) {
            DataChunk& batch = s.loop_chunk;
            if (batch.columns.size() < total_cols)
                batch.columns.resize(total_cols);
            for (size_t c = 0; c < input.columns.size(); ++c)
                batch.columns[c].resetConstant(binder::BoundTypeKind::NULL_TYPE, input.columns[c].getValue(i));
            for (size_t c = input.columns.size(); c < total_cols; ++c)
                batch.columns[c].resetConstant(binder::BoundTypeKind::NULL_TYPE, Value{});

            std::vector<bool>& mask = s.where_mask;
            SelectionVector& filter_sel = s.filter_sel;
            DataChunk& filtered = s.filtered_chunk;

            for (size_t base = 0; base < lv->elements.size(); base += kBatchSize) {
                const size_t n = std::min(kBatchSize, lv->elements.size() - base);

                // Drop the previous batch's DICTIONARY views before touching the
                // loop buffer: they hold a shared_ptr to it, and
                // resetFlatUninitialized() replaces a buffer that is not unique.
                if (!filtered.columns.empty())
                    filtered.columns.clear();

                Column& loop_col = batch.columns[lc.loop_column_index];
                if (typed_int64_loop) {
                    loop_col.resetFlatUninitialized(binder::BoundTypeKind::INT64, n);
                    fillInt64LoopColumn(loop_col, *lv, base, n);
                } else {
                    loop_col.resetFlat(loop_kind, n);
                    for (size_t j = 0; j < n; ++j)
                        loop_col.setValue(j, lv->elements[base + j].value);
                }

                batch.count = n;
                batch.sel = SelectionVector::identity(n);
                resetToTempMark(temp_mark);

                if (!lc.where_pred) {
                    if (identity_projection) {
                        result_list.elements.insert(result_list.elements.end(), lv->elements.begin() + base,
                                                    lv->elements.begin() + base + n);
                        continue;
                    }
                    auto proj_eval = evaluateInternal(lc.projection, batch);
                    if (proj_eval.column)
                        appendColumnToElements(*proj_eval.column, n, result_list.elements);
                    else
                        for (size_t j = 0; j < n; ++j)
                            result_list.elements.push_back(ValueStorage{Value{}});
                    continue;
                }

                mask.assign(n, false);
                evaluatePredicate(*lc.where_pred, batch, mask);

                if (identity_projection) {
                    for (size_t j = 0; j < n; ++j) {
                        if (mask[j])
                            result_list.elements.push_back(lv->elements[base + j]);
                    }
                    continue;
                }

                const DataChunk* proj_input = &batch;
                if (lc.where_pred) {
                    // Zero-copy filter: a DICTIONARY view over the batch loop
                    // column with one selection vector. This keeps the typed
                    // representation (an ANY copy used to force the projection
                    // back onto the Value-based fallback kernel) and avoids
                    // materialising a filtered DataChunk per batch.
                    filter_sel.indices.clear();
                    for (size_t j = 0; j < n; ++j) {
                        if (mask[j])
                            filter_sel.indices.push_back(static_cast<uint32_t>(j));
                    }
                    const size_t selected = filter_sel.indices.size();
                    if (selected == 0)
                        continue;
                    if (selected != n) {
                        filter_sel.count = selected;
                        filter_sel.is_identity = false;
                        filtered.columns.resize(total_cols);
                        for (size_t c = 0; c < total_cols; ++c) {
                            if (c == static_cast<size_t>(lc.loop_column_index))
                                filtered.columns[c] = Column::dict(batch.columns[c].buffer, std::move(filter_sel));
                            else
                                filtered.columns[c] = batch.columns[c];
                        }
                        filtered.count = selected;
                        filtered.sel = SelectionVector::identity(selected);
                        proj_input = &filtered;
                    }
                }

                resetToTempMark(temp_mark);
                auto proj_eval = evaluateInternal(lc.projection, *proj_input);
                const size_t out_n = proj_input->numRows();
                if (proj_eval.column) {
                    appendColumnToElements(*proj_eval.column, out_n, result_list.elements);
                } else {
                    for (size_t j = 0; j < out_n; ++j)
                        result_list.elements.push_back(ValueStorage{Value{}});
                }

                if (proj_input == &filtered) {
                    // Reclaim the selection vector (Column::dict took it by value)
                    // so the next batch reuses its capacity instead of allocating.
                    filter_sel = std::move(filtered.columns[lc.loop_column_index].dict_sel);
                }
            }
            result.setValue(i, Value(mk<ListValue>(std::move(result_list))));
            continue;
        }

        for (const auto& elem_storage : lv->elements) {
            // Predicate/projection temporaries are dead after each element;
            // recycle them instead of growing the temp-column pool per element.
            resetToTempMark(temp_mark);
            temp_chunk.columns[lc.loop_column_index].resetConstant(binder::BoundTypeKind::NULL_TYPE,
                                                                   elem_storage.value);

            bool elem_passes = true;
            if (lc.where_pred)
                elem_passes = evaluatePredicateOne(*lc.where_pred, temp_chunk).value_or(false);
            if (!elem_passes)
                continue;

            if (identity_projection) {
                result_list.elements.push_back(elem_storage);
                continue;
            }

            resetToTempMark(temp_mark);
            auto proj_eval = evaluateInternal(lc.projection, temp_chunk);
            if (proj_eval.column) {
                appendColumnToElements(*proj_eval.column, 1, result_list.elements);
            } else {
                result_list.elements.push_back(ValueStorage{Value{}});
            }
        }

        result.setValue(i, Value(mk<ListValue>(std::move(result_list))));
    }
}

} // namespace compute
} // namespace eugraph
