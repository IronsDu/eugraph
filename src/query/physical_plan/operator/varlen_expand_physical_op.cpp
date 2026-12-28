#include "query/physical_plan/operator/varlen_expand_physical_op.hpp"

#include "common/config/env_vars.hpp"
#include "common/types/constants.hpp"
#include "query/dataset/row.hpp"
#include "query/evaluator/expression_evaluator.hpp"
#include "query/physical_plan/expression_compiler.hpp"
#include "query/physical_plan/operator/property_value_convert.hpp"
#include "storage/data/i_sync_graph_data_store.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdint>
#include <limits>

namespace eugraph {
namespace compute {

namespace {
VertexId vertexIdFromValue(const Value& val) {
    if (std::holds_alternative<VertexValuePtr>(val))
        return (*std::get<VertexValuePtr>(val)).id;
    if (std::holds_alternative<VertexRef>(val))
        return std::get<VertexRef>(val).id;
    if (std::holds_alternative<int64_t>(val))
        return static_cast<VertexId>(std::get<int64_t>(val));
    return INVALID_VERTEX_ID;
}

EdgeId edgeIdFromValue(const Value& val) {
    if (const auto* e = std::get_if<EdgeValuePtr>(&val))
        return (*e)->id;
    if (const auto* k = std::get_if<EdgeKey>(&val))
        return k->id;
    return INVALID_EDGE_ID;
}

std::vector<EdgeId> edgeIdsFromValue(const Value& val) {
    std::vector<EdgeId> ids;
    if (const auto* lv = std::get_if<ListValuePtr>(&val)) {
        for (const auto& item : (*lv)->elements) {
            const Value& ev = item.value;
            if (const auto* e = std::get_if<EdgeValuePtr>(&ev))
                ids.push_back((*e)->id);
            else if (const auto* k = std::get_if<EdgeKey>(&ev))
                ids.push_back(k->id);
        }
    }
    return ids;
}
} // anonymous namespace

VarLenExpandPhysicalOp::~VarLenExpandPhysicalOp() = default;

void VarLenExpandPhysicalOp::configureRootPrefetch() {
    if (!read_only_ || prune_unique_endpoints_ || anchored_output_ || dst_bound_ || edge_list_bound_ ||
        prev_edge_col_idx_ >= 0 || src_filter_index_id_ != 0 || dst_filter_index_id_ != 0 || path_node_predicate_ ||
        src_col_idx_ < 0)
        return;
    if (std::getenv(config::kEnvVleRootPrefetchOff) != nullptr)
        return;
    root_prefetch_batch_rows_ =
        config::envPositiveSize(config::kEnvVleRootPrefetchRows, config::kDefaultVleRootPrefetchRows);
    root_prefetch_enabled_ = root_prefetch_batch_rows_ != 0;
}

std::string VarLenExpandPhysicalOp::toString() const {
    std::string dir;
    switch (direction_) {
    case cypher::RelationshipDirection::LEFT_TO_RIGHT:
        dir = "OUT";
        break;
    case cypher::RelationshipDirection::RIGHT_TO_LEFT:
        dir = "IN";
        break;
    case cypher::RelationshipDirection::UNDIRECTED:
        dir = "ANY";
        break;
    }
    auto s = "VarLenExpand(src=" + src_var_ + ", dst=" + dst_var_ + ", hops=[" + std::to_string(min_hops_) + ".." +
             std::to_string(max_hops_) + "]";
    if (label_filters_ && !label_filters_->empty()) {
        s += ", labels=[";
        for (size_t i = 0; i < label_filters_->size(); ++i) {
            if (i > 0)
                s += ",";
            s += std::to_string((*label_filters_)[i]);
        }
        s += "]";
    }
    s += ", direction=" + dir;
    if (anchored_output_)
        s += ", anchor=dst";
    if (path_topology_only_)
        s += ", pathTopology=1";
    if (edge_list_unused_)
        s += ", edgeList=skipped";
    if (prune_unique_endpoints_)
        s += ", endpointPrune=1";
    if (path_node_predicate_)
        s += ", pathFilter=1";
    s += ")";
    return s;
}

std::string VarLenExpandPhysicalOp::profileDetails() const {
    std::string details = toString();
    if (root_prefetch_enabled_) {
        details += ", rootPrefetch=1";
        details += ", rootBatches=" + std::to_string(root_prefetch_batches_);
        details += ", rootSources=" + std::to_string(root_prefetch_sources_);
    }
    return details;
}

void VarLenExpandPhysicalOp::compileExpressions(const TupleSlotLayout& input_layout) {
    if (edge_prop_filter_exprs_.empty())
        return;
    ExpressionCompiler compiler(input_layout);
    for (auto& [label_id, filters] : edge_prop_filter_exprs_) {
        (void)label_id;
        for (auto& [prop_id, expr] : filters) {
            (void)prop_id;
            if (expr)
                compiler.compile(*expr);
        }
    }
}

folly::coro::AsyncGenerator<DataChunk> VarLenExpandPhysicalOp::executeChunk() {
    if (dst_label_missing_)
        co_return;
    auto child_gen = cancellable(child_->executeChunkTraced());

    auto dir = Direction::OUT;
    if (direction_ == cypher::RelationshipDirection::RIGHT_TO_LEFT) {
        dir = Direction::IN;
    } else if (direction_ == cypher::RelationshipDirection::UNDIRECTED) {
        dir = Direction::BOTH;
    }

    std::unordered_set<VertexId> src_allowed;
    std::unordered_set<VertexId> dst_allowed;
    auto directionsFor = [&](uint32_t index_id) {
        IndexAccessorDirections directions;
        if (index_id != 0 && schema_ != nullptr) {
            if (auto index = schema_->findIndexById(index_id))
                directions = indexAccessorDirections(*index);
        }
        return directions;
    };
    auto loadAllowed = [&](uint32_t index_id, const PropertyValue& value, const IndexAccessorDirections& directions,
                           std::unordered_set<VertexId>& out) -> folly::coro::Task<void> {
        if (index_id == 0)
            co_return;
        std::vector<PropertyValue> one{value};
        std::vector<VertexId> scan_batch;
        auto gen = cancellable(store_.scanVerticesByIndexId(index_id, one, scan_batch, directions));
        while (auto batch = co_await gen.next()) {
            for (VertexId vid : *batch)
                out.insert(vid);
        }
    };
    if (src_filter_index_id_ != 0)
        co_await loadAllowed(src_filter_index_id_, src_filter_value_, directionsFor(src_filter_index_id_), src_allowed);
    if (dst_filter_index_id_ != 0)
        co_await loadAllowed(dst_filter_index_id_, dst_filter_value_, directionsFor(dst_filter_index_id_), dst_allowed);

    std::vector<std::optional<EdgeLabelId>> scan_filters;
    if (!label_filters_.has_value()) {
        scan_filters.push_back(std::nullopt);
    } else {
        for (auto lid : *label_filters_) {
            scan_filters.push_back(lid);
        }
    }

    auto loadVertex = [&](VertexId vid) -> folly::coro::Task<VertexValue> {
        VertexValue vv;
        vv.id = vid;
        auto labels = co_await store_.getVertexLabels(vid);
        vv.labels = labels;
        for (auto lid : labels) {
            auto props = co_await store_.getVertexProperties(vid, lid);
            if (props)
                vv.properties[lid] = std::move(*props);
        }
        co_return vv;
    };

    auto loadEdge = [&](EdgeId eid, EdgeLabelId elid, VertexId src, VertexId dst) -> folly::coro::Task<EdgeValue> {
        EdgeValue ev;
        ev.id = eid;
        ev.src_id = src;
        ev.dst_id = dst;
        ev.label_id = elid;
        auto props = co_await store_.getEdgeProperties(elid, eid);
        if (props)
            ev.properties = std::move(*props);
        co_return ev;
    };

    // For UNDIRECTED, BOTH merges OUT/IN hits without per-edge direction.
    // Split into two scans so each edge's physical src/dst can be recovered.
    bool split_undirected = (dir == Direction::BOTH);

    // Wrapper carrying direction alongside each edge so path/edge
    // serialization can render the correct arrow direction.
    struct DirectedEdgeEntry {
        VertexId neighbor_id;
        EdgeId edge_id;
        EdgeLabelId edge_label_id;
        bool physical_out = true; // true: found via OUT adjacency
    };

    std::unordered_map<VertexId, std::vector<DirectedEdgeEntry>> adjacency_cache;
    std::unordered_map<VertexId, bool> dst_label_cache;
    // Endpoint-pruning only: cache that we already preloaded a node's
    // neighbour adjacency. The cache survives input chunks; the graph is
    // read-only during this traversal.
    std::unordered_set<VertexId> prune_preloaded_nodes;

    // Path-node predicate descriptor: evaluate the extracted WHERE expression
    // on each distinct visited vertex (cached for the whole query). The value
    // has its labels/properties loaded, so evaluation needs no lazy prefetch.
    std::unordered_map<VertexId, bool> path_node_filter_cache;
    DataChunk path_node_filter_chunk;
    std::unique_ptr<ExpressionEvaluator> path_node_filter_evaluator;
    if (path_node_predicate_) {
        path_node_filter_chunk.columns.resize(static_cast<size_t>(path_node_loop_column_) + 1);
        path_node_filter_chunk.columns[path_node_loop_column_] = Column::flat(binder::BoundTypeKind::VERTEX, 1);
        path_node_filter_chunk.count = 1;
        path_node_filter_chunk.sel = SelectionVector::identity(1);
        function::EvalContext filter_eval_ctx = eval_ctx_;
        filter_eval_ctx.store = nullptr;
        path_node_filter_evaluator = std::make_unique<ExpressionEvaluator>(filter_eval_ctx);
    }
    auto path_node_passes = [&](VertexId vid) -> folly::coro::Task<bool> {
        auto cached = path_node_filter_cache.find(vid);
        if (cached != path_node_filter_cache.end())
            co_return cached->second;
        VertexValue vertex = co_await loadVertex(vid);
        path_node_filter_chunk.columns[path_node_loop_column_].setValue(0, Value(mk<VertexValue>(std::move(vertex))));
        path_node_filter_evaluator->resetForChunk();
        std::vector<bool> passed;
        path_node_filter_evaluator->evaluatePredicate(*path_node_predicate_, path_node_filter_chunk, passed);
        const bool ok = !passed.empty() && passed[0];
        path_node_filter_cache.emplace(vid, ok);
        co_return ok;
    };

    auto scanDirected = [&](VertexId vid, Direction scan_dir) -> folly::coro::Task<std::vector<DirectedEdgeEntry>> {
        std::vector<DirectedEdgeEntry> out;
        bool phy_out = (scan_dir == Direction::OUT);
        std::vector<ISyncGraphDataStore::EdgeIndexEntry> scan_batch;
        for (const auto& label_filter : scan_filters) {
            auto edge_gen = cancellable(store_.scanEdges(vid, scan_dir, label_filter, scan_batch));
            while (auto edge_batch = co_await edge_gen.next()) {
                for (const auto& e : *edge_batch)
                    out.push_back({e.neighbor_id, e.edge_id, e.edge_label_id, phy_out});
            }
        }
        co_return out;
    };

    auto hasDstLabels = [&](VertexId vid) -> folly::coro::Task<bool> {
        if (dst_label_ids_.empty())
            co_return true;
        auto it = dst_label_cache.find(vid);
        if (it != dst_label_cache.end())
            co_return it->second;
        auto matches = co_await store_.matchVertexLabelsBatch({vid}, dst_label_ids_);
        const bool ok = !matches.empty() && matches.front() != 0;
        dst_label_cache.emplace(vid, ok);
        co_return ok;
    };

    // Cache-hit fast path. Awaiting a ready coroutine once per edge grows the
    // resume stack with the adjacency size (ASan: stack overflow on a 2k-edge
    // hub; the same pattern also costs a coroutine frame per edge on release).
    // The label cache is preloaded for each frontier by scanAll/preloadDstLabels,
    // so the hot loop normally never suspends here.
    auto cachedDstLabels = [&](VertexId vid) -> std::optional<bool> {
        if (dst_label_ids_.empty())
            return true;
        auto it = dst_label_cache.find(vid);
        if (it != dst_label_cache.end())
            return it->second;
        return std::nullopt;
    };

    // A VLE frontier can have thousands of neighbors. Checking labels one
    // neighbor at a time costs one storage dispatch per vertex (complex-12:
    // ~47k dispatches). Resolve the whole adjacency list in bounded batches
    // and let the existing per-vertex cache serve the DFS checks.
    auto preloadDstLabels = [&](const std::vector<VertexId>& vids) -> folly::coro::Task<void> {
        if (dst_label_ids_.empty() || vids.empty())
            co_return;
        constexpr size_t kLabelBatch = 1024;
        std::vector<VertexId> missing;
        std::unordered_set<VertexId> seen;
        missing.reserve(std::min(vids.size(), kLabelBatch));
        seen.reserve(vids.size());
        for (VertexId vid : vids) {
            if (dst_label_cache.find(vid) == dst_label_cache.end() && seen.insert(vid).second)
                missing.push_back(vid);
            if (missing.size() == kLabelBatch) {
                auto matches = co_await store_.matchVertexLabelsBatch(missing, dst_label_ids_);
                for (size_t i = 0; i < missing.size(); ++i)
                    dst_label_cache.emplace(missing[i], i < matches.size() && matches[i] != 0);
                missing.clear();
            }
        }
        if (!missing.empty()) {
            auto matches = co_await store_.matchVertexLabelsBatch(missing, dst_label_ids_);
            for (size_t i = 0; i < missing.size(); ++i)
                dst_label_cache.emplace(missing[i], i < matches.size() && matches[i] != 0);
        }
    };

    auto ensureAdjacency = [&](VertexId vid) -> folly::coro::Task<const std::vector<DirectedEdgeEntry>*> {
        auto cache_it = adjacency_cache.find(vid);
        if (cache_it != adjacency_cache.end())
            co_return &cache_it->second;
        std::vector<DirectedEdgeEntry> result;
        if (split_undirected) {
            auto out = co_await scanDirected(vid, Direction::OUT);
            auto in = co_await scanDirected(vid, Direction::IN);
            out.insert(out.end(), std::make_move_iterator(in.begin()), std::make_move_iterator(in.end()));
            result = std::move(out);
        } else {
            result = co_await scanDirected(vid, dir);
        }
        std::vector<VertexId> neighbors;
        neighbors.reserve(result.size());
        for (const auto& edge : result)
            neighbors.push_back(edge.neighbor_id);
        co_await preloadDstLabels(neighbors);
        auto [inserted_it, inserted] = adjacency_cache.emplace(vid, std::move(result));
        (void)inserted;
        co_return &inserted_it->second;
    };

    auto scanAll = [&](VertexId vid) -> folly::coro::Task<std::vector<DirectedEdgeEntry>> {
        const auto* edges = co_await ensureAdjacency(vid);
        co_return *edges;
    };

    // Warm adjacency_cache for not-yet-cached vertices with one scanEdgesBatch
    // per label. The per-source edge order matches scanEdges/ensureAdjacency.
    auto preloadVertices = [&](const std::vector<VertexId>& missing) -> folly::coro::Task<void> {
        if (missing.empty())
            co_return;
        for (VertexId vid : missing)
            adjacency_cache.emplace(vid, std::vector<DirectedEdgeEntry>{});
        auto scan_into_cache = [&](Direction scan_dir, bool phy_out) -> folly::coro::Task<void> {
            for (const auto& label_filter : scan_filters) {
                auto batch_gen = cancellable(store_.scanEdgesBatch(missing, scan_dir, label_filter));
                while (auto batch = co_await batch_gen.next()) {
                    for (const auto& be : *batch) {
                        auto it = adjacency_cache.find(be.src_id);
                        if (it != adjacency_cache.end())
                            it->second.push_back(
                                {be.entry.neighbor_id, be.entry.edge_id, be.entry.edge_label_id, phy_out});
                    }
                }
            }
        };
        if (split_undirected) {
            co_await scan_into_cache(Direction::OUT, true);
            co_await scan_into_cache(Direction::IN, false);
        } else {
            co_await scan_into_cache(dir, dir == Direction::OUT);
        }

        std::vector<VertexId> neighbors;
        for (VertexId vid : missing) {
            auto it = adjacency_cache.find(vid);
            if (it == adjacency_cache.end())
                continue;
            for (const auto& edge : it->second)
                neighbors.push_back(edge.neighbor_id);
        }
        co_await preloadDstLabels(neighbors);
    };

    // Resolve all children of one frontier vertex with one scanEdgesBatch per
    // label instead of one scanEdges dispatch per child. The DFS order and the
    // per-source edge order are unchanged; this only warms adjacency_cache.
    auto preloadAdjacency = [&](const std::vector<DirectedEdgeEntry>& edges) -> folly::coro::Task<void> {
        std::vector<VertexId> missing;
        std::unordered_set<VertexId> seen;
        missing.reserve(edges.size());
        seen.reserve(edges.size());
        for (const auto& edge : edges) {
            if (adjacency_cache.find(edge.neighbor_id) == adjacency_cache.end() && seen.insert(edge.neighbor_id).second)
                missing.push_back(edge.neighbor_id);
        }
        co_await preloadVertices(missing);
    };

    // Read-only root-source prefetch: a label scan can feed many VLE input
    // rows, and one scanEdges dispatch per source dominates count-only
    // traversals. Warm the same adjacency_cache in bounded source batches.
    auto preloadRootSources = [&](const std::vector<VertexId>& source_ids) -> folly::coro::Task<void> {
        std::vector<VertexId> missing;
        std::unordered_set<VertexId> seen;
        missing.reserve(source_ids.size());
        seen.reserve(source_ids.size());
        for (VertexId vid : source_ids) {
            if (vid != INVALID_VERTEX_ID && adjacency_cache.find(vid) == adjacency_cache.end() &&
                seen.insert(vid).second)
                missing.push_back(vid);
        }
        co_await preloadVertices(missing);
    };

    while (auto chunk = co_await child_gen.next()) {
        const size_t input_rows = chunk->numRows();

        // Evaluate inline edge-property expressions once per input row.  The
        // filter values may depend on outer variables (e.g. {score: a.name}),
        // so they cannot be precomputed at bind time.
        std::unordered_map<const binder::BoundExpression*, std::vector<Value>> filter_values;
        if (!edge_prop_filter_exprs_.empty()) {
            ExpressionEvaluator evaluator(eval_ctx_);
            std::vector<const binder::BoundExpression*> exprs;
            std::unordered_set<const binder::BoundExpression*> seen;
            for (const auto& [label_id, filters] : edge_prop_filter_exprs_) {
                (void)label_id;
                for (const auto& [prop_id, expr] : filters) {
                    (void)prop_id;
                    if (expr && seen.insert(expr.get()).second)
                        exprs.push_back(expr.get());
                }
            }
            evaluator.resetForChunk();
            for (const auto* expr : exprs) {
                Column values = Column::flat(binder::BoundTypeKind::ANY, input_rows);
                evaluator.evaluate(*expr, *chunk, values);
                auto& out = filter_values[expr];
                out.reserve(input_rows);
                for (size_t i = 0; i < input_rows; ++i)
                    out.push_back(values.getValue(i));
            }
        }
        size_t input_cols = chunk->numColumns();

        struct OutputEntry {
            size_t src_row;
            VertexId dst_id;
            PathValue path;
            PathTopologyPtr path_topology;
            ListValue edge_list;
        };
        std::vector<OutputEntry> output_buffer;
        output_buffer.reserve(DataChunk::DEFAULT_CAPACITY);

        // Anchored direction descriptor (optimizer-owned): the child binds the
        // traversal start (pattern destination). Emit the canonical column order
        // [reached(pattern src), anchor(pattern dst)] so parents keep binder
        // column positions without an extra Project. Path/edge outputs are
        // rejected by the eligibility analysis, so exactly two columns exist.
        auto build_anchored_output = [&]() -> DataChunk {
            const size_t row_count = output_buffer.size();
            DataChunk output;
            output.columns.reserve(2);
            output.columns.push_back(Column::flat(binder::BoundTypeKind::VERTEX_REF, row_count));
            for (size_t i = 0; i < row_count; ++i)
                output.setValue(0, i, Value(VertexRef{output_buffer[i].dst_id}));

            const Column& anchor = chunk->columns[0];
            if ((anchor.form == VectorForm::FLAT || anchor.form == VectorForm::DICTIONARY) && anchor.buffer) {
                SelectionVector mapped;
                mapped.is_identity = false;
                mapped.indices.reserve(row_count);
                for (const auto& entry : output_buffer) {
                    uint32_t physical = static_cast<uint32_t>(entry.src_row);
                    if (anchor.form == VectorForm::DICTIONARY)
                        mapped.indices.push_back(anchor.dict_sel[physical]);
                    else
                        mapped.indices.push_back(physical);
                }
                mapped.count = row_count;
                output.columns.push_back(Column::dict(anchor.buffer, mapped));
            } else if (anchor.form == VectorForm::CONSTANT) {
                output.columns.push_back(Column::constant(anchor.constant_value));
            } else {
                output.columns.push_back(Column::flat(anchor.type, row_count));
                for (size_t i = 0; i < row_count; ++i)
                    output.setValue(1, i, anchor.getValue(output_buffer[i].src_row));
            }
            output.count = row_count;
            return output;
        };

        auto build_regular_output = [&]() -> DataChunk {
            DataChunk output;
            output.columns.reserve(output_types_.size());

            for (size_t c = 0; c < input_cols; ++c) {
                auto& src_col = chunk->columns[c];
                if ((src_col.form == VectorForm::FLAT || src_col.form == VectorForm::DICTIONARY) && src_col.buffer) {
                    SelectionVector mapped;
                    mapped.is_identity = false;
                    mapped.indices.reserve(output_buffer.size());
                    for (const auto& e : output_buffer) {
                        uint32_t physical = static_cast<uint32_t>(e.src_row);
                        if (src_col.form == VectorForm::DICTIONARY) {
                            mapped.indices.push_back(src_col.dict_sel[physical]);
                        } else {
                            mapped.indices.push_back(physical);
                        }
                    }
                    mapped.count = output_buffer.size();
                    output.columns.push_back(Column::dict(src_col.buffer, mapped));
                } else if (src_col.form == VectorForm::CONSTANT) {
                    output.columns.push_back(Column::constant(src_col.constant_value));
                } else {
                    output.columns.push_back(Column::flat(src_col.type, output_buffer.size()));
                }
            }

            for (size_t c = input_cols; c < output_types_.size(); ++c) {
                output.columns.push_back(Column::flat(output_types_[c].kind, output_buffer.size()));
            }

            if (!dst_bound_) {
                for (size_t i = 0; i < output_buffer.size(); ++i) {
                    size_t dst_col_idx = input_cols;
                    output.setValue(dst_col_idx, i, Value(VertexRef{output_buffer[i].dst_id}));
                }
            }
            // Fill path column if present. In endpoint-pruning mode path/edge
            // outputs are unobserved by the eligibility guard; leave them null
            // rather than constructing a path for the kept representative row.
            if (!path_var_.empty() && !prune_unique_endpoints_) {
                size_t path_col_idx = input_cols + (dst_bound_ ? 0 : 1);
                for (size_t i = 0; i < output_buffer.size(); ++i) {
                    if (path_topology_only_) {
                        output.setValue(path_col_idx, i, Value(std::move(output_buffer[i].path_topology)));
                    } else {
                        output.setValue(path_col_idx, i, Value(mk<PathValue>(std::move(output_buffer[i].path))));
                    }
                }
            }
            // Fill edge list column if present
            if (!edge_var_.empty() && !edge_list_bound_ && !edge_list_unused_ && !prune_unique_endpoints_) {
                size_t edge_col_idx = input_cols + (dst_bound_ ? 0 : 1) + (path_var_.empty() ? 0 : 1);
                for (size_t i = 0; i < output_buffer.size(); ++i) {
                    output.setValue(edge_col_idx, i, Value(mk<ListValue>(std::move(output_buffer[i].edge_list))));
                }
            }
            output.count = output_buffer.size();
            return output;
        };

        // DFS stack frame
        struct StackFrame {
            VertexId vertex;
            int depth;
            std::vector<DirectedEdgeEntry> edges;
            size_t edge_idx;
            EdgeVisitKey incoming_key;
            bool has_incoming;
            EdgeId incoming_edge_id = INVALID_EDGE_ID;
            EdgeLabelId incoming_edge_label_id = INVALID_EDGE_LABEL_ID;
            // Physical src/dst of the incoming edge so loadEdge gets the
            // correct direction regardless of traversal direction.
            VertexId incoming_physical_src = INVALID_VERTEX_ID;
            VertexId incoming_physical_dst = INVALID_VERTEX_ID;
            // Intermediate-node path predicate state (pushdown descriptor).
            bool path_filter_checked = false;
            bool path_filter_passed = true;
        };

        if (prune_unique_endpoints_) {
            // Full-pruning DFS for an endpoint DISTINCT aggregate. For each
            // input row we emit every reachable endpoint at most once. A node
            // may still be revisited through different relationship-disjoint
            // trails; only the emitted row is unique. Per-node adjacency depths
            // record how many remaining steps were fully explored, so a
            // relationship whose subtree is already exhausted is skipped.
            // This is the same shape as Neo4j's
            // FullPruningVarLengthExpandPipe and, unlike a node-visited BFS,
            // preserves Cypher relationship uniqueness.
            struct PruneNodeState {
                const std::vector<DirectedEdgeEntry>* edges = nullptr;
                std::vector<uint32_t> depths;
                bool emitted = false;
            };
            struct PruneFrame {
                VertexId vertex;
                int depth;
                PruneNodeState* state;
                size_t edge_idx;
                EdgeId incoming_edge_id;
                size_t parent_edge_idx;
            };

            std::unordered_map<VertexId, PruneNodeState> states;
            auto get_state = [&](VertexId vid, bool need_edges) -> folly::coro::Task<PruneNodeState*> {
                auto it = states.find(vid);
                if (it != states.end()) {
                    if (need_edges && it->second.edges == nullptr) {
                        const auto* edges = co_await ensureAdjacency(vid);
                        it->second.edges = edges;
                        it->second.depths.assign(edges->size(), 0);
                    }
                    co_return &it->second;
                }
                if (!need_edges) {
                    auto [inserted_it, inserted] = states.emplace(vid, PruneNodeState{});
                    (void)inserted;
                    co_return &inserted_it->second;
                }
                const auto* edges = co_await ensureAdjacency(vid);
                auto [inserted_it, inserted] = states.emplace(vid, PruneNodeState{});
                (void)inserted;
                inserted_it->second.edges = edges;
                inserted_it->second.depths.assign(edges->size(), 0);
                co_return &inserted_it->second;
            };

            for (size_t src_row = 0; src_row < input_rows; ++src_row) {
                if (cancelled())
                    co_return;
                VertexId src_id = INVALID_VERTEX_ID;
                if (src_col_idx_ >= 0 && static_cast<size_t>(src_col_idx_) < input_cols)
                    src_id = vertexIdFromValue(chunk->columns[src_col_idx_].getValue(src_row));
                if (src_id == INVALID_VERTEX_ID)
                    continue;

                VertexId bound_dst = INVALID_VERTEX_ID;
                if (dst_bound_) {
                    if (dst_col_idx_ < 0 || static_cast<size_t>(dst_col_idx_) >= input_cols)
                        continue;
                    bound_dst = vertexIdFromValue(chunk->columns[dst_col_idx_].getValue(src_row));
                    if (bound_dst == INVALID_VERTEX_ID)
                        continue;
                }

                states.clear();
                std::unordered_set<EdgeVisitKey, EdgeVisitKeyHash> visited_edges;
                std::vector<PruneFrame> stack;
                auto* root_state = co_await get_state(src_id, /*need_edges=*/true);
                if (max_hops_ > 1 && prune_preloaded_nodes.insert(src_id).second)
                    co_await preloadAdjacency(*root_state->edges);
                stack.push_back({src_id, 0, root_state, 0, INVALID_EDGE_ID, 0});

                while (!stack.empty()) {
                    PruneFrame& frame = stack.back();
                    PruneNodeState& state = *frame.state;
                    bool pushed_child = false;
                    if (frame.depth < max_hops_) {
                        while (frame.edge_idx < state.edges->size()) {
                            const size_t edge_idx = frame.edge_idx++;
                            const DirectedEdgeEntry& edge = (*state.edges)[edge_idx];
                            if (state.depths[edge_idx] >= static_cast<uint32_t>(max_hops_ - frame.depth))
                                continue;
                            const EdgeVisitKey edge_key{edge.edge_id};
                            if (!visited_edges.insert(edge_key).second)
                                continue;
                            const int child_depth = frame.depth + 1;
                            PruneNodeState* child_state =
                                co_await get_state(edge.neighbor_id, /*need_edges=*/child_depth < max_hops_);
                            if (child_depth + 1 < max_hops_ && prune_preloaded_nodes.insert(edge.neighbor_id).second)
                                co_await preloadAdjacency(*child_state->edges);
                            stack.push_back({edge.neighbor_id, child_depth, child_state, 0, edge.edge_id, edge_idx});
                            pushed_child = true;
                            break;
                        }
                    }
                    if (pushed_child)
                        continue;

                    const VertexId endpoint = frame.vertex;
                    const int depth = frame.depth;
                    const EdgeId incoming_edge_id = frame.incoming_edge_id;
                    const size_t parent_edge_idx = frame.parent_edge_idx;
                    const bool has_parent = depth > 0;
                    if (has_parent) {
                        const int64_t required_steps_from_prev = std::max<int64_t>(0, min_hops_ - depth + 1);
                        if (required_steps_from_prev <= 1 || state.emitted) {
                            uint32_t current_depth = 0;
                            if (depth < max_hops_) {
                                uint32_t min_depth = std::numeric_limits<uint32_t>::max();
                                for (size_t i = 0; i < state.edges->size(); ++i) {
                                    if ((*state.edges)[i].edge_id == incoming_edge_id)
                                        continue;
                                    min_depth = std::min(min_depth, state.depths[i]);
                                }
                                current_depth = min_depth;
                            }
                            const uint32_t cap = static_cast<uint32_t>(max_hops_ + 1);
                            const uint32_t new_depth = current_depth >= cap ? cap : current_depth + 1;
                            auto& parent_state = *stack[stack.size() - 2].state;
                            uint32_t& parent_depth = parent_state.depths[parent_edge_idx];
                            parent_depth = std::max(parent_depth, new_depth);
                        }
                    }

                    bool emit = false;
                    if (!state.emitted && depth >= min_hops_) {
                        bool endpoint_ok = true;
                        if (dst_bound_ && endpoint != bound_dst)
                            endpoint_ok = false;
                        if (endpoint_ok) {
                            if (auto cached = cachedDstLabels(endpoint); cached.has_value())
                                endpoint_ok = *cached;
                            else
                                endpoint_ok = co_await hasDstLabels(endpoint);
                        }
                        if (endpoint_ok) {
                            state.emitted = true;
                            emit = true;
                        }
                    }

                    if (has_parent)
                        visited_edges.erase(EdgeVisitKey{incoming_edge_id});
                    stack.pop_back();
                    if (emit) {
                        OutputEntry entry;
                        entry.src_row = src_row;
                        entry.dst_id = endpoint;
                        output_buffer.push_back(std::move(entry));
                        if (output_buffer.size() >= DataChunk::DEFAULT_CAPACITY) {
                            if (anchored_output_)
                                co_yield build_anchored_output();
                            else
                                co_yield build_regular_output();
                            output_buffer.clear();
                        }
                    }
                }
            }
            if (!output_buffer.empty()) {
                if (anchored_output_)
                    co_yield build_anchored_output();
                else
                    co_yield build_regular_output();
                output_buffer.clear();
            }
            continue;
        }

        auto sourceIdAt = [&](size_t src_row) -> VertexId {
            if (src_col_idx_ < 0 || static_cast<size_t>(src_col_idx_) >= input_cols)
                return INVALID_VERTEX_ID;
            return vertexIdFromValue(chunk->columns[src_col_idx_].getValue(src_row));
        };
        size_t prefetched_source_rows = 0;

        for (size_t src_row = 0; src_row < input_rows; ++src_row) {
            if (cancelled())
                co_return;
            if (root_prefetch_enabled_ && src_row >= prefetched_source_rows) {
                // Prefetch a bounded window of root sources so early LIMIT
                // consumers cannot force a whole label-scan chunk to be read
                // ahead. The per-source edge order is preserved by
                // scanEdgesBatch and adjacency_cache.
                const size_t batch_end = std::min(input_rows, src_row + root_prefetch_batch_rows_);
                std::vector<VertexId> root_sources;
                root_sources.reserve(batch_end - src_row);
                for (size_t prefetch_row = src_row; prefetch_row < batch_end; ++prefetch_row) {
                    VertexId vid = sourceIdAt(prefetch_row);
                    if (vid != INVALID_VERTEX_ID)
                        root_sources.push_back(vid);
                }
                prefetched_source_rows = batch_end;
                // A one-source window cannot amortise a batch dispatch; keep
                // the direct per-source path so single-anchor LDBC shapes do
                // not pay the prefetch fixed cost.
                if (root_sources.size() > 1) {
                    ++root_prefetch_batches_;
                    root_prefetch_sources_ += root_sources.size();
                    co_await preloadRootSources(root_sources);
                }
            }
            // Heaviest loop in the engine: a single input row can expand into a whole
            // traversal, so check here as well as at the store batch boundaries.
            std::vector<EdgeId> expected_edge_ids;
            if (edge_list_bound_) {
                if (edge_list_col_idx_ < 0 || static_cast<size_t>(edge_list_col_idx_) >= input_cols)
                    continue;
                expected_edge_ids = edgeIdsFromValue(chunk->columns[edge_list_col_idx_].getValue(src_row));
            }

            VertexId src_id = sourceIdAt(src_row);
            if (src_id == INVALID_VERTEX_ID)
                continue;

            EdgeId prev_edge_id = INVALID_EDGE_ID;
            if (prev_edge_col_idx_ >= 0 && static_cast<size_t>(prev_edge_col_idx_) < input_cols) {
                prev_edge_id = edgeIdFromValue(chunk->columns[prev_edge_col_idx_].getValue(src_row));
            }

            const bool src_matches = (src_filter_index_id_ == 0 || src_allowed.count(src_id) != 0);
            const bool dst_filter_active = (dst_filter_index_id_ != 0);
            auto dst_matches = [&](VertexId vid) { return !dst_filter_active || dst_allowed.count(vid) != 0; };

            // OR pruning: a non-matching source can only produce rows through
            // the dst side. If the dst index is empty, it cannot produce rows.
            if (!src_matches && dst_filter_active && dst_allowed.empty())
                continue;

            if (path_node_predicate_ && !path_node_intermediate_only_ && !co_await path_node_passes(src_id))
                continue;

            // Collect initial edges from source vertex
            std::vector<DirectedEdgeEntry> start_edges = co_await scanAll(src_id);
            if (max_hops_ < 0 || max_hops_ > 1)
                co_await preloadAdjacency(start_edges);
            if (prev_edge_id != INVALID_EDGE_ID) {
                start_edges.erase(std::remove_if(start_edges.begin(), start_edges.end(),
                                                 [&](const DirectedEdgeEntry& e) { return e.edge_id == prev_edge_id; }),
                                  start_edges.end());
            }

            // Emit identity path when min_hops == 0 (zero-hop: src == dst)
            bool src_has_dst_labels = true;
            if (min_hops_ == 0) {
                if (auto cached = cachedDstLabels(src_id); cached.has_value())
                    src_has_dst_labels = *cached;
                else
                    src_has_dst_labels = co_await hasDstLabels(src_id);
            }
            if (min_hops_ == 0 && src_has_dst_labels) {
                bool emit_identity = true;
                if (dst_bound_) {
                    VertexId bound_dst = vertexIdFromValue(chunk->columns[dst_col_idx_].getValue(src_row));
                    if (bound_dst != src_id)
                        emit_identity = false;
                }
                if (edge_list_bound_ && !expected_edge_ids.empty())
                    emit_identity = false;
                if (emit_identity && (src_matches || dst_matches(src_id))) {
                    OutputEntry identity_entry;
                    identity_entry.src_row = src_row;
                    identity_entry.dst_id = src_id;
                    if (!path_var_.empty()) {
                        if (path_topology_only_) {
                            auto topology = mk<PathTopology>();
                            topology->vertex_ids.push_back(src_id);
                            identity_entry.path_topology = std::move(topology);
                        } else {
                            PathValue pv;
                            const Value& src_val = chunk->columns[src_col_idx_].getValue(src_row);
                            if (std::holds_alternative<VertexValuePtr>(src_val)) {
                                pv.elements.push_back(ValueStorage{src_val});
                            } else {
                                pv.elements.push_back(
                                    ValueStorage{Value(mk<VertexValue>(co_await loadVertex(src_id)))});
                            }
                            identity_entry.path = std::move(pv);
                        }
                    }
                    if (!edge_var_.empty() && !edge_list_bound_ && !edge_list_unused_) {
                        identity_entry.edge_list = ListValue{};
                    }
                    output_buffer.push_back(std::move(identity_entry));
                }
            }

            // If only zero-hop requested, skip edge scanning and DFS
            if (max_hops_ == 0)
                continue;

            if (start_edges.empty())
                continue;

            std::unordered_set<EdgeVisitKey, EdgeVisitKeyHash> visited_edges;
            if (prev_edge_id != INVALID_EDGE_ID)
                visited_edges.insert(EdgeVisitKey{prev_edge_id});

            std::vector<StackFrame> stack;
            stack.reserve(static_cast<size_t>(max_hops_) + 1);
            stack.push_back({src_id, 0, std::move(start_edges), 0, {}, false});

            while (!stack.empty()) {
                auto& frame = stack.back();

                if (path_node_predicate_ && path_node_intermediate_only_ && frame.depth >= 1) {
                    if (!frame.path_filter_checked) {
                        frame.path_filter_checked = true;
                        frame.path_filter_passed = co_await path_node_passes(frame.vertex);
                    }
                    if (!frame.path_filter_passed)
                        frame.edge_idx = frame.edges.size();
                }

                if (frame.edge_idx >= frame.edges.size()) {
                    // Backtrack: remove incoming edge from visited set
                    if (frame.has_incoming) {
                        visited_edges.erase(frame.incoming_key);
                    }
                    stack.pop_back();
                    continue;
                }

                const auto& edge = frame.edges[frame.edge_idx];
                frame.edge_idx++;

                EdgeVisitKey edge_key{edge.edge_id};
                if (visited_edges.count(edge_key))
                    continue;

                // P3: check edge property filters for this edge's label
                if (!edge_prop_filters_.empty()) {
                    auto fit = edge_prop_filters_.find(edge.edge_label_id);
                    if (fit != edge_prop_filters_.end() && !fit->second.empty()) {
                        std::vector<uint16_t> prop_ids;
                        for (const auto& [pid, _] : fit->second)
                            prop_ids.push_back(pid);
                        auto props = co_await store_.getEdgeProperties(edge.edge_label_id, edge.edge_id, prop_ids);
                        bool pass = true;
                        if (props) {
                            for (const auto& [pid, expected] : fit->second) {
                                if (pid >= props->size() || !props->at(pid).has_value() ||
                                    props->at(pid).value() != expected) {
                                    pass = false;
                                    break;
                                }
                            }
                        } else {
                            pass = false;
                        }
                        if (!pass)
                            continue;
                    }
                }
                if (!edge_prop_filter_exprs_.empty()) {
                    auto fit = edge_prop_filter_exprs_.find(edge.edge_label_id);
                    if (fit != edge_prop_filter_exprs_.end() && !fit->second.empty()) {
                        std::vector<uint16_t> prop_ids;
                        for (const auto& [pid, _] : fit->second)
                            prop_ids.push_back(pid);
                        auto props = co_await store_.getEdgeProperties(edge.edge_label_id, edge.edge_id, prop_ids);
                        bool pass = true;
                        if (props) {
                            for (const auto& [pid, expr] : fit->second) {
                                auto vit = filter_values.find(expr.get());
                                if (vit != filter_values.end() && static_cast<size_t>(src_row) < vit->second.size()) {
                                    auto expected = valueToPropertyValue(vit->second[src_row]);
                                }
                                if (!expr || vit == filter_values.end() ||
                                    static_cast<size_t>(src_row) >= vit->second.size() || pid >= props->size() ||
                                    !props->at(pid).has_value() ||
                                    props->at(pid).value() != valueToPropertyValue(vit->second[src_row])) {
                                    pass = false;
                                    break;
                                }
                            }
                        } else {
                            pass = false;
                        }
                        if (!pass)
                            continue;
                    }
                }

                if (path_node_predicate_ && !path_node_intermediate_only_ &&
                    !co_await path_node_passes(edge.neighbor_id))
                    continue;

                int next_depth = frame.depth + 1;

                const bool reaches_min = next_depth >= min_hops_;
                const bool endpoint_matches = src_matches || dst_matches(edge.neighbor_id);
                bool dst_has_labels = true;
                if (reaches_min && endpoint_matches) {
                    if (auto cached = cachedDstLabels(edge.neighbor_id); cached.has_value())
                        dst_has_labels = *cached;
                    else
                        dst_has_labels = co_await hasDstLabels(edge.neighbor_id);
                }
                if (reaches_min && endpoint_matches && dst_has_labels) {
                    OutputEntry entry;
                    entry.src_row = src_row;
                    entry.dst_id = edge.neighbor_id;
                    if (!path_var_.empty()) {
                        if (path_topology_only_) {
                            // The optimizer proved that only length(path) observes
                            // this path: keep topology ids and skip loading every
                            // vertex/edge object (and its properties) per path.
                            auto topology = mk<PathTopology>();
                            const size_t edge_count = stack.size();
                            topology->vertex_ids.reserve(edge_count + 1);
                            topology->edge_ids.reserve(edge_count);
                            topology->edge_label_ids.reserve(edge_count);
                            topology->edge_src_ids.reserve(edge_count);
                            topology->edge_dst_ids.reserve(edge_count);
                            topology->vertex_ids.push_back(src_id);
                            for (size_t si = 1; si < stack.size(); ++si) {
                                topology->edge_ids.push_back(stack[si].incoming_edge_id);
                                topology->edge_label_ids.push_back(stack[si].incoming_edge_label_id);
                                topology->edge_src_ids.push_back(stack[si].incoming_physical_src);
                                topology->edge_dst_ids.push_back(stack[si].incoming_physical_dst);
                                topology->vertex_ids.push_back(stack[si].vertex);
                            }
                            VertexId cur_phys_src = edge.physical_out ? frame.vertex : edge.neighbor_id;
                            VertexId cur_phys_dst = edge.physical_out ? edge.neighbor_id : frame.vertex;
                            topology->edge_ids.push_back(edge.edge_id);
                            topology->edge_label_ids.push_back(edge.edge_label_id);
                            topology->edge_src_ids.push_back(cur_phys_src);
                            topology->edge_dst_ids.push_back(cur_phys_dst);
                            topology->vertex_ids.push_back(edge.neighbor_id);
                            entry.path_topology = std::move(topology);
                        } else {
                            // Build path: stack vertices/edges + current edge + destination
                            PathValue pv;
                            const Value& src_val = chunk->columns[src_col_idx_].getValue(src_row);
                            if (std::holds_alternative<VertexValuePtr>(src_val)) {
                                pv.elements.push_back(ValueStorage{src_val});
                            } else {
                                pv.elements.push_back(
                                    ValueStorage{Value(mk<VertexValue>(co_await loadVertex(src_id)))});
                            }
                            for (size_t si = 1; si < stack.size(); ++si) {
                                pv.elements.push_back(ValueStorage{Value(mk<EdgeValue>(co_await loadEdge(
                                    stack[si].incoming_edge_id, stack[si].incoming_edge_label_id,
                                    stack[si].incoming_physical_src, stack[si].incoming_physical_dst)))});
                                pv.elements.push_back(
                                    ValueStorage{Value(mk<VertexValue>(co_await loadVertex(stack[si].vertex)))});
                            }
                            // Add current edge and destination vertex
                            VertexId cur_phys_src = edge.physical_out ? frame.vertex : edge.neighbor_id;
                            VertexId cur_phys_dst = edge.physical_out ? edge.neighbor_id : frame.vertex;
                            pv.elements.push_back(ValueStorage{Value(mk<EdgeValue>(
                                co_await loadEdge(edge.edge_id, edge.edge_label_id, cur_phys_src, cur_phys_dst)))});
                            VertexValue dst_vv = co_await loadVertex(edge.neighbor_id);
                            pv.elements.push_back(ValueStorage{Value(mk<VertexValue>(std::move(dst_vv)))});
                            entry.path = std::move(pv);
                        }
                    }
                    // P2: build edge list for named edge variable
                    if (!edge_var_.empty() && !edge_list_bound_ && !edge_list_unused_) {
                        ListValue lv;
                        for (size_t si = 1; si < stack.size(); ++si) {
                            lv.elements.push_back(ValueStorage{Value(mk<EdgeValue>(
                                co_await loadEdge(stack[si].incoming_edge_id, stack[si].incoming_edge_label_id,
                                                  stack[si].incoming_physical_src, stack[si].incoming_physical_dst)))});
                        }
                        VertexId el_phys_src = edge.physical_out ? frame.vertex : edge.neighbor_id;
                        VertexId el_phys_dst = edge.physical_out ? edge.neighbor_id : frame.vertex;
                        lv.elements.push_back(ValueStorage{Value(mk<EdgeValue>(
                            co_await loadEdge(edge.edge_id, edge.edge_label_id, el_phys_src, el_phys_dst)))});
                        entry.edge_list = std::move(lv);
                    }
                    bool emit = true;
                    if (dst_bound_) {
                        VertexId bound_dst = vertexIdFromValue(chunk->columns[dst_col_idx_].getValue(src_row));
                        if (bound_dst != edge.neighbor_id)
                            emit = false;
                    }
                    if (edge_list_bound_) {
                        std::vector<EdgeId> path_ids;
                        path_ids.reserve(stack.size());
                        for (size_t si = 1; si < stack.size(); ++si)
                            path_ids.push_back(stack[si].incoming_edge_id);
                        path_ids.push_back(edge.edge_id);
                        bool equal = path_ids.size() == expected_edge_ids.size();
                        if (equal) {
                            for (size_t pi = 0; pi < path_ids.size(); ++pi) {
                                if (path_ids[pi] != expected_edge_ids[pi]) {
                                    equal = false;
                                    break;
                                }
                            }
                        }
                        if (!equal)
                            emit = false;
                    }
                    if (emit)
                        output_buffer.push_back(std::move(entry));

                    if (output_buffer.size() >= DataChunk::DEFAULT_CAPACITY) {
                        if (anchored_output_)
                            co_yield build_anchored_output();
                        else
                            co_yield build_regular_output();
                        output_buffer.clear();
                    }
                }

                // P2: unbounded depth check (max_hops_ < 0 means unbounded)
                if (max_hops_ < 0 || next_depth < max_hops_) {
                    // P2: vertex cycle detection is only required for truly
                    // unbounded traversals. Bounded varlen paths may legally
                    // revisit a vertex as long as every relationship is used
                    // at most once.
                    if (max_hops_ < 0) {
                        bool vertex_on_path = false;
                        for (const auto& f : stack) {
                            if (f.vertex == edge.neighbor_id) {
                                vertex_on_path = true;
                                break;
                            }
                        }
                        if (vertex_on_path)
                            continue;
                    }

                    // Go deeper: collect edges from neighbor
                    visited_edges.insert(edge_key);

                    auto next_edges = co_await scanAll(edge.neighbor_id);
                    if (max_hops_ < 0 || next_depth + 1 < max_hops_)
                        co_await preloadAdjacency(next_edges);

                    VertexId push_physical_src = edge.physical_out ? frame.vertex : edge.neighbor_id;
                    VertexId push_physical_dst = edge.physical_out ? edge.neighbor_id : frame.vertex;
                    stack.push_back({edge.neighbor_id, next_depth, std::move(next_edges), 0, edge_key, true,
                                     edge.edge_id, edge.edge_label_id, push_physical_src, push_physical_dst});
                }
            }
        }

        // Yield remaining output
        if (!output_buffer.empty()) {
            if (anchored_output_)
                co_yield build_anchored_output();
            else
                co_yield build_regular_output();
        }
    }
}

} // namespace compute
} // namespace eugraph

namespace eugraph {
namespace compute {

void VarLenExpandPhysicalOp::explain(ExplainNode& node, const ExplainContext& ctx) const {
    node.operator_name = "VarLenExpand";
    node.details.push_back("src=" + explainVariableName(src_var_));
    node.details.push_back("dst=" + explainVariableName(dst_var_));
    if (!edge_var_.empty())
        node.details.push_back("edge=" + explainVariableName(edge_var_));
    if (!path_var_.empty())
        node.details.push_back("path=" + path_var_);
    if (label_filters_ && !label_filters_->empty())
        node.details.push_back("labels=[" + explainEdgeLabelList(*label_filters_, ctx) + "]");
    else
        node.details.push_back("labels=<any>");
    node.details.push_back("hops=[" + std::to_string(min_hops_) + ".." + std::to_string(max_hops_) + "]");
    const char* dir = direction_ == cypher::RelationshipDirection::LEFT_TO_RIGHT
                          ? "OUT"
                          : (direction_ == cypher::RelationshipDirection::RIGHT_TO_LEFT ? "IN" : "ANY");
    node.details.push_back(std::string("direction=") + dir);
    if (anchored_output_)
        node.details.push_back("anchor=dst");
    if (path_topology_only_)
        node.details.push_back("pathTopology=1");
    if (edge_list_unused_)
        node.details.push_back("edgeList=skipped");
    if (prune_unique_endpoints_)
        node.details.push_back("endpointPrune=1");
    if (path_node_predicate_)
        node.details.push_back("pathFilter=1");
    if (!dst_label_ids_.empty())
        node.details.push_back("dstLabels=[" + explainLabelList(dst_label_ids_, ctx) + "]");
    if (root_prefetch_enabled_)
        node.details.push_back("rootPrefetch=1");
}

} // namespace compute
} // namespace eugraph
