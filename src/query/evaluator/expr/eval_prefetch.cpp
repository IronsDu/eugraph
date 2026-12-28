#include "query/evaluator/expression_evaluator.hpp"

#include "common/config/env_vars.hpp"
#include "common/types/query_error.hpp"

#include "common/types/constants.hpp"
#include "query/catalog/catalog.hpp"
#include "query/planner/bound_expression/bound_column_ref.hpp"
#include "query/planner/bound_expression/bound_dynamic_property_ref.hpp"
#include "query/planner/bound_expression/bound_expression_walk.hpp"
#include "query/planner/bound_expression/bound_function_call.hpp"
#include "query/planner/bound_expression/bound_property_ref.hpp"
#include "query/planner/bound_expression/bound_variable_ref.hpp"
#include "storage/data/i_async_graph_data_store.hpp"
#include "storage/meta/i_async_graph_meta_store.hpp"

#include <functional>
#include <string>
#include <unordered_set>

namespace eugraph {
namespace compute {

namespace {

/// True when the expression contains a property access whose target may be a
/// topology-form (bare) graph entity, i.e. something the prefetch pass must
/// enrich before synchronous evaluation.
bool needsPrefetchRec(const binder::BoundExpression& expr, bool& needs_dynamic) {
    if (auto* pr = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&expr)) {
        if (!*pr)
            return false;
        // A property ref's object is not visited by forEachSubExpr; recurse
        // explicitly so `startNode(r)[key]` style nesting is covered too.
        (void)needsPrefetchRec((*pr)->object, needs_dynamic);
        return true;
    }
    if (auto* dr = std::get_if<std::unique_ptr<binder::BoundDynamicPropertyRef>>(&expr)) {
        if (!*dr)
            return false;
        needs_dynamic = true;
        (void)needsPrefetchRec((*dr)->object, needs_dynamic);
        return true;
    }
    bool found = false;
    binder::forEachSubExpr(expr, [&](const binder::BoundExpression& child) {
        if (!found && needsPrefetchRec(child, needs_dynamic))
            found = true;
    });
    return found;
}

bool maySynthesizeRec(const binder::BoundExpression& expr) {
    if (auto* pr = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&expr)) {
        if (*pr)
            return maySynthesizeRec((*pr)->object);
        return false;
    }
    if (auto* dr = std::get_if<std::unique_ptr<binder::BoundDynamicPropertyRef>>(&expr)) {
        if (*dr)
            return maySynthesizeRec((*dr)->object);
        return false;
    }
    if (auto* fn = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&expr)) {
        if (*fn && (*fn)->func_def) {
            const auto& name = (*fn)->func_def->name;
            // startNode/endNode construct a fresh bare VertexValue from an
            // edge's endpoint id; that vertex need not appear in the chunk.
            if (name == "startNode" || name == "endNode")
                return true;
        }
    }
    bool found = false;
    binder::forEachSubExpr(expr, [&](const binder::BoundExpression& child) {
        if (!found && maySynthesizeRec(child))
            found = true;
    });
    return found;
}

bool directVariableRef(const binder::BoundExpression& expr, const std::string& variable) {
    if (const auto* cref = std::get_if<binder::BoundColumnRef>(&expr))
        return !variable.empty() && cref->name == variable;
    if (const auto* vref = std::get_if<binder::BoundVariableRef>(&expr))
        return !variable.empty() && vref->name == variable;
    return false;
}

/// True when `expr` reads a property of the loop variable. On a PathTopology
/// the vertex is topology-only, so the evaluator must prefetch the referenced
/// path column's vertex data before evaluating the quantifier.
bool expressionHasPropertyOnVariable(const binder::BoundExpression& expr, const std::string& variable) {
    auto visit = [&](auto&& self, const binder::BoundExpression& node) -> bool {
        return std::visit(
            [&](const auto& value) -> bool {
                using T = std::decay_t<decltype(value)>;
                if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundPropertyRef>>) {
                    if (!value)
                        return false;
                    if (directVariableRef(value->object, variable))
                        return true;
                    return self(self, value->object);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundDynamicPropertyRef>>) {
                    return value && self(self, value->object);
                } else if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundLabelCast>>) {
                    return value && self(self, value->object);
                } else {
                    bool found = false;
                    binder::forEachSubExpr(node, [&](const binder::BoundExpression& child) {
                        if (!found && self(self, child))
                            found = true;
                    });
                    return found;
                }
            },
            node);
    };
    return visit(visit, expr);
}

bool nodesPathColumn(const binder::BoundExpression& expr, uint32_t& column_index) {
    if (const auto* call = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&expr)) {
        if (!*call || !(*call)->func_def || (*call)->func_def->name != "nodes" || (*call)->args.size() != 1)
            return false;
        if (const auto* ref = std::get_if<binder::BoundColumnRef>(&(*call)->args.front())) {
            column_index = ref->column_index;
            return true;
        }
        return false;
    }
    if (const auto* slice = std::get_if<std::unique_ptr<binder::BoundSlice>>(&expr)) {
        if (slice && *slice)
            return nodesPathColumn((*slice)->list, column_index);
    }
    return false;
}

/// Collect the path-topology columns whose node properties a predicate/project
/// expression reads. Other path uses (length, size, identity) must not trigger
/// loading every path node's vertex data.
void collectPathPrefetchColumns(const binder::BoundExpression& expr, std::unordered_set<uint32_t>& out) {
    std::visit(
        [&](const auto& value) {
            using T = std::decay_t<decltype(value)>;
            if constexpr (std::is_same_v<T, std::unique_ptr<binder::BoundAllExpr>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundAnyExpr>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundNoneExpr>> ||
                          std::is_same_v<T, std::unique_ptr<binder::BoundSingleExpr>>) {
                if (!value)
                    return;
                uint32_t column = 0;
                if (value->where_pred && expressionHasPropertyOnVariable(*value->where_pred, value->variable) &&
                    nodesPathColumn(value->list_expr, column))
                    out.insert(column);
            }
        },
        expr);
    binder::forEachSubExpr(expr, [&](const binder::BoundExpression& child) { collectPathPrefetchColumns(child, out); });
}

std::string describePrefetchGap(const binder::BoundExpression& expr);

std::string objectLabel(const binder::BoundExpression& expr) {
    if (const auto* cref = std::get_if<binder::BoundColumnRef>(&expr))
        return cref->name + "#" + std::to_string(cref->slot_id) + "@" + std::to_string(cref->column_index);
    if (const auto* vref = std::get_if<binder::BoundVariableRef>(&expr))
        return vref->name;
    if (const auto* fn = std::get_if<std::unique_ptr<binder::BoundFunctionCall>>(&expr); fn && *fn) {
        const std::string name = (*fn)->func_def ? (*fn)->func_def->name : "?";
        std::string args;
        for (size_t i = 0; i < (*fn)->args.size(); ++i) {
            if (i)
                args += ",";
            args += objectLabel((*fn)->args[i]);
        }
        return name + "(" + args + ")";
    }
    return "?";
}

void collectPrefetchGap(const binder::BoundExpression& expr, std::string& out) {
    if (const auto* prop = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&expr); prop && *prop) {
        if (out.empty())
            out = objectLabel((*prop)->object) + "." + (*prop)->property_name;
        collectPrefetchGap((*prop)->object, out);
        return;
    }
    if (const auto* dyn = std::get_if<std::unique_ptr<binder::BoundDynamicPropertyRef>>(&expr); dyn && *dyn) {
        if (out.empty())
            out = objectLabel((*dyn)->object) + "[" + (*dyn)->property + "]";
        collectPrefetchGap((*dyn)->object, out);
        return;
    }
    binder::forEachSubExpr(expr, [&](const binder::BoundExpression& child) {
        if (out.empty())
            collectPrefetchGap(child, out);
    });
}

std::string describePrefetchGap(const binder::BoundExpression& expr) {
    std::string out;
    collectPrefetchGap(expr, out);
    return out.empty() ? "<unknown>" : out;
}

} // namespace

bool ExpressionEvaluator::expressionMaySynthesizeEntity(const binder::BoundExpression& expr) {
    return maySynthesizeRec(expr);
}

bool ExpressionEvaluator::expressionNeedsPrefetch(const binder::BoundExpression& expr) {
    bool needs_dynamic = false;
    return needsPrefetchRec(expr, needs_dynamic);
}

uint64_t ExpressionEvaluator::missingPrefetchCount() noexcept {
    return missing_prefetch_count_.load(std::memory_order_relaxed);
}

void ExpressionEvaluator::resetMissingPrefetchCount() noexcept {
    missing_prefetch_count_.store(0, std::memory_order_relaxed);
}

uint64_t ExpressionEvaluator::prefetchIoDispatches() noexcept {
    return prefetch_io_dispatches_.load(std::memory_order_relaxed);
}

uint64_t ExpressionEvaluator::prefetchVertexLoads() noexcept {
    return prefetch_vertex_loads_.load(std::memory_order_relaxed);
}

void ExpressionEvaluator::resetPrefetchIoCounters() noexcept {
    prefetch_io_dispatches_.store(0, std::memory_order_relaxed);
    prefetch_vertex_loads_.store(0, std::memory_order_relaxed);
}

const LabelDef* ExpressionEvaluator::findLabelDef(LabelId label_id) const {
    if (eval_ctx_.label_defs) {
        auto it = eval_ctx_.label_defs->find(label_id);
        if (it != eval_ctx_.label_defs->end())
            return &it->second;
    }
    if (eval_ctx_.catalog) {
        if (auto* def = eval_ctx_.catalog->lookupLabel(label_id))
            return def;
    }
    for (const auto& def : label_def_cache_) {
        if (def && def->id == label_id)
            return def.get();
    }
    return nullptr;
}

const EdgeLabelDef* ExpressionEvaluator::findEdgeLabelDef(EdgeLabelId label_id) const {
    if (eval_ctx_.edge_label_defs) {
        auto it = eval_ctx_.edge_label_defs->find(label_id);
        if (it != eval_ctx_.edge_label_defs->end())
            return &it->second;
    }
    if (eval_ctx_.catalog) {
        if (auto* def = eval_ctx_.catalog->lookupEdgeLabel(label_id))
            return def;
    }
    for (const auto& def : edge_label_def_cache_) {
        if (def && def->id == label_id)
            return def.get();
    }
    return nullptr;
}

folly::coro::Task<void> ExpressionEvaluator::ensureLabelDefs(const std::unordered_set<LabelId>& label_ids,
                                                             const std::unordered_set<EdgeLabelId>& edge_label_ids) {
    if (eval_ctx_.meta) {
        for (LabelId id : label_ids) {
            if (findLabelDef(id))
                continue;
            auto def = co_await eval_ctx_.meta->getLabelDefById(id);
            if (def)
                label_def_cache_.push_back(std::make_unique<LabelDef>(std::move(*def)));
        }
        for (EdgeLabelId id : edge_label_ids) {
            if (findEdgeLabelDef(id))
                continue;
            auto def = co_await eval_ctx_.meta->getEdgeLabelDefById(id);
            if (def)
                edge_label_def_cache_.push_back(std::make_unique<EdgeLabelDef>(std::move(*def)));
        }
    }
}

folly::coro::Task<void> ExpressionEvaluator::loadVertexDataAndDefs(const std::vector<VertexId>& ids) {
    if (ids.empty() || !eval_ctx_.store)
        co_return;
    std::vector<VertexId> missing;
    missing.reserve(ids.size());
    std::unordered_set<VertexId> seen;
    for (VertexId id : ids) {
        if (prefetched_vertex_data_.count(id) == 0 && seen.insert(id).second)
            missing.push_back(id);
    }
    if (missing.empty())
        co_return;
    prefetch_io_dispatches_.fetch_add(1, std::memory_order_relaxed);
    prefetch_vertex_loads_.fetch_add(missing.size(), std::memory_order_relaxed);
    auto batch = co_await eval_ctx_.store->batchGetVertexData(missing);
    prefetched_vertex_data_.reserve(prefetched_vertex_data_.size() + missing.size());
    for (size_t i = 0; i < missing.size(); ++i) {
        PrefetchedVertexData data;
        if (i < batch.size()) {
            data.labels = std::move(batch[i].labels);
            data.properties = std::move(batch[i].properties);
        }
        prefetched_vertex_data_.emplace(missing[i], std::move(data));
    }
}

folly::coro::Task<void> ExpressionEvaluator::prefetch(const std::vector<const binder::BoundExpression*>& exprs,
                                                      const DataChunk& input, std::string_view owner) {
    bool needs_dynamic = false;
    bool needed = false;
    for (const auto* expr : exprs) {
        if (expr && needsPrefetchRec(*expr, needs_dynamic)) {
            needed = true;
            // Keep walking: a later expression may need the dynamic path even
            // when this one only needs the static one.
        }
    }
    if (!needed || input.numRows() == 0)
        co_return;

    // The cache is additive for the evaluator's lifetime: operators reuse it
    // across rows (and Merge prefetches a synthesized chunk without losing the
    // input chunk's entries). Graph data is immutable within a statement's
    // read snapshot; write operators only read values they have not mutated.

    std::vector<VertexId> ids;
    std::unordered_set<VertexId> seen;
    std::unordered_set<LabelId> label_ids;
    std::unordered_set<EdgeLabelId> edge_label_ids;

    auto note_labels = [&label_ids, this](const VertexValue& vertex) {
        // Labels already present in the live schema snapshot need no extra
        // def load; only labels created mid-query (DDL) are collected.
        auto known = [this](LabelId id) {
            return eval_ctx_.label_defs && eval_ctx_.label_defs->find(id) != eval_ctx_.label_defs->end();
        };
        if (vertex.labels) {
            for (LabelId id : *vertex.labels)
                if (!known(id))
                    label_ids.insert(id);
        }
        for (const auto& [id, props] : vertex.properties) {
            (void)props;
            if (!known(id))
                label_ids.insert(id);
        }
    };

    // Walk every value in the chunk. Values are acyclic; lists, maps and paths
    // are traversed so `nodes(p)`, `[...]` and map literals are covered as well
    // as direct vertex columns.
    auto scan = [&](auto&& self, const Value& value) -> void {
        std::visit(
            [&](const auto& alt) {
                using T = std::decay_t<decltype(alt)>;
                if constexpr (std::is_same_v<T, VertexValuePtr>) {
                    if (!alt)
                        return;
                    note_labels(*alt);
                    if (alt->properties.empty() && seen.insert(alt->id).second)
                        ids.push_back(alt->id);
                } else if constexpr (std::is_same_v<T, EdgeValuePtr>) {
                    if (!alt)
                        return;
                    if (alt->properties.has_value())
                        edge_label_ids.insert(alt->label_id);
                } else if constexpr (std::is_same_v<T, ListValuePtr>) {
                    if (alt) {
                        for (const auto& elem : alt->elements)
                            self(self, elem.value);
                    }
                } else if constexpr (std::is_same_v<T, MapValuePtr>) {
                    if (alt) {
                        for (const auto& [key, storage] : alt->entries) {
                            (void)key;
                            self(self, storage.value);
                        }
                    }
                } else if constexpr (std::is_same_v<T, PathValuePtr>) {
                    if (alt) {
                        for (const auto& elem : alt->elements)
                            self(self, elem.value);
                    }
                } else if constexpr (std::is_same_v<T, PathTopologyPtr>) {
                    if (alt) {
                        for (VertexId vid : alt->vertex_ids)
                            if (seen.insert(vid).second)
                                ids.push_back(vid);
                    }
                }
            },
            value);
    };

    // Only the columns the expressions actually reference: the chunk also
    // carries entities the predicate never touches, and loading them turns the
    // prefetch into "read the whole row" (complex-14: the WHERE filter pulled
    // the anonymous Comment/Post vertices of every row, ~100k vertex fetches
    // per branch, purely to evaluate one endpoint comparison).
    std::unordered_set<uint32_t> referenced_columns;
    {
        std::function<void(const binder::BoundExpression&)> collect = [&](const binder::BoundExpression& expr) {
            if (auto* cref = std::get_if<binder::BoundColumnRef>(&expr))
                referenced_columns.insert(cref->column_index);
            binder::forEachSubExpr(expr, collect);
            if (auto* p = std::get_if<std::unique_ptr<binder::BoundPropertyRef>>(&expr)) {
                if (*p)
                    collect((*p)->object);
            } else if (auto* d = std::get_if<std::unique_ptr<binder::BoundDynamicPropertyRef>>(&expr)) {
                if (*d)
                    collect((*d)->object);
            } else if (auto* c = std::get_if<std::unique_ptr<binder::BoundLabelCast>>(&expr)) {
                if (*c)
                    collect((*c)->object);
            }
        };
        for (const auto* expr : exprs)
            if (expr)
                collect(*expr);
    }

    // A topology-form path carries only vertex ids. When a quantifier reads a
    // property of one of its node values, prefetch that path column's vertices
    // specifically; other path uses (length/size/identity) must not turn into
    // an every-node data load.
    std::unordered_set<uint32_t> path_prefetch_columns;
    for (const auto* expr : exprs)
        if (expr)
            collectPathPrefetchColumns(*expr, path_prefetch_columns);

    // Scalar columns cannot carry graph entities. Walking them through
    // Value/getValue copies every cell for nothing: complex-6's Filter scanned
    // 11 columns x 11.5K rows here and spent ~25 ms of self CPU. Visit graph
    // columns through their typed buffers and skip everything else.
    const size_t rows = input.numRows();
    for (size_t c = 0; c < input.numColumns(); ++c) {
        if (!referenced_columns.empty() && referenced_columns.count(static_cast<uint32_t>(c)) == 0)
            continue;
        const Column& col = input.columns[c];
        switch (col.type) {
        case binder::BoundTypeKind::BOOL:
        case binder::BoundTypeKind::INT64:
        case binder::BoundTypeKind::DOUBLE:
        case binder::BoundTypeKind::STRING:
        case binder::BoundTypeKind::DATETIME:
        case binder::BoundTypeKind::TIME:
        case binder::BoundTypeKind::DURATION:
        case binder::BoundTypeKind::NULL_TYPE:
        case binder::BoundTypeKind::VERTEX_REF:
            // A property reference may target a topology-stage VertexRef
            // (e.g. VarLenExpand's inline edge filter `{score: a.name}`).
            // Prefetch those ids too when an expression actually needs graph
            // data; otherwise the evaluator sees a bare ref and returns null.
            if (needed) {
                for (size_t r = 0; r < rows; ++r) {
                    Value v = col.getValue(r);
                    if (std::holds_alternative<VertexRef>(v)) {
                        VertexId id = std::get<VertexRef>(v).id;
                        if (seen.insert(id).second)
                            ids.push_back(id);
                    }
                }
            }
            continue;
        case binder::BoundTypeKind::PATH_TOPOLOGY: {
            if (path_prefetch_columns.count(static_cast<uint32_t>(c)) == 0)
                continue;
            if (col.form == VectorForm::FLAT && col.buffer) {
                const bool is_nullable = col.buffer->validity.size() > 0;
                for (size_t r = 0; r < rows; ++r) {
                    const auto& path = col.buffer->path_topology_data[r];
                    if (!path || (is_nullable && col.isNull(r)))
                        continue;
                    for (VertexId vid : path->vertex_ids)
                        if (seen.insert(vid).second)
                            ids.push_back(vid);
                }
            } else {
                for (size_t r = 0; r < rows; ++r) {
                    Value value = col.getValue(r);
                    scan(scan, value);
                }
            }
            continue;
        }
        case binder::BoundTypeKind::EDGE_KEY:
            continue;
        default:
            break;
        }

        if (col.form == VectorForm::FLAT && col.buffer) {
            const bool is_nullable = col.buffer->validity.size() > 0;
            switch (col.type) {
            case binder::BoundTypeKind::VERTEX:
                for (size_t r = 0; r < rows; ++r) {
                    const auto& vertex = col.buffer->vertex_data[r];
                    if (!vertex || (is_nullable && col.isNull(r)))
                        continue;
                    note_labels(*vertex);
                    if (!vertex->labels.has_value() && vertex->properties.empty() && seen.insert(vertex->id).second)
                        ids.push_back(vertex->id);
                }
                continue;
            case binder::BoundTypeKind::EDGE:
                for (size_t r = 0; r < rows; ++r) {
                    const auto& edge = col.buffer->edge_data[r];
                    if (!edge || (is_nullable && col.isNull(r)))
                        continue;
                    if (edge->properties.has_value())
                        edge_label_ids.insert(edge->label_id);
                }
                continue;
            case binder::BoundTypeKind::LIST:
                for (size_t r = 0; r < rows; ++r) {
                    const auto& list = col.buffer->list_data[r];
                    if (!list || (is_nullable && col.isNull(r)))
                        continue;
                    for (const auto& elem : list->elements)
                        scan(scan, elem.value);
                }
                continue;
            case binder::BoundTypeKind::MAP:
                for (size_t r = 0; r < rows; ++r) {
                    const auto& map = col.buffer->map_data[r];
                    if (!map || (is_nullable && col.isNull(r)))
                        continue;
                    for (const auto& [key, storage] : map->entries) {
                        (void)key;
                        scan(scan, storage.value);
                    }
                }
                continue;
            case binder::BoundTypeKind::PATH:
                for (size_t r = 0; r < rows; ++r) {
                    const auto& path = col.buffer->path_data[r];
                    if (!path || (is_nullable && col.isNull(r)))
                        continue;
                    for (const auto& elem : path->elements)
                        scan(scan, elem.value);
                }
                continue;
            default:
                break;
            }
        }

        // CONSTANT / DICTIONARY / ANY / nested cases: use the generic path.
        for (size_t r = 0; r < rows; ++r) {
            Value value = col.getValue(r);
            scan(scan, value);
        }
    }

    if (!ids.empty() && std::getenv(config::kEnvPrefetchEnforce) != nullptr)
        throw QueryException(QueryErrorKind::ExecutionFailed, "PrefetchCoverage: " + std::string(owner) +
                                                                  " still requires prefetch for bare vertices (" +
                                                                  describePrefetchGap(*exprs.front()) + ")");
    co_await loadVertexDataAndDefs(ids);
    for (VertexId id : ids) {
        auto it = prefetched_vertex_data_.find(id);
        if (it == prefetched_vertex_data_.end())
            continue;
        for (LabelId label_id : it->second.labels)
            label_ids.insert(label_id);
        for (const auto& [label_id, props] : it->second.properties) {
            (void)props;
            label_ids.insert(label_id);
        }
    }
    co_await ensureLabelDefs(label_ids, edge_label_ids);

    // Dry-pass fallback for values synthesized during evaluation (startNode /
    // endNode of an edge whose endpoints are not otherwise columns). Evaluate
    // once with recording enabled, batch-load what it needs, then let the real
    // evaluation run against the cache.
    for (const auto* expr : exprs) {
        if (!expr || !expressionMaySynthesizeEntity(*expr))
            continue;
        for (int pass = 0; pass < 3; ++pass) {
            prefetch_pending_ids_.clear();
            Column scratch = Column::flat(binder::getBoundExprType(*expr).kind, input.numRows());
            prefetching_ = true;
            try {
                evaluate(*expr, input, scratch);
            } catch (...) {
                prefetching_ = false;
                throw;
            }
            prefetching_ = false;
            if (prefetch_pending_ids_.empty())
                break;
            // Synthesized entities (startNode/endNode on a path/list element)
            // still use the scoped fallback until a dedicated PathElement /
            // synthesized-entity operator exists. The coverage gate enforces
            // every static bare-vertex path; this exception is documented and
            // counted, not silent.
            std::vector<VertexId> pending;
            pending.swap(prefetch_pending_ids_);
            co_await loadVertexDataAndDefs(pending);
            std::unordered_set<LabelId> extra_labels;
            for (VertexId id : pending) {
                auto it = prefetched_vertex_data_.find(id);
                if (it == prefetched_vertex_data_.end())
                    continue;
                for (LabelId label_id : it->second.labels)
                    extra_labels.insert(label_id);
                for (const auto& [label_id, props] : it->second.properties) {
                    (void)props;
                    extra_labels.insert(label_id);
                }
            }
            co_await ensureLabelDefs(extra_labels, {});
        }
    }

    // The __anon__ bypass is only interesting for dynamic property access.
    // Resolve it once per evaluator, asynchronously, so evaluation never has to.
    if (needs_dynamic && !anon_label_resolved_ && eval_ctx_.meta) {
        anon_label_resolved_ = true;
        auto def = co_await eval_ctx_.meta->getLabelDef(std::string(kAnonLabelName));
        if (def)
            anon_label_id_cached_ = def->id;
    }
}

} // namespace compute
} // namespace eugraph
