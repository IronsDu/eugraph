#include "service/graph_service.hpp"

#include "storage/index/index_admission.hpp"
#include "storage/kv/index_key_codec.hpp"
#include "storage/session/schema_pin.hpp"
#include "storage/session/session_types.hpp"

#include <unordered_map>
#include <unordered_set>

#include "common/types/query_error.hpp"
#include "query/function/function_registry.hpp"
#include "query/physical_plan/physical_operator_base.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <stdexcept>
#include <string>
#include <vector>

namespace eugraph {
namespace service {

namespace {

/// 找出覆盖 label 全部主键属性、且 unique 的唯一索引。
/// 顺序必须与 pk_prop_ids 一致（顺序错了等值点查匹配不上）。
std::optional<uint32_t> findPrimaryIndexId(const LabelDef& def) {
    if (def.pk_prop_ids.empty())
        return std::nullopt;
    for (const auto& idx : def.indexes) {
        if (!idx.unique || idx.index_id == 0 || !indexEncodingSupported(idx))
            continue;
        if (idx.accessors.size() != def.pk_prop_ids.size())
            continue;
        bool same = true;
        for (size_t i = 0; i < def.pk_prop_ids.size(); ++i) {
            const auto& acc = idx.accessors[i];
            if (acc.is_strong)
                continue; // 主键索引用弱 accessor（按属性名在标签内解析）
            uint16_t pid = UINT16_MAX;
            for (const auto& pd : def.properties) {
                if (pd.name == acc.property_name) {
                    pid = pd.id;
                    break;
                }
            }
            if (pid != def.pk_prop_ids[i]) {
                same = false;
                break;
            }
        }
        if (same)
            return idx.index_id;
    }
    return std::nullopt;
}

} // namespace
namespace {

std::string catalogTypeName(const binder::BoundType& type) {
    switch (type.kind) {
    case binder::BoundTypeKind::BOOL:
        return "BOOLEAN";
    case binder::BoundTypeKind::INT64:
        return "INTEGER";
    case binder::BoundTypeKind::DOUBLE:
        return "FLOAT";
    case binder::BoundTypeKind::STRING:
        return "STRING";
    case binder::BoundTypeKind::VERTEX:
    case binder::BoundTypeKind::VERTEX_REF:
        return "NODE";
    case binder::BoundTypeKind::EDGE:
    case binder::BoundTypeKind::EDGE_KEY:
        return "RELATIONSHIP";
    case binder::BoundTypeKind::PATH:
    case binder::BoundTypeKind::PATH_TOPOLOGY:
        return "PATH";
    case binder::BoundTypeKind::DATETIME:
        return "DATE_TIME";
    case binder::BoundTypeKind::TIME:
        return "TIME";
    case binder::BoundTypeKind::DURATION:
        return "DURATION";
    case binder::BoundTypeKind::LIST:
        return "LIST<" + (type.element_type ? catalogTypeName(*type.element_type) : "ANY") + ">";
    case binder::BoundTypeKind::MAP:
        return "MAP";
    case binder::BoundTypeKind::NULL_TYPE:
        return "NULL";
    case binder::BoundTypeKind::ANY:
        return "ANY";
    }
    return "ANY";
}

/// Schema property type -> the name used in catalog output.
///
/// Deliberately mirrors the mapping in CallPhysicalOp (same strings), so
/// `DESCRIBE LABEL x` and `CALL db.schema.nodeTypeProperties()` report the same
/// type name for the same field. Keep the two in sync.
std::string propertyTypeName(PropertyType type) {
    switch (type) {
    case PropertyType::BOOL:
        return "BOOLEAN";
    case PropertyType::INT64:
        return "INTEGER";
    case PropertyType::DOUBLE:
        return "FLOAT";
    case PropertyType::STRING:
        return "STRING";
    case PropertyType::INT64_ARRAY:
        return "INTEGER_ARRAY";
    case PropertyType::DOUBLE_ARRAY:
        return "FLOAT_ARRAY";
    case PropertyType::STRING_ARRAY:
        return "STRING_ARRAY";
    case PropertyType::DATETIME:
        return "DATE_TIME";
    case PropertyType::TIME:
        return "TIME";
    case PropertyType::DURATION:
        return "DURATION";
    case PropertyType::DATETIME_ARRAY:
        return "DATE_TIME_ARRAY";
    case PropertyType::TIME_ARRAY:
        return "TIME_ARRAY";
    case PropertyType::DURATION_ARRAY:
        return "DURATION_ARRAY";
    case PropertyType::BYTES:
        return "BYTE_ARRAY";
    case PropertyType::ANY:
        return "ANY";
    }
    return "ANY";
}

std::string catalogFunctionSignature(const function::FunctionDef& def) {
    std::string sig = def.name + "(";
    if (def.has_variadic_args) {
        sig += "...";
    } else {
        for (size_t i = 0; i < def.arg_types.size(); ++i) {
            if (i > 0)
                sig += ", ";
            sig += "input" + std::to_string(i) + " :: " + catalogTypeName(def.arg_types[i]);
        }
    }
    sig += ") :: (";
    sig += catalogTypeName(def.return_type);
    sig += ")";
    return sig;
}

ListValue catalogStringList(const std::vector<std::string>& values) {
    ListValue list;
    for (const auto& value : values)
        list.elements.push_back({ValueStorage{Value{value}}});
    return list;
}

struct ProcedureShowEntry {
    const char* name;
    const char* signature;
    const char* description;
};

std::vector<ProcedureShowEntry> builtinProcedureShowEntries() {
    return {
        {"db.ping", "db.ping() :: (success :: BOOLEAN)", "Check whether the database is reachable."},
        {"db.schema.visualization",
         "db.schema.visualization() :: (nodes :: LIST<NODE>, relationships :: LIST<RELATIONSHIP>)",
         "Return the schema as a virtual graph."},
        {"dbms.clientConfig", "dbms.clientConfig() :: (name :: STRING, value :: ANY)",
         "Return Neo4j Browser client configuration entries."},
        {"db.indexes",
         "db.indexes() :: (id :: INTEGER, name :: STRING, state :: STRING, populationPercent :: FLOAT, "
         "uniqueness :: STRING, type :: STRING, entityType :: STRING, labelsOrTypes :: LIST<STRING>, "
         "properties :: LIST<STRING>, owningConstraint :: NULL)",
         "List all indexes."},
        {"dbms.procedures",
         "dbms.procedures() :: (name :: STRING, signature :: STRING, description :: STRING, "
         "mode :: STRING, roles :: LIST<STRING>)",
         "List all procedures."},
        {"dbms.components", "dbms.components() :: (name :: STRING, versions :: LIST<STRING>, edition :: STRING)",
         "List DBMS components."},
        {"dbms.functions", "dbms.functions() :: (name :: STRING, signature :: STRING, description :: STRING)",
         "List all functions."},
        {"dbms.info", "dbms.info() :: (id :: STRING, name :: STRING, creationDate :: STRING)",
         "Return DBMS information."},
        {"db.labels", "db.labels() :: (label :: STRING)", "List all labels."},
        {"db.relationshipTypes", "db.relationshipTypes() :: (relationshipType :: STRING)",
         "List all relationship types."},
        {"db.propertyKeys", "db.propertyKeys() :: (propertyKey :: STRING)", "List all property keys."},
        {"db.schema.nodeTypeProperties",
         "db.schema.nodeTypeProperties() :: (nodeLabels :: LIST<STRING>, propertyName :: STRING, "
         "propertyTypes :: LIST<STRING>)",
         "List node labels and their property types."},
        {"db.schema.relTypeProperties",
         "db.schema.relTypeProperties() :: (relType :: STRING, propertyName :: STRING, "
         "propertyTypes :: LIST<STRING>)",
         "List relationship types and their property types."},
    };
}

} // namespace

folly::Executor* GraphService::computeExecutor() {
    // Process-wide pool owned by GraphManager: independent of which graph a
    // statement targets, and non-null for the whole process lifetime.
    return gm_.computeExecutor();
}

GraphLease GraphService::resolveGraph(const std::string& name) {
    // neo4j Browser/Driver 会用 `system` / `neo4j` 作为 home database（Browser 的
    // SHOW…/dbms.* 元数据查询还使用显式事务 ⇒ 走 beginSession → 本函数）。
    // 单点归一化：所有入口（executeCypher、beginSession、DDL、批量导入）都映射到 default，
    // 避免只在 executeCypher 里别名、显式事务路径却报 "Graph not found: system"。
    const std::string resolved =
        (name == "neo4j" || name == "system") ? std::string(GraphManager::kDefaultGraphName) : name;
    // acquireGraph 在 shared_lock 内完成 tryEnter：图在租约存活期间不会被销毁 ✓
    auto lease = gm_.acquireGraph(resolved);
    if (!lease)
        throw std::runtime_error("Graph not found or being dropped: " + name);
    return std::move(*lease);
}

folly::coro::Task<std::optional<GraphService::SessionScope>> GraphService::beginSession(const std::string& graph_name) {
    auto graph = resolveGraph(graph_name);
    if (!graph.inst->session_pool)
        throw std::runtime_error("Graph has no session pool: " + graph_name);
    auto lease = graph.inst->session_pool->acquire();
    if (!lease)
        throw std::runtime_error("Session pool exhausted: " + graph_name);
    auto bound = graph.inst->async_data->for_session(**lease);
    if (!co_await bound.beginSession(true))
        throw std::runtime_error("Failed to begin explicit transaction: " + graph_name);
    // 显式事务在 BEGIN 时绑定 schema 版本（设计 §10.1）：后续语句不再升级。
    (**lease).setSchemaPin(GraphSession::SchemaPin{graph.inst->async_meta->schemaGeneration(),
                                                   graph.inst->async_meta->compatVersion(), true, false,
                                                   graph.inst->async_meta->schemaPtr()});
    co_return SessionScope{std::move(graph), std::move(*lease)};
}

GraphEntry GraphService::createGraph(const std::string& name) {
    return gm_.createGraph(name);
}

bool GraphService::dropGraph(const std::string& name) {
    return gm_.dropGraph(name);
}

std::vector<GraphEntry> GraphService::listGraphs() {
    return gm_.listGraphs();
}

folly::coro::Task<LabelDef> GraphService::createLabel(const std::string& name,
                                                      const std::vector<PropertyDef>& properties,
                                                      const std::string& graph_name,
                                                      const std::vector<std::string>& pk_props,
                                                      const std::vector<PropertyDef>& merge_properties) {
    auto _lease1 = resolveGraph(graph_name);
    auto* inst = _lease1.inst;

    if (!merge_properties.empty()) {
        std::vector<std::pair<std::string, PropertyType>> defs;
        defs.reserve(merge_properties.size());
        for (const auto& pd : merge_properties)
            defs.emplace_back(pd.name, pd.type);
        if (!co_await inst->async_meta->addVertexLabelProperties(name, defs)) {
            throw std::runtime_error("Label not found: " + name);
        }
        // 属性增加后重新取一次权威定义
        auto labels = co_await inst->async_meta->listLabels();
        for (const auto& l : labels) {
            if (l.name == name)
                co_return l;
        }
        throw std::runtime_error("Label not found after merge: " + name);
    }

    // createLabel 幂等：已存在且声明一致则复用；不一致抛异常（由 handler 转成 RPC 错误）
    auto label_id = co_await inst->async_meta->createLabel(name, properties, pk_props);
    co_await inst->async_data->createLabel(label_id);

    LabelDef def;
    def.id = label_id;
    def.name = name;
    def.properties = properties;
    for (const auto& pk_name : pk_props) {
        for (const auto& pd : properties) {
            if (pd.name == pk_name) {
                def.pk_prop_ids.push_back(pd.id);
                break;
            }
        }
    }
    co_return def;
}

folly::coro::Task<std::vector<LabelDef>> GraphService::listLabels(const std::string& graph_name) {
    auto _lease2 = resolveGraph(graph_name);
    auto* inst = _lease2.inst;
    auto labels = co_await inst->async_meta->listLabels();
    std::vector<LabelDef> result;
    for (const auto& l : labels) {
        if (l.name != kAnonLabelName)
            result.push_back(l);
    }
    co_return result;
}

folly::coro::Task<EdgeLabelDef> GraphService::createEdgeLabel(const std::string& name,
                                                              const std::vector<PropertyDef>& properties,
                                                              const std::string& graph_name) {
    auto _lease3 = resolveGraph(graph_name);
    auto* inst = _lease3.inst;
    auto label_id = co_await inst->async_meta->createEdgeLabel(name, properties);
    if (label_id == INVALID_EDGE_LABEL_ID) {
        EdgeLabelDef def;
        def.id = INVALID_EDGE_LABEL_ID;
        def.name = name;
        co_return def;
    }
    co_await inst->async_data->createEdgeLabel(label_id);

    EdgeLabelDef def;
    def.id = label_id;
    def.name = name;
    def.properties = properties;
    def.directed = true;
    co_return def;
}

folly::coro::Task<std::vector<EdgeLabelDef>> GraphService::listEdgeLabels(const std::string& graph_name) {
    auto _lease4 = resolveGraph(graph_name);
    auto* inst = _lease4.inst;
    auto labels = co_await inst->async_meta->listEdgeLabels();
    co_return labels;
}

folly::coro::Task<CypherExecutionContext>
GraphService::executeCypher(const std::string& query, const std::unordered_map<std::string, Value>& params,
                            const std::string& graph_name, compute::QueryCancel cancel, SessionRef existing_session) {
    // neo4j Browser commonly uses the default DB names `neo4j` / `system`; alias them
    // onto our single default graph. The alias applies to DDL interception too, so it
    // has to be resolved before the graph-scoped DESCRIBE family picks an instance.
    std::string resolved_graph = graph_name;
    if (resolved_graph == "neo4j" || resolved_graph == "system")
        resolved_graph = GraphManager::kDefaultGraphName;

    // Database DDL is intercepted before the normal Cypher pipeline.
    //
    // The instance passed here is the *selected* graph, which is what the DESCRIBE
    // family needs. Database-level statements (CREATE/DROP/SHOW DATABASE, USE) do not
    // read graph schema and resolve the default graph themselves inside the handler.
    // When the requested graph does not exist (harmless for database-level DDL, e.g.
    // `DROP DATABASE x` while x is already gone) we fall back to the default instance
    // instead of failing the statement.
    auto ddl_stmt = DatabaseDdlParser::tryParse(query);
    if (ddl_stmt.has_value()) {
        // 同样**持租约**（跨 co_await 存活于协程帧）⇒ DROP 不会在我们使用期间关闭连接。
        GraphLease ddl_lease;
        if (auto selected = gm_.acquireGraph(resolved_graph)) {
            ddl_lease = std::move(*selected);
        } else {
            ddl_lease = resolveGraph(GraphManager::kDefaultGraphName);
        }
        co_return co_await handleDatabaseDdl(*ddl_stmt, *ddl_lease.inst);
    }

    auto _lease5 = resolveGraph(resolved_graph);
    auto* inst = _lease5.inst;

    auto ctx = co_await inst->executor->prepareStream(query, params, std::move(cancel), existing_session);

    if (!ctx->error.empty()) {
        // 绑定/解析错误的原因分类写在消息里（"Binding failed; SyntaxError: ..."），
        // 在这里统一翻译成 Neo4j 状态码，而不是让每个前端各自猜。
        throw QueryException(classifyQueryErrorMessage(ctx->error), ctx->error);
    }

    auto labels = co_await inst->async_meta->listLabels();
    auto edge_labels = co_await inst->async_meta->listEdgeLabels();

    // 流在 executeCypher 返回后才被消费 ⇒ 把图租约交给 ctx 持有，直到流销毁 ✓
    ctx->graph_guard = std::move(_lease5.guard);

    CypherExecutionContext result;
    result.ctx = std::move(ctx);
    for (const auto& l : labels)
        result.label_defs[l.id] = l;
    for (const auto& el : edge_labels)
        result.edge_label_defs[el.id] = el;

    co_return result;
}

namespace {

std::string describeTxnFailure(const TxnOutcome& outcome) {
    return std::string("error_class=") + to_string(outcome.effective_error_class()) +
           ", wt_error=" + std::to_string(outcome.wt_error) + ", message=" + outcome.message;
}

} // namespace

folly::coro::Task<GraphService::BatchInsertVerticesOutcome>
GraphService::batchInsertVertices(const std::string& label_name, std::vector<BatchVertexEntry> entries,
                                  const std::string& graph_name) {
    auto _lease6 = resolveGraph(graph_name);
    auto* inst = _lease6.inst;

    // 批量写：一个会话、一个事务；读预检与写同事务（MVCC：跨事务写入不可见 ✓）
    if (!inst->session_pool)
        throw std::runtime_error("Graph has no session pool: " + graph_name);
    auto vertex_session = inst->session_pool->acquire();
    if (!vertex_session)
        throw std::runtime_error("Session pool exhausted: " + graph_name);
    GraphSession& session = **vertex_session;
    if (!session.begin_write())
        throw std::runtime_error("Failed to begin batch-insert transaction: " + graph_name);
    auto vertex_store = inst->async_data->for_session(session);
    IAsyncGraphDataStore& data = vertex_store;

    // 批量事务也必须在数据写入前固定 schema 版本：构建前的批量写会被 drain；
    // 构建后的批量写持有包含新索引的版本，由 applier 写 delta。
    const auto schema_version = inst->async_meta->schemaVersion();
    if (!schema_version.schema)
        throw std::runtime_error("No published schema for batch insert");
    ensureSchemaPin(session, schema_version, inst->schema_generations.get());

    auto label_it = schema_version.schema->label_name_to_id.find(label_name);
    if (label_it == schema_version.schema->label_name_to_id.end())
        throw std::runtime_error("Label not found: " + label_name);
    LabelId label_id = label_it->second;

    // 索引定义随标签定义一起取（主键索引查找与批量写入维护都要用）
    const auto& label_defs = schema_version.schema->labels;

    // 主键唯一索引：声明了主键却没建索引属于配置错误，直接报错
    auto pk_index_it = label_defs.find(label_id);
    std::optional<uint32_t> pk_index_id;
    if (pk_index_it != label_defs.end() && !pk_index_it->second.pk_prop_ids.empty()) {
        pk_index_id = findPrimaryIndexId(pk_index_it->second);
        if (!pk_index_id.has_value()) {
            throw std::runtime_error("Label '" + label_name +
                                     "' declares a primary key but has no matching unique index");
        }
    }

    // first-wins 预检：批内重复 + 已存在的主键值都跳过（不写顶点、不写索引条目）
    std::vector<size_t> keep;
    keep.reserve(entries.size());
    int32_t duplicate_pk = 0;
    std::unordered_set<std::string> seen_keys; // 批内已见主键（编码后，PropertyValue 通用）
    for (size_t i = 0; i < entries.size(); i++) {
        const auto& pk = entries[i].pk;
        if (pk.empty()) {
            keep.push_back(i);
            continue;
        }
        auto encoded = IndexKeyCodec::encodeSortableValues(pk);
        if (!seen_keys.insert(encoded).second) {
            ++duplicate_pk;
            continue;
        }
        if (pk_index_id.has_value()) {
            auto existing = co_await data.lookupVertexByPrimaryKey(*pk_index_id, pk);
            if (existing.has_value()) {
                ++duplicate_pk;
                continue;
            }
        }
        keep.push_back(i);
    }

    auto count = keep.size();
    VertexId start_vid = co_await inst->async_meta->nextVertexIdRange(count);

    std::vector<IAsyncGraphDataStore::BatchVertexEntry> batch_entries;
    batch_entries.reserve(count);
    for (size_t n = 0; n < count; n++) {
        const auto& src = entries[keep[n]];
        IAsyncGraphDataStore::BatchVertexEntry entry;
        entry.vid = start_vid + n;
        entry.label_props.emplace_back(label_id, Properties{});
        auto& props = entry.label_props.back().second;
        for (const auto& pv : src.props)
            props.push_back(std::optional<PropertyValue>(pv));

        for (const auto& extra_label : src.extra_labels) {
            if (extra_label == label_name)
                continue;
            auto extra_it = schema_version.schema->label_name_to_id.find(extra_label);
            if (extra_it == schema_version.schema->label_name_to_id.end()) {
                throw std::runtime_error("Label not found: " + extra_label);
            }
            entry.label_props.emplace_back(extra_it->second, Properties{});
        }
        batch_entries.push_back(std::move(entry));
    }

    {
        std::vector<uint32_t> touched_labels;
        touched_labels.reserve(batch_entries.size());
        for (const auto& entry : batch_entries) {
            for (const auto& lp : entry.label_props)
                touched_labels.push_back(lp.first);
        }
        co_await acquireLabelIndexAdmissions(session, data.indexRegistry(), touched_labels, /*is_edge=*/false);
    }
    co_await data.batchInsertVertices(std::move(batch_entries), label_defs);
    const TxnOutcome txn_outcome = session.commit();
    if (!txn_outcome.committed()) {
        if (txn_outcome.retryable_on_new_session())
            spdlog::warn("[graph_service] batchInsertVertices transaction failed (retryable): graph='{}' label='{}' {}",
                         graph_name, label_name, describeTxnFailure(txn_outcome));
        else
            spdlog::error("[graph_service] batchInsertVertices transaction failed: graph='{}' label='{}' {}",
                          graph_name, label_name, describeTxnFailure(txn_outcome));
        throw BatchImportException(txn_outcome.retryable_on_new_session(),
                                   to_string(txn_outcome.effective_error_class()), txn_outcome.wt_error,
                                   "Batch insert transaction failed: " + txn_outcome.message);
    }

    BatchInsertVerticesOutcome outcome;
    outcome.duplicate_pk = duplicate_pk;
    outcome.vertex_ids.reserve(count);
    for (size_t n = 0; n < count; n++)
        outcome.vertex_ids.push_back(start_vid + static_cast<VertexId>(n));
    co_return outcome;
}

folly::coro::Task<std::pair<int32_t, int32_t>> GraphService::batchInsertEdges(const std::string& edge_label_name,
                                                                              std::vector<BatchEdgeEntry> entries,
                                                                              const std::string& graph_name) {
    auto _lease7 = resolveGraph(graph_name);
    auto* inst = _lease7.inst;

    if (!inst->session_pool)
        throw std::runtime_error("Graph has no session pool: " + graph_name);
    auto edge_session = inst->session_pool->acquire();
    if (!edge_session)
        throw std::runtime_error("Session pool exhausted: " + graph_name);
    GraphSession& session = **edge_session;
    if (!session.begin_write())
        throw std::runtime_error("Failed to begin batch-insert transaction: " + graph_name);
    auto edge_store = inst->async_data->for_session(session);
    IAsyncGraphDataStore& data = edge_store;

    const auto schema_version = inst->async_meta->schemaVersion();
    if (!schema_version.schema)
        throw std::runtime_error("No published schema for batch edge insert");
    ensureSchemaPin(session, schema_version, inst->schema_generations.get());

    auto elabel_it = schema_version.schema->edge_label_name_to_id.find(edge_label_name);
    if (elabel_it == schema_version.schema->edge_label_name_to_id.end())
        throw std::runtime_error("EdgeLabel not found: " + edge_label_name);
    EdgeLabelId elabel_id = elabel_it->second;

    // 主键 → 索引：按「主键属性名」反查标签，支持 hint 标签未命中时的回退
    const auto& label_defs = schema_version.schema->labels;
    std::unordered_map<std::string, uint32_t> pk_index_by_label;
    std::unordered_map<std::string, std::vector<std::string>> pk_names_by_label;
    std::unordered_map<std::string, std::vector<LabelId>> labels_by_pk_name;
    for (const auto& [lid, l] : label_defs) {
        if (l.pk_prop_ids.empty())
            continue;
        std::vector<std::string> names;
        for (auto pid : l.pk_prop_ids) {
            if (pid < l.properties.size()) {
                names.push_back(l.properties[pid].name);
                labels_by_pk_name[l.properties[pid].name].push_back(l.id);
            }
        }
        if (names.empty())
            continue;
        auto idx_id = findPrimaryIndexId(l);
        if (idx_id.has_value())
            pk_index_by_label[l.name] = *idx_id;
        pk_names_by_label[l.name] = std::move(names);
    }

    auto resolve_endpoint = [&](const BatchEdgeEndpoint& ep) -> folly::coro::Task<std::optional<VertexId>> {
        if (!ep.valid())
            co_return std::nullopt;

        auto try_label = [&](const LabelDef& def) -> folly::coro::Task<std::optional<VertexId>> {
            auto idx_it = pk_index_by_label.find(def.name);
            if (idx_it == pk_index_by_label.end())
                co_return std::nullopt;
            if (ep.pk.size() != def.pk_prop_ids.size())
                co_return std::nullopt; // 元组长度不符：不做部分匹配
            co_return co_await data.lookupVertexByPrimaryKey(idx_it->second, ep.pk);
        };

        // 1) hint 标签
        auto hint = schema_version.schema->label_name_to_id.find(ep.label);
        if (hint != schema_version.schema->label_name_to_id.end()) {
            if (auto def_it = label_defs.find(hint->second); def_it != label_defs.end()) {
                if (auto vid = co_await try_label(def_it->second); vid.has_value())
                    co_return vid;
                spdlog::debug("[graph_service] endpoint not found on hinted label '{}', falling back", ep.label);
            }
        }
        // 2) 其它声明了同名主键的标签（按标签名排序，保证结果确定）
        std::vector<LabelId> candidates;
        for (const auto& [name, lids] : labels_by_pk_name) {
            (void)name;
            for (auto lid : lids) {
                auto it = label_defs.find(lid);
                if (it == label_defs.end())
                    continue;
                if (pk_names_by_label[it->second.name] == pk_names_by_label[ep.label])
                    candidates.push_back(lid);
            }
        }
        std::sort(candidates.begin(), candidates.end(), [&](LabelId a, LabelId b) {
            auto ia = label_defs.find(a);
            auto ib = label_defs.find(b);
            return ia != label_defs.end() && ib != label_defs.end() && ia->second.name < ib->second.name;
        });
        std::optional<VertexId> best;
        for (auto lid : candidates) {
            auto it = label_defs.find(lid);
            if (it == label_defs.end())
                continue;
            auto vid = co_await try_label(it->second);
            if (vid.has_value() && (!best.has_value() || *vid < *best))
                best = vid;
        }
        co_return best;
    };

    std::vector<IAsyncGraphDataStore::BatchEdgeEntry> batch_entries;
    batch_entries.reserve(entries.size());
    int32_t skipped = 0;
    for (size_t i = 0; i < entries.size(); i++) {
        auto src = co_await resolve_endpoint(entries[i].src);
        auto dst = co_await resolve_endpoint(entries[i].dst);
        if (!src.has_value() || !dst.has_value()) {
            ++skipped;
            continue;
        }
        IAsyncGraphDataStore::BatchEdgeEntry entry;
        entry.eid = 0; // 稍后统一分配
        entry.src_id = *src;
        entry.dst_id = *dst;
        for (const auto& pv : entries[i].props)
            entry.props.push_back(std::optional<PropertyValue>(pv));
        batch_entries.push_back(std::move(entry));
    }

    int32_t inserted_count = 0;
    if (!batch_entries.empty()) {
        EdgeId start_eid = co_await inst->async_meta->nextEdgeIdRange(batch_entries.size());
        for (size_t i = 0; i < batch_entries.size(); ++i)
            batch_entries[i].eid = start_eid + static_cast<EdgeId>(i);

        const auto& edge_label_defs = schema_version.schema->edge_labels;
        inserted_count = static_cast<int32_t>(batch_entries.size());
        co_await acquireLabelIndexAdmissions(session, data.indexRegistry(), {elabel_id}, /*is_edge=*/true);
        co_await data.batchInsertEdges(elabel_id, std::move(batch_entries), edge_label_defs);
    }

    const TxnOutcome txn_outcome = session.commit();
    if (!txn_outcome.committed()) {
        if (txn_outcome.retryable_on_new_session())
            spdlog::warn("[graph_service] batchInsertEdges transaction failed (retryable): graph='{}' label='{}' {}",
                         graph_name, edge_label_name, describeTxnFailure(txn_outcome));
        else
            spdlog::error("[graph_service] batchInsertEdges transaction failed: graph='{}' label='{}' {}", graph_name,
                          edge_label_name, describeTxnFailure(txn_outcome));
        throw BatchImportException(txn_outcome.retryable_on_new_session(),
                                   to_string(txn_outcome.effective_error_class()), txn_outcome.wt_error,
                                   "Batch edge-insert transaction failed: " + txn_outcome.message);
    }
    co_return std::make_pair(inserted_count, skipped);
}

folly::coro::Task<CypherExecutionContext> GraphService::handleDatabaseDdl(const DatabaseDdlStatement& stmt,
                                                                          GraphInstance& instance) {
    CypherExecutionContext result;
    auto ctx = std::make_shared<compute::StreamContext>(instance.async_meta->schemaPtr());
    Schema columns;
    std::vector<Row> rows;

    // Database-level statements below are answered from the default graph regardless
    // of which graph the session selected, so they keep resolving it themselves. The
    // DESCRIBE family is graph-scoped and reads `instance.async_meta` directly.
    switch (stmt.type) {
    case DatabaseDdlStatement::USE_GRAPH: {
        result.switched_database = stmt.name;
        spdlog::info("[service] switched to database: {}", stmt.name);
        columns = {"current_database"};
        Row row;
        row.push_back(std::string(stmt.name));
        rows.push_back(std::move(row));
        break;
    }
    case DatabaseDdlStatement::CREATE_DATABASE: {
        auto entry = gm_.createGraph(stmt.name);
        spdlog::info("[service] created database: {}", stmt.name);
        columns = {"result"};
        Row row;
        row.push_back(std::string("Database created: " + stmt.name));
        rows.push_back(std::move(row));
        break;
    }
    case DatabaseDdlStatement::DROP_DATABASE: {
        bool ok = false;
        std::string error_msg;
        try {
            ok = gm_.dropGraph(stmt.name);
        } catch (const std::exception& e) {
            error_msg = e.what();
        }
        spdlog::info("[service] dropped database: {} (success={})", stmt.name, ok);
        columns = {"result"};
        Row row;
        if (ok) {
            row.push_back(std::string("Database dropped: " + stmt.name));
        } else {
            row.push_back(
                std::string("Failed to drop database: " + stmt.name + (error_msg.empty() ? "" : " - " + error_msg)));
        }
        rows.push_back(std::move(row));
        break;
    }
    case DatabaseDdlStatement::SHOW_DATABASES: {
        auto graphs = gm_.listGraphs();
        if (stmt.yield_all) {
            // Neo4j Browser 5+ uses `SHOW DATABASES YIELD *` and validates the
            // full SHOW DATABASES record shape.
            columns = {
                "name",          "type",          "aliases", "access",  "address", "role",         "requestedStatus",
                "currentStatus", "statusMessage", "error",   "default", "home",    "constituents", "defaultLanguage",
                "writer"};
            for (auto& g : graphs) {
                bool is_default = g.name == "default";
                Row row;
                row.push_back(std::string(g.name));
                row.push_back(std::string("standard"));
                row.push_back(Value(mk<ListValue>()));
                row.push_back(std::string("READ_WRITE"));
                row.push_back(std::string("localhost:17687"));
                row.push_back(Value{});
                row.push_back(std::string("online"));
                row.push_back(std::string("online"));
                row.push_back(std::string(""));
                row.push_back(std::string(""));
                row.push_back(bool(is_default));
                row.push_back(bool(is_default));
                row.push_back(Value(mk<ListValue>()));
                row.push_back(std::string(""));
                row.push_back(bool(false));
                rows.push_back(std::move(row));
            }
        } else {
            columns = {"name", "status", "type", "current", "currentStatus"};
            for (auto& g : graphs) {
                Row row;
                row.push_back(std::string(g.name));
                row.push_back(std::string("online"));
                row.push_back(std::string("standard"));
                row.push_back(bool(g.name == "default")); // current — tracks the session default
                row.push_back(std::string("online"));
                rows.push_back(std::move(row));
            }
        }
        break;
    }
    case DatabaseDdlStatement::SHOW_DATABASE: {
        auto graphs = gm_.listGraphs();
        columns = {"name", "status", "type", "current", "currentStatus"};
        for (auto& g : graphs) {
            if (g.name != stmt.name)
                continue;
            Row row;
            row.push_back(std::string(g.name));
            row.push_back(std::string("online"));
            row.push_back(std::string("standard"));
            row.push_back(bool(false));
            row.push_back(std::string("online"));
            rows.push_back(std::move(row));
            break;
        }
        break;
    }
    case DatabaseDdlStatement::SHOW_CURRENT_USER: {
        columns = {"user", "roles", "passwordChangeRequired", "suspended", "home"};
        Row row;
        row.push_back(std::string("neo4j"));
        row.push_back(Value(mk<ListValue>(catalogStringList({"PUBLIC"}))));
        row.push_back(bool(false));
        row.push_back(bool(false));
        row.push_back(Value{});
        rows.push_back(std::move(row));
        break;
    }
    case DatabaseDdlStatement::SHOW_PROCEDURES: {
        columns = {"name",   "signature",           "description",      "mode", "admin", "worksOnSystem",
                   "option", "argumentDescription", "returnDescription"};
        for (const auto& entry : builtinProcedureShowEntries()) {
            Row row;
            row.push_back(std::string(entry.name));
            row.push_back(std::string(entry.signature));
            row.push_back(std::string(entry.description));
            row.push_back(std::string("READ"));
            row.push_back(bool(false));
            row.push_back(bool(false));
            row.push_back(Value(mk<MapValue>()));
            row.push_back(Value(mk<ListValue>()));
            row.push_back(std::string(""));
            rows.push_back(std::move(row));
        }
        break;
    }
    case DatabaseDdlStatement::SHOW_FUNCTIONS: {
        columns = {"name",     "signature", "description",         "aggregating",
                   "category", "isBuiltIn", "argumentDescription", "returnDescription"};
        function::FunctionRegistry registry;
        auto defs = registry.listFunctions();
        defs.erase(std::remove_if(defs.begin(), defs.end(), [](const auto& def) { return def.name.starts_with("__"); }),
                   defs.end());
        std::sort(defs.begin(), defs.end(), [](const auto& a, const auto& b) {
            if (a.name != b.name)
                return a.name < b.name;
            return catalogFunctionSignature(a) < catalogFunctionSignature(b);
        });
        for (const auto& def : defs) {
            ListValue args;
            for (size_t i = 0; i < def.arg_types.size(); ++i) {
                MapValue arg;
                arg.entries.push_back({"name", ValueStorage{Value{std::string{"input"} + std::to_string(i)}}});
                arg.entries.push_back({"description", ValueStorage{Value{std::string{}}}});
                arg.entries.push_back({"type", ValueStorage{Value{catalogTypeName(def.arg_types[i])}}});
                args.elements.push_back({ValueStorage{Value(mk<MapValue>(std::move(arg)))}});
            }

            Row row;
            row.push_back(def.name);
            row.push_back(catalogFunctionSignature(def));
            row.push_back(std::string(def.is_aggregate ? "Aggregate function" : "Scalar function"));
            row.push_back(bool(def.is_aggregate));
            row.push_back(std::string(def.is_aggregate ? "Aggregate" : "Scalar"));
            row.push_back(bool(true));
            row.push_back(Value(mk<ListValue>(std::move(args))));
            row.push_back(catalogTypeName(def.return_type));
            rows.push_back(std::move(row));
        }
        break;
    }
    case DatabaseDdlStatement::SHOW_VECTOR_INDEXES: {
        columns = {"id",         "name",          "state",      "populationPercent", "type",
                   "entityType", "labelsOrTypes", "properties", "indexProvider",     "owningConstraint",
                   "lastRead",   "readCount",     "options"};
        break;
    }
    // ── DESCRIBE family: graph-scoped schema introspection ──
    //
    // Unlike the SHOW statements above, these read the *selected* graph and they do
    // NOT filter out the anonymous label: seeing the fields of unlabeled nodes is the
    // point. `anonymous` distinguishes it, so the internal name stays legible.
    // `CALL db.labels()` keeps filtering it out -- a documented divergence.
    case DatabaseDdlStatement::DESCRIBE_LABELS: {
        columns = {"name", "anonymous"};
        auto labels = co_await instance.async_meta->listLabels();
        std::sort(labels.begin(), labels.end(), [](const LabelDef& a, const LabelDef& b) { return a.name < b.name; });
        for (const auto& label : labels) {
            Row row;
            row.push_back(std::string(label.name));
            row.push_back(bool(label.name == kAnonLabelName));
            rows.push_back(std::move(row));
        }
        break;
    }
    case DatabaseDdlStatement::DESCRIBE_RELATIONSHIPS: {
        columns = {"relationshipType"};
        auto edge_labels = co_await instance.async_meta->listEdgeLabels();
        std::vector<std::string> names;
        names.reserve(edge_labels.size());
        for (const auto& edge_label : edge_labels)
            names.push_back(edge_label.name);
        std::sort(names.begin(), names.end());
        for (const auto& name : names) {
            Row row;
            row.push_back(name);
            rows.push_back(std::move(row));
        }
        break;
    }
    case DatabaseDdlStatement::DESCRIBE_LABEL: {
        // `propertyType` is singular and a plain STRING: a declared field has exactly
        // one PropertyType. (The procedures keep the plural LIST form because that is
        // neo4j's shape; DESCRIBE is our own surface and has no such constraint.)
        columns = {"label", "propertyName", "propertyType"};
        auto labels = co_await instance.async_meta->listLabels();
        for (auto& label : labels) {
            if (label.name != stmt.name)
                continue;
            std::sort(label.properties.begin(), label.properties.end(),
                      [](const PropertyDef& a, const PropertyDef& b) { return a.name < b.name; });
            for (const auto& prop : label.properties) {
                Row row;
                row.push_back(std::string(label.name));
                row.push_back(prop.name);
                row.push_back(propertyTypeName(prop.type));
                rows.push_back(std::move(row));
            }
            break; // names are unique; no second label can match
        }
        break;
    }
    case DatabaseDdlStatement::DESCRIBE_RELATIONSHIP: {
        columns = {"relType", "propertyName", "propertyType"};
        auto edge_labels = co_await instance.async_meta->listEdgeLabels();
        for (auto& edge_label : edge_labels) {
            if (edge_label.name != stmt.name)
                continue;
            std::sort(edge_label.properties.begin(), edge_label.properties.end(),
                      [](const PropertyDef& a, const PropertyDef& b) { return a.name < b.name; });
            for (const auto& prop : edge_label.properties) {
                Row row;
                row.push_back(std::string(edge_label.name));
                row.push_back(prop.name);
                row.push_back(propertyTypeName(prop.type));
                rows.push_back(std::move(row));
            }
            break;
        }
        break;
    }
    }

    ctx->columns = std::move(columns);
    ctx->gen = compute::wrapRowsToChunkGenerator(std::move(rows));
    result.ctx = std::move(ctx);
    co_return result;
}

} // namespace service
} // namespace eugraph
