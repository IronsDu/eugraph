#include "query/evaluator/expression_evaluator.hpp"

#include <algorithm>
#include <vector>

namespace eugraph {
namespace compute {

void ExpressionEvaluator::evalListComprehension(const binder::BoundListComprehension& lc, const DataChunk& input,
                                                Column& result, size_t count) {
    auto list_eval = evaluateInternal(lc.list_expr, input);
    const size_t temp_mark = tempMark();

    const size_t total_cols = std::max(static_cast<size_t>(lc.loop_column_index) + 1, input.columns.size() + 1);

    // One reused 1-row chunk per evaluation depth. The old shape built a fresh
    // DataChunk and copied every input column for *each element*; only the loop
    // column changes between elements of the same outer row.
    auto& s = scratch();
    DataChunk& temp_chunk = s.single_row_chunk;
    if (temp_chunk.columns.size() < total_cols)
        temp_chunk.columns.resize(total_cols);
    temp_chunk.count = 1;
    temp_chunk.sel = SelectionVector::identity(1);

    for (size_t i = 0; i < count; ++i) {
        ListValue result_list;
        if (!list_eval.column || list_eval.column->isNull(i)) {
            result.setValue(i, Value(mk<ListValue>(std::move(result_list))));
            continue;
        }

        Value list_val = list_eval.column->getValue(i);
        if (!std::holds_alternative<ListValuePtr>(list_val)) {
            result.setValue(i, Value(mk<ListValue>(std::move(result_list))));
            continue;
        }

        const auto& lv = (*std::get<ListValuePtr>(list_val));
        result_list.elements.reserve(lv.elements.size());

        // `[x IN list | x]` is the identity comprehension. Avoid running the
        // projection evaluator per element/chunk; copy the source elements
        // (or the selected ones) directly.
        const auto* identity_proj = std::get_if<binder::BoundColumnRef>(&lc.projection);
        const bool identity_projection =
            identity_proj != nullptr && identity_proj->column_index == lc.loop_column_index;

        if (identity_projection && !lc.where_pred) {
            result_list.elements = lv.elements;
            result.setValue(i, Value(mk<ListValue>(std::move(result_list))));
            continue;
        }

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
        if (lv.elements.size() >= kBatchThreshold) {
            DataChunk batch;
            batch.columns.resize(total_cols);
            for (size_t c = 0; c < input.columns.size(); ++c)
                batch.columns[c].resetConstant(binder::BoundTypeKind::NULL_TYPE, input.columns[c].getValue(i));
            for (size_t c = input.columns.size(); c < total_cols; ++c)
                batch.columns[c].resetConstant(binder::BoundTypeKind::NULL_TYPE, Value{});

            std::vector<bool> mask;
            for (size_t base = 0; base < lv.elements.size(); base += kBatchSize) {
                const size_t n = std::min(kBatchSize, lv.elements.size() - base);
                auto& loop_col = batch.columns[lc.loop_column_index];
                const auto loop_kind = lc.loop_type.kind == binder::BoundTypeKind::NULL_TYPE
                                           ? binder::BoundTypeKind::ANY
                                           : lc.loop_type.kind;
                loop_col.resetFlat(loop_kind, n);
                for (size_t j = 0; j < n; ++j)
                    loop_col.setValue(j, lv.elements[base + j].value);

                batch.count = n;
                batch.sel = SelectionVector::identity(n);
                resetToTempMark(temp_mark);

                size_t selected = n;
                if (lc.where_pred) {
                    mask.clear();
                    evaluatePredicate(*lc.where_pred, batch, mask);
                    selected = 0;
                    for (size_t j = 0; j < n; ++j) {
                        if (mask[j])
                            ++selected;
                    }
                    if (selected == 0)
                        continue;
                }

                if (identity_projection) {
                    if (lc.where_pred) {
                        for (size_t j = 0; j < n; ++j) {
                            if (mask[j])
                                result_list.elements.push_back(lv.elements[base + j]);
                        }
                    } else {
                        for (size_t j = 0; j < n; ++j)
                            result_list.elements.push_back(lv.elements[base + j]);
                    }
                    continue;
                }

                resetToTempMark(temp_mark);
                const DataChunk* proj_input = &batch;
                DataChunk filtered;
                if (lc.where_pred && selected != n) {
                    filtered.columns.resize(total_cols);
                    for (size_t c = 0; c < total_cols; ++c) {
                        if (c == static_cast<size_t>(lc.loop_column_index)) {
                            filtered.columns[c].resetFlat(binder::BoundTypeKind::ANY, selected);
                            size_t out = 0;
                            for (size_t j = 0; j < n; ++j) {
                                if (mask[j])
                                    filtered.columns[c].setValue(out++, batch.columns[c].getValue(j));
                            }
                        } else {
                            filtered.columns[c].resetConstant(batch.columns[c].type, batch.columns[c].getValue(0));
                        }
                    }
                    filtered.count = selected;
                    filtered.sel = SelectionVector::identity(selected);
                    proj_input = &filtered;
                }

                auto proj_eval = evaluateInternal(lc.projection, *proj_input);
                const size_t out_n = proj_input->numRows();
                if (proj_eval.column) {
                    for (size_t j = 0; j < out_n; ++j)
                        result_list.elements.push_back(ValueStorage{proj_eval.column->getValue(j)});
                } else {
                    for (size_t j = 0; j < out_n; ++j)
                        result_list.elements.push_back(ValueStorage{Value{}});
                }
            }
            result.setValue(i, Value(mk<ListValue>(std::move(result_list))));
            continue;
        }

        for (const auto& elem_storage : lv.elements) {
            // Predicate/projection temporaries are dead after each element;
            // recycle them instead of growing the temp-column pool per element.
            resetToTempMark(temp_mark);
            Value elem_val = elem_storage.value;
            temp_chunk.columns[lc.loop_column_index].resetConstant(binder::BoundTypeKind::NULL_TYPE, elem_val);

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
                result_list.elements.push_back(ValueStorage{proj_eval.column->getValue(0)});
            } else {
                result_list.elements.push_back(ValueStorage{Value{}});
            }
        }

        result.setValue(i, Value(mk<ListValue>(std::move(result_list))));
    }
}

} // namespace compute
} // namespace eugraph
