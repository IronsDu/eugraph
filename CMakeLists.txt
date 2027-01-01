cmake_minimum_required(VERSION 3.25)

project(eugraph C CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "RelWithDebInfo")
endif()

# MSVC compatibility: UTF-8 source/execution charset, suppress Windows min/max
# and CRT deprecation macros, and allow large translation units (generated
# parser / optimizer tests). Linux builds are unaffected.
if(MSVC)
    add_compile_definitions(_CRT_SECURE_NO_WARNINGS NOMINMAX WIN32_LEAN_AND_MEAN)
    add_compile_options(/utf-8 /bigobj)
    # Windows executables default to a 1 MiB thread stack; deeply recursive
    # plans (e.g. generated CREATE/MATCH lists) overflow it. Reserve 32 MiB for
    # every MSVC executable; Linux/macOS are unchanged.
    add_link_options(/STACK:33554432)
endif()

# Options
option(EUGRAPH_BUILD_TESTS "Build unit tests" ON)
option(EUGRAPH_ENABLE_BENCHMARK "Build benchmark targets" OFF)
option(EUGRAPH_ENABLE_CCACHE "Enable ccache for faster rebuilds" OFF)
option(EUGRAPH_UNITY_BUILD "Enable unity builds to reduce compilation time" OFF)
option(ENABLE_COVERAGE "Enable code coverage instrumentation" OFF)
option(EUGRAPH_ENABLE_WEB_CONSOLE "Embed the EuGraph web console" ON)
# Where storage calls run (see IoScheduler::DispatchMode and
# docs/benchmark/ldbc-snb-concurrency.md §9):
#   pool   - dedicated storage IO pool (historical two-executor design);
#   inline - synchronously on the query's compute thread;
#   same   - posted to the same compute pool (default: the caller is freed while
#            the storage call runs, and both phases share one capacity pool);
# Session control (BEGIN/COMMIT/ROLLBACK) always uses the IO pool so a commit
# fsync cannot occupy a query slot.
set(EUGRAPH_STORAGE_DISPATCH_MODE "same" CACHE STRING
    "Where storage data calls run: pool | inline | same")
string(TOLOWER "${EUGRAPH_STORAGE_DISPATCH_MODE}" _eugraph_storage_mode)
if(NOT _eugraph_storage_mode MATCHES "^(pool|inline|same)$")
    message(FATAL_ERROR
        "EUGRAPH_STORAGE_DISPATCH_MODE must be pool, inline or same (got '${EUGRAPH_STORAGE_DISPATCH_MODE}')")
endif()
string(TOUPPER "${_eugraph_storage_mode}" _eugraph_storage_mode_upper)
add_compile_definitions(EUGRAPH_STORAGE_DISPATCH_MODE_${_eugraph_storage_mode_upper}=1)
message(STATUS "storage dispatch mode: ${_eugraph_storage_mode}")
set(EUGRAPH_WEB_DIST "${PROJECT_SOURCE_DIR}/web/dist" CACHE PATH
    "Directory containing the built web console assets (committed to the repository)")

if(ENABLE_COVERAGE)
    add_compile_options(--coverage)
    add_link_options(--coverage)
endif()

# clang 不会自动链接 libatomic：fbthrift/fizz 里的 std::atomic<T>::compare_exchange_weak
# 会被降低成对 __atomic_compare_exchange 的调用（GCC 会自动带上 libatomic）。
# 这里刻意挂在 CMAKE_CXX_STANDARD_LIBRARIES 上：它追加在链接行的最后（所有目标库之后），
# 既能解析 __atomic_*，又不像 target_link_libraries(atomic) 那样参与 CMake 的依赖遍历 ——
# 库顺序一旦被改变，GNU ld 的单遍扫描就会漏掉后置库引用的符号（实测会把 libfolly.a 排到
# eugraph_* 之前，于是 EuGraphService/bolt_server/eugraph_handler 里的 folly/thrift
# 协程符号 undefined）。
# macOS 除外：libSystem 已提供需要的原子操作，且不存在 libatomic 这个库
# （`clang++ -latomic` 会直接 ld: library 'atomic' not found）。
if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT APPLE AND NOT WIN32)
    set(CMAKE_CXX_STANDARD_LIBRARIES "${CMAKE_CXX_STANDARD_LIBRARIES} -latomic")
endif()

# ccache support
if(EUGRAPH_ENABLE_CCACHE)
    find_program(CCACHE_PROGRAM ccache)
    if(CCACHE_PROGRAM)
        message(STATUS "ccache found: ${CCACHE_PROGRAM}")
        set(CMAKE_CXX_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
        set(CMAKE_C_COMPILER_LAUNCHER "${CCACHE_PROGRAM}")
    else()
        message(WARNING "ccache requested but not found")
    endif()
endif()

# Dependencies
find_package(Threads REQUIRED)
find_package(spdlog CONFIG REQUIRED)
find_package(GTest CONFIG REQUIRED)
find_package(lz4 CONFIG REQUIRED)
find_package(ZLIB REQUIRED)
find_package(zstd CONFIG REQUIRED)
find_package(antlr4-runtime CONFIG REQUIRED)
find_package(args CONFIG REQUIRED)
find_package(folly CONFIG REQUIRED)
find_package(FBThrift CONFIG REQUIRED)
find_package(nlohmann_json CONFIG REQUIRED)

# ==================== Process allocator ====================
# tcmalloc (gperftools) is the default allocator. Concurrent query execution is
# allocation-heavy and glibc malloc costs a measurable share of throughput at
# low concurrency: on SF1 with the official LDBC driver, 2-thread complex-only
# throughput 2.77 -> 2.89 op/s with tcmalloc (same binary, LD_PRELOAD A/B), and
# Python c7 at 2 clients 237.9 -> 259.8 qps. It is a link-time replacement
# (no code changes) applied to every executable defined below: server, shell,
# loader and the test binaries.
#
# Disable with -DEUGRAPH_WITH_TCMALLOC=OFF. Sanitizer builds (-fsanitize=...)
# disable it automatically: ASan owns malloc/free and must not be overridden.
# Requires gperftools (libtcmalloc_minimal); when it is absent the build warns
# and continues without it.
option(EUGRAPH_WITH_TCMALLOC "Link tcmalloc (gperftools) as the process allocator" ON)
if(EUGRAPH_WITH_TCMALLOC AND WIN32)
    message(STATUS "tcmalloc: disabled on Windows")
elseif(EUGRAPH_WITH_TCMALLOC)
    set(EUGRAPH_SANITIZER_BUILD OFF)
    foreach(_eugraph_flags CMAKE_CXX_FLAGS CMAKE_C_FLAGS CMAKE_EXE_LINKER_FLAGS CMAKE_MODULE_LINKER_FLAGS)
        if("${${_eugraph_flags}}" MATCHES "-fsanitize=")
            set(EUGRAPH_SANITIZER_BUILD ON)
        endif()
    endforeach()
    if(EUGRAPH_SANITIZER_BUILD)
        message(STATUS "tcmalloc: disabled (sanitizer build owns malloc/free)")
    else()
        find_library(TCMALLOC_LIBRARY NAMES tcmalloc_minimal tcmalloc)
        if(TCMALLOC_LIBRARY)
            message(STATUS "tcmalloc: ${TCMALLOC_LIBRARY}")
            add_library(eugraph_tcmalloc INTERFACE)
            target_link_libraries(eugraph_tcmalloc INTERFACE "${TCMALLOC_LIBRARY}")
            target_compile_definitions(eugraph_tcmalloc INTERFACE EUGRAPH_WITH_TCMALLOC=1)
            # Directory-scoped: applies to every executable/library defined below
            # in this directory, which is what "the whole project uses it" needs.
            link_libraries(eugraph_tcmalloc)
        else()
            message(WARNING
                "tcmalloc not found (install gperftools / libtcmalloc-minimal); building without it. "
                "Pass -DEUGRAPH_WITH_TCMALLOC=OFF to silence this warning.")
        endif()
    endif()
endif()

if(EUGRAPH_ENABLE_WEB_CONSOLE)
    find_package(Drogon CONFIG REQUIRED)
    find_package(Python3 COMPONENTS Interpreter REQUIRED)
endif()

# WiredTiger: build as independent CMake project via ExternalProject.
# This avoids CMAKE_SOURCE_DIR conflicts from WiredTiger's internal scripts.
include(ExternalProject)
include(GNUInstallDirs)
set(WT_INSTALL_DIR "${CMAKE_BINARY_DIR}/wiredtiger-install")
if(WIN32)
    set(WT_LIB "${WT_INSTALL_DIR}/${CMAKE_INSTALL_LIBDIR}/wiredtiger.lib")
else()
    set(WT_LIB "${WT_INSTALL_DIR}/${CMAKE_INSTALL_LIBDIR}/libwiredtiger.a")
endif()
set(WT_WARNING_FLAGS "")
if(NOT MSVC)
    set(WT_WARNING_FLAGS "-Wno-error")
endif()
set(WT_CMAKE_EXTRA_ARGS "")
set(WT_PATCH_EXTRA_ARGS "")
if(WIN32)
    list(APPEND WT_CMAKE_EXTRA_ARGS
        "-G" "${CMAKE_GENERATOR}"
        "-DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
        "-DWT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
    )
    list(APPEND WT_PATCH_EXTRA_ARGS
        "-DWT_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
    )
endif()

ExternalProject_Add(wiredtiger_ext
    SOURCE_DIR "${PROJECT_SOURCE_DIR}/third_party/wiredtiger"
    INSTALL_DIR "${WT_INSTALL_DIR}"
    # Comment out benchmark/example/test subdirectories before configure.
    # Done in a CMake script (not sed): GNU/BSD sed disagree on `-i` and block
    # syntax, and `;` inside an ExternalProject argument is a CMake list separator.
    PATCH_COMMAND ${CMAKE_COMMAND}
        -DWT_SOURCE_DIR=<SOURCE_DIR>
        ${WT_PATCH_EXTRA_ARGS}
        -P "${PROJECT_SOURCE_DIR}/scripts/patch-wiredtiger.cmake"
    CMAKE_ARGS
        -DCMAKE_INSTALL_PREFIX=<INSTALL_DIR>
        -DCMAKE_INSTALL_LIBDIR=${CMAKE_INSTALL_LIBDIR}
        -DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}
        -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
        -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}
        -DCMAKE_C_COMPILER_LAUNCHER=${CMAKE_C_COMPILER_LAUNCHER}
        -DCMAKE_CXX_COMPILER_LAUNCHER=${CMAKE_CXX_COMPILER_LAUNCHER}
        -DCMAKE_C_FLAGS=${WT_WARNING_FLAGS}
        -DCMAKE_CXX_FLAGS=${WT_WARNING_FLAGS}
        ${WT_CMAKE_EXTRA_ARGS}
        # Python bindings need SWIG and are not used here; on hosts where a
        # Python3 development install is detected WiredTiger would otherwise
        # require SWIG during configure (macOS Homebrew Python does).
        -DENABLE_PYTHON=OFF
        -DENABLE_STATIC=ON
        -DENABLE_SHARED=OFF
        -DENABLE_STRICT=OFF
    BUILD_BYPRODUCTS
        "${WT_LIB}"
)

# Ensure include dir exists at configure time for CMake validation
file(MAKE_DIRECTORY "${WT_INSTALL_DIR}/include")

# Library target (WiredTiger multi-table backend)
add_library(eugraph_lib STATIC
    src/common/types/temporal_value.cpp
    src/storage/stats/stats_journal.cpp
    src/storage/stats/stats_snapshot.cpp
    src/common/types/query_error.cpp
    src/storage/kv/key_codec.cpp
    src/storage/kv/value_codec.cpp
    src/storage/kv/index_key_codec.cpp
    src/storage/stats/graph_stats_store.cpp
    src/storage/wt_cursor.cpp
    src/storage/wt_session.cpp
    src/storage/wt_table_ops.cpp
    src/storage/schema_ddl.cpp
    src/storage/data/sync_graph_data_store.cpp
    src/storage/index/index_build_service.cpp
    src/storage/meta/sync_graph_meta_store.cpp
    src/storage/meta/meta_codec.cpp
    src/storage/catalog/catalog_store.cpp
)

target_include_directories(eugraph_lib PUBLIC
    "${PROJECT_SOURCE_DIR}/src"
    "${WT_INSTALL_DIR}/include"
)

target_link_libraries(eugraph_lib PUBLIC
    "${WT_LIB}"
    lz4::lz4
    ZLIB::ZLIB
    zstd::libzstd
    spdlog::spdlog
    Threads::Threads
)

add_dependencies(eugraph_lib wiredtiger_ext)

# Apple's libc++ does not implement the C++20 time zone database, so
# temporal_value.cpp falls back to CoreFoundation's system tzdata for named
# timezones. Public: consumers of the static library need the framework too.
if(APPLE)
    find_library(COREFOUNDATION_FRAMEWORK CoreFoundation REQUIRED)
    target_link_libraries(eugraph_lib PUBLIC "${COREFOUNDATION_FRAMEWORK}")
endif()

# Index builder needs folly coro + eugraph_lib; keep it in a storage-level target
# so storage code does not get compiled as part of the query engine.
add_library(eugraph_index STATIC
    src/storage/index/index_builder.cpp
    src/storage/index/index_runtime_registry.cpp
)
target_include_directories(eugraph_index PUBLIC
    "${PROJECT_SOURCE_DIR}/src"
    "${WT_INSTALL_DIR}/include"
)
target_link_libraries(eugraph_index PUBLIC
    eugraph_lib
    Folly::folly
    Folly::folly_deps
    spdlog::spdlog
)
add_dependencies(eugraph_index wiredtiger_ext)

# ==================== Compute Service (Cypher Parser + Query Engine) ====================

# Pre-generated ANTLR4 C++ sources (committed to repo, no Java build dependency)
set(ANTLR_GENERATED_DIR "${PROJECT_SOURCE_DIR}/src/query/parser/generated/grammar")
set(ANTLR_GENERATED_SOURCES
    "${ANTLR_GENERATED_DIR}/CypherLexer.cpp"
    "${ANTLR_GENERATED_DIR}/CypherParser.cpp"
    "${ANTLR_GENERATED_DIR}/CypherParserBaseVisitor.cpp"
    "${ANTLR_GENERATED_DIR}/CypherParserVisitor.cpp"
)

add_library(eugraph_compute STATIC
    ${ANTLR_GENERATED_SOURCES}
    src/query/parser/cypher_parser.cpp
    src/query/parser/database_ddl_parser.cpp
    src/query/parser/index_ddl_parser.cpp
)

target_include_directories(eugraph_compute PUBLIC
    "${PROJECT_SOURCE_DIR}/src"
    "${ANTLR_GENERATED_DIR}"
)

target_link_libraries(eugraph_compute PUBLIC
    antlr4_static
    spdlog::spdlog
)

# ==================== Metadata Service ====================

add_library(eugraph_metadata STATIC
    src/storage/meta/async_graph_meta_store.cpp
)

target_include_directories(eugraph_metadata PUBLIC
    "${PROJECT_SOURCE_DIR}/src"
)

target_link_libraries(eugraph_metadata PUBLIC
    eugraph_lib
    Folly::folly
    nlohmann_json::nlohmann_json
    spdlog::spdlog
)

# ==================== Query Engine (Logical Plan + Physical Plan + Executor) ====================

add_library(eugraph_query_engine STATIC
    src/query/catalog/catalog.cpp
    src/query/planner/binder/bind_binary_op.cpp
    src/query/planner/binder/bind_unary_op.cpp
    src/query/evaluator/columnar_kernels.cpp
    src/query/function/function_registry.cpp
    src/query/planner/binder/binder.cpp
    src/query/planner/binder/bind_call.cpp
    src/query/planner/binder/bind_match.cpp
    src/query/planner/binder/pattern/pattern_graph.cpp
    src/query/planner/binder/pattern/pattern_legality_analyzer.cpp
    src/query/planner/binder/bind_return.cpp
    src/query/planner/binder/bind_mutation.cpp
    src/query/planner/binder/bind_merge.cpp
    src/query/planner/binder/bind_expression.cpp
    src/query/planner/binder/bind_pattern.cpp
    src/query/planner/column_resolver.cpp
    src/query/evaluator/expression_evaluator.cpp
    src/query/evaluator/expr/eval_unary_op.cpp
    src/query/evaluator/expr/eval_column_ref.cpp
    src/query/evaluator/expr/eval_list.cpp
    src/query/evaluator/expr/eval_label_cast.cpp
    src/query/evaluator/expr/eval_binary_op.cpp
    src/query/evaluator/expr/eval_property.cpp
    src/query/evaluator/expr/eval_prefetch.cpp
    src/query/evaluator/expr/eval_function_call.cpp
    src/query/evaluator/expr/eval_quantifier.cpp
    src/query/evaluator/expr/eval_case.cpp
    src/query/evaluator/expr/eval_map.cpp
    src/query/evaluator/expr/eval_subscript.cpp
    src/query/evaluator/expr/eval_slice.cpp
    src/query/evaluator/expr/eval_list_comprehension.cpp
    src/query/evaluator/expr/eval_reduce.cpp
    src/query/physical_plan/memory/memory_tracker.cpp
    src/query/physical_plan/spill/spill_context.cpp
    src/query/physical_plan/spill/spill_memory_manager.cpp
    src/query/physical_plan/spill/spill_records.cpp
    src/query/physical_plan/spill/runtime_value_codec.cpp
    src/query/physical_plan/spill/external_sorter.cpp
    src/query/physical_plan/spill/spillable_row_store.cpp
    src/query/physical_plan/operator/edge_index_scan_physical_op.cpp
    src/query/physical_plan/operator/projection_extract_physical_op.cpp
    src/query/physical_plan/operator/late_materialize_physical_op.cpp
    src/query/physical_plan/operator/materialize_physical_op.cpp
    src/query/physical_plan/operator/correlated_vertex_probe_physical_op.cpp
    src/query/physical_plan/operator/aggregate_physical_op.cpp
    src/query/physical_plan/operator/all_node_scan_physical_op.cpp
    src/query/physical_plan/operator/apply_physical_op.cpp
    src/query/physical_plan/operator/index_scan_values_physical_op.cpp
    src/query/physical_plan/operator/alter_edge_label_physical_op.cpp
    src/query/physical_plan/operator/create_edge_label_physical_op.cpp
    src/query/physical_plan/operator/create_edge_physical_op.cpp
    src/query/physical_plan/operator/create_node_physical_op.cpp
    src/query/physical_plan/operator/call_physical_op.cpp
    src/query/physical_plan/operator/correlated_source_physical_op.cpp
    src/query/physical_plan/operator/cross_product_physical_op.cpp
    src/query/physical_plan/operator/distinct_physical_op.cpp
    src/query/physical_plan/operator/expand_physical_op.cpp
    src/query/physical_plan/operator/filter_physical_op.cpp
    src/query/physical_plan/operator/dynamic_index_join_physical_op.cpp
    src/query/physical_plan/operator/hash_join_physical_op.cpp
    src/query/physical_plan/operator/index_scan_physical_op.cpp
    src/query/physical_plan/operator/label_scan_physical_op.cpp
    src/query/physical_plan/operator/limit_physical_op.cpp
    src/query/physical_plan/operator/left_join_physical_op.cpp
    src/query/physical_plan/operator/shortest_path_physical_op.cpp
    src/query/physical_plan/operator/varlen_expand_physical_op.cpp
    src/query/physical_plan/operator/path_build_physical_op.cpp
    src/query/physical_plan/operator/path_count_physical_op.cpp
    src/query/physical_plan/operator/project_physical_op.cpp
    src/query/physical_plan/operator/delete_physical_op.cpp
    src/query/physical_plan/operator/remove_physical_op.cpp
    src/query/physical_plan/operator/semi_join_physical_op.cpp
    src/query/physical_plan/operator/pattern_comprehension_apply_physical_op.cpp
    src/query/physical_plan/operator/pattern_comprehension_fork_physical_op.cpp
    src/query/physical_plan/operator/set_physical_op.cpp
    src/query/physical_plan/operator/singleton_physical_op.cpp
    src/query/physical_plan/operator/skip_physical_op.cpp
    src/query/physical_plan/operator/sort_physical_op.cpp
    src/query/physical_plan/operator/topn_physical_op.cpp
    src/query/physical_plan/operator/union_physical_op.cpp
    src/query/physical_plan/operator/foreach_physical_op.cpp
    src/query/physical_plan/operator/unwind_physical_op.cpp
    src/query/physical_plan/operator/merge_physical_op.cpp
    src/query/physical_plan/operator/path_element_property_read_physical_op.cpp
    src/query/physical_plan/physical_operator_base.cpp
    src/query/physical_plan/planner/physical_planner.cpp
    src/query/physical_plan/planner/plan_helpers.cpp
    src/query/physical_plan/planner/projection_extract.cpp
    src/query/physical_plan/planner/chosen_plan_materialization.cpp
    src/query/physical_plan/planner/index_join_lowering.cpp
    src/query/physical_plan/planner/plan_operator_dispatch.cpp
    src/query/physical_plan/planner/plan_scan_operators.cpp
    src/query/physical_plan/planner/plan_expand_operators.cpp
    src/query/physical_plan/planner/plan_join_operators.cpp
    src/query/physical_plan/planner/plan_projection_operators.cpp
    src/query/physical_plan/planner/plan_endpoint_ref.cpp
    src/query/physical_plan/planner/plan_dml_operators.cpp
    src/query/physical_plan/planner/plan_misc_operators.cpp
    src/query/physical_plan/planner/bound_expression_debug.cpp
    src/query/physical_plan/explain/explain.cpp
    src/query/physical_plan/explain/explain_symbols.cpp
    src/query/physical_plan/explain/label_order.cpp
    src/query/executor/query_executor.cpp
    src/query/optimizer/analysis/order_analysis.cpp
    src/query/optimizer/analysis/endpoint_ref.cpp
    src/query/optimizer/analysis/physical_properties.cpp
    src/query/optimizer/framework/memo.cpp
    src/query/optimizer/extraction/slot_resolution.cpp
    src/query/optimizer/extraction/endpoint_ref_plan.cpp
    src/query/optimizer/extraction/requirement_collection.cpp
    src/query/optimizer/extraction/pe_plan_builder.cpp
    src/query/optimizer/extraction/materialization_boundary.cpp
    src/query/optimizer/extraction/requirement_normalization.cpp
    src/query/optimizer/extraction/endpoint_hoist_plan.cpp
    src/query/lowering/slot_lowering.cpp
    src/query/lowering/endpoint_hoist_lowering.cpp
    src/query/optimizer/framework/opt_rule.cpp
    src/query/optimizer/framework/task.cpp
    src/query/optimizer/query_optimizer.cpp
    src/query/optimizer/framework/cost_model.cpp
    src/query/optimizer/framework/physical_expr.cpp
    src/query/optimizer/logical_model/log_prop_deriver.cpp
    src/query/optimizer/logical_model/logical_op_registry.cpp
    src/query/optimizer/logical_model/operator_clone.cpp
    src/query/optimizer/logical_model/operator_hash.cpp
    src/query/optimizer/logical_model/operator_eq.cpp
    src/query/optimizer/analysis/index_condition.cpp
    src/query/optimizer/analysis/requirement_collector.cpp
    src/query/optimizer/analysis/property_demand.cpp
    src/query/optimizer/analysis/plan_analysis.cpp
    src/query/optimizer/analysis/plan_refs.cpp
    src/query/optimizer/analysis/slot_validation.cpp
    src/query/optimizer/analysis/expand_strategy.cpp
    src/query/optimizer/analysis/expand_predicate_pushdown.cpp
    src/query/optimizer/analysis/label_predicate.cpp
    src/query/optimizer/analysis/varlen_or_conditions.cpp
    src/query/optimizer/analysis/varlen_direction.cpp
    src/query/optimizer/analysis/varlen_path_predicate.cpp
    src/query/optimizer/analysis/varlen_endpoint_distinct.cpp
    src/query/optimizer/analysis/varlen_endpoint_prune.cpp
    src/query/optimizer/analysis/fixed_path_count.cpp
    src/query/optimizer/analysis/fixed_chain_direction.cpp
    src/query/optimizer/analysis/topn_boundary.cpp
    src/query/optimizer/analysis/topn_boundary_capability.cpp
    src/query/optimizer/analysis/endpoint_hoist.cpp
    src/query/optimizer/analysis/exists_probe.cpp
    src/query/optimizer/extraction/slot_representation.cpp
    src/query/optimizer/analysis/slot_refs.cpp
    src/query/optimizer/rules/logical/filter_pushdown.cpp
    src/query/optimizer/rules/logical/generate_index_scan.cpp
    src/query/optimizer/rules/logical/generate_index_join.cpp
    src/query/optimizer/rules/logical/generate_bound_dst_join.cpp
    src/query/optimizer/rules/logical/generate_shared_anchor_expand.cpp
    src/query/optimizer/rules/logical/generate_fixed_chain_destination_anchor.cpp
    src/query/optimizer/rules/logical/generate_index_probe.cpp
    src/query/optimizer/rules/logical/generate_ordered_probe.cpp
    src/query/optimizer/rules/logical/resolve_index_probe.cpp
    src/query/optimizer/rules/logical/prune_expand_edge_labels.cpp
    src/query/optimizer/rules/logical/prune_varlen_or_filters.cpp
    src/query/optimizer/rules/logical/push_varlen_path_node_filter.cpp
    src/query/optimizer/rules/logical/split_varlen_or_by_index.cpp
    src/query/optimizer/rules/logical/generate_reverse_varlen.cpp
    src/query/optimizer/rules/logical/edge_uniqueness_pushdown.cpp
    src/query/optimizer/rules/logical/decorrelate_left_join_count.cpp
    src/query/optimizer/rules/logical/path_count_fusion.cpp
    src/query/optimizer/rules/logical/join_commute.cpp
    src/query/optimizer/rules/logical/pattern_comprehension_shared_prefix.cpp
    src/query/optimizer/rules/logical/join_associate.cpp
    src/query/optimizer/normalization/plan_normalizations.cpp
    src/query/optimizer/rules/physical/impl_rules.cpp
)

target_include_directories(eugraph_query_engine PUBLIC
    "${PROJECT_SOURCE_DIR}/src"
    "${ANTLR_GENERATED_DIR}"
)

target_link_libraries(eugraph_query_engine PUBLIC
    eugraph_compute
    eugraph_lib
    eugraph_index
    Folly::folly
    Folly::folly_deps
    spdlog::spdlog
)

if(EUGRAPH_UNITY_BUILD)
    set_target_properties(eugraph_query_engine PROPERTIES
        UNITY_BUILD ON
        UNITY_BUILD_BATCH_SIZE 8
    )
endif()

# ==================== Thrift Generated Code ====================

set(GEN_CPP2_DIR "${PROJECT_SOURCE_DIR}/src/service/thrift/gen-cpp2")

add_library(eugraph_thrift STATIC
    ${GEN_CPP2_DIR}/eugraph_types.cpp
    ${GEN_CPP2_DIR}/eugraph_data.cpp
    ${GEN_CPP2_DIR}/eugraph_constants.cpp
    ${GEN_CPP2_DIR}/eugraph_metadata.cpp
    ${GEN_CPP2_DIR}/eugraph_types_binary.cpp
    ${GEN_CPP2_DIR}/eugraph_types_compact.cpp
    ${GEN_CPP2_DIR}/EuGraphService.cpp
    ${GEN_CPP2_DIR}/EuGraphServiceAsyncClient.cpp
    ${GEN_CPP2_DIR}/EuGraphService_processmap_binary.cpp
    ${GEN_CPP2_DIR}/EuGraphService_processmap_compact.cpp
)

target_include_directories(eugraph_thrift PUBLIC
    "${PROJECT_SOURCE_DIR}/src"
)

# Disable warnings for thrift-generated code
if(MSVC)
    target_compile_options(eugraph_thrift PRIVATE /w)
else()
    target_compile_options(eugraph_thrift PRIVATE -w)
endif()

target_link_libraries(eugraph_thrift PUBLIC
    FBThrift::thriftcpp2
    FBThrift::async
    Folly::folly
)

# ==================== Bolt Protocol (Neo4j protocol support) ====================

add_library(eugraph_bolt STATIC
    src/service/bolt/packstream/encoder.cpp
    src/service/bolt/packstream/decoder.cpp
    src/service/bolt/bolt_session.cpp
    src/service/bolt/bolt_value_mapping.cpp
    src/service/bolt/bolt_server.cpp
    src/service/bolt/websocket.cpp
    src/service/bolt/ws_origin.cpp
)

target_include_directories(eugraph_bolt PUBLIC
    "${PROJECT_SOURCE_DIR}/src"
)

target_link_libraries(eugraph_bolt PUBLIC
    eugraph_query_engine
    eugraph_shell_lib
    Folly::folly
    Folly::folly_deps
    spdlog::spdlog
)

# ==================== Web Console (embedded HTTP assets) ====================

if(EUGRAPH_ENABLE_WEB_CONSOLE)
    if(NOT EXISTS "${EUGRAPH_WEB_DIST}/index.html")
        message(FATAL_ERROR
            "web/dist/index.html is missing. Run ./scripts/build-web.sh and commit web/dist, "
            "or configure with -DEUGRAPH_ENABLE_WEB_CONSOLE=OFF.")
    endif()

    # Vite emits content-hashed filenames, so the set of files changes whenever
    # the frontend changes. CONFIGURE_DEPENDS re-globs at build time and
    # add_custom_command's DEPENDS catches content changes of existing files.
    file(GLOB_RECURSE EUGRAPH_WEB_DIST_FILES CONFIGURE_DEPENDS "${EUGRAPH_WEB_DIST}/*")
    list(LENGTH EUGRAPH_WEB_DIST_FILES EUGRAPH_WEB_DIST_FILE_COUNT)
    if(EUGRAPH_WEB_DIST_FILE_COUNT EQUAL 0)
        message(FATAL_ERROR "web/dist contains no files; run ./scripts/build-web.sh")
    endif()

    find_package(Threads REQUIRED)
    set(EUGRAPH_WEB_ASSETS_CPP "${CMAKE_CURRENT_BINARY_DIR}/web_generated/web_assets.generated.cpp")
    add_custom_command(
        OUTPUT "${EUGRAPH_WEB_ASSETS_CPP}"
        COMMAND "${Python3_EXECUTABLE}" "${PROJECT_SOURCE_DIR}/scripts/gen_web_assets.py"
                --input "${EUGRAPH_WEB_DIST}" --output "${EUGRAPH_WEB_ASSETS_CPP}"
        DEPENDS ${EUGRAPH_WEB_DIST_FILES} "${PROJECT_SOURCE_DIR}/scripts/gen_web_assets.py"
        COMMENT "Embedding ${EUGRAPH_WEB_DIST_FILE_COUNT} web assets"
        VERBATIM)
    set_source_files_properties("${EUGRAPH_WEB_ASSETS_CPP}" PROPERTIES GENERATED TRUE)

    add_library(eugraph_web STATIC
        src/service/web/web_asset.cpp
        src/service/web/web_router.cpp
        src/service/web/web_console.cpp
        "${EUGRAPH_WEB_ASSETS_CPP}"
    )

    target_include_directories(eugraph_web PUBLIC
        "${PROJECT_SOURCE_DIR}/src"
    )

    target_link_libraries(eugraph_web PUBLIC
        Drogon::Drogon
        nlohmann_json::nlohmann_json
        ZLIB::ZLIB
        Threads::Threads
        spdlog::spdlog
    )
    if(WIN32)
        target_link_libraries(eugraph_web PUBLIC ws2_32)
    endif()

    message(STATUS "Web console: embedding ${EUGRAPH_WEB_DIST_FILE_COUNT} assets from ${EUGRAPH_WEB_DIST}")
endif()

# ==================== Thrift formatting (shared by shell & TCK) ====================

add_library(eugraph_thrift_fmt STATIC
    src/service/thrift/result_format.cpp
)

target_include_directories(eugraph_thrift_fmt PUBLIC
    "${PROJECT_SOURCE_DIR}/src"
)

target_link_libraries(eugraph_thrift_fmt PUBLIC
    eugraph_thrift
)

# ==================== Shell (REPL) ====================

if(WIN32)
    set(EUGRAPH_LINENOISE_SOURCE third_party/linenoise/linenoise_win32.c)
else()
    set(EUGRAPH_LINENOISE_SOURCE third_party/linenoise/linenoise.c)
endif()

add_library(eugraph_shell_lib STATIC
    src/program/shell/shell_repl.cpp
    src/program/shell/rpc_client.cpp
    src/service/thrift/eugraph_handler.cpp
    src/service/graph_service.cpp
    src/graph/graph_manager.cpp
    ${EUGRAPH_LINENOISE_SOURCE}
)

target_include_directories(eugraph_shell_lib PUBLIC
    "${PROJECT_SOURCE_DIR}/src"
    "${PROJECT_SOURCE_DIR}/third_party/linenoise"
)

target_link_libraries(eugraph_shell_lib PUBLIC
    eugraph_query_engine
    eugraph_metadata
    eugraph_thrift
    eugraph_thrift_fmt
    Folly::folly
    Folly::folly_deps
    spdlog::spdlog
)

# ==================== Server + Shell executables ====================

add_library(eugraph_server_config STATIC
    src/program/server/server_config.cpp
)

target_include_directories(eugraph_server_config PUBLIC
    "${PROJECT_SOURCE_DIR}/src"
)

target_link_libraries(eugraph_server_config PUBLIC
    taywee::args
    nlohmann_json::nlohmann_json
    spdlog::spdlog
)

if(EUGRAPH_ENABLE_WEB_CONSOLE)
    target_compile_definitions(eugraph_server_config PRIVATE EUGRAPH_ENABLE_WEB_CONSOLE=1)
endif()

add_executable(eugraph-server
    src/program/server/eugraph_server_main.cpp
)

target_include_directories(eugraph-server PRIVATE
    "${PROJECT_SOURCE_DIR}/src"
    "${WT_INSTALL_DIR}/include"
)

target_link_libraries(eugraph-server PRIVATE
    taywee::args
    eugraph_server_config
    eugraph_shell_lib
    eugraph_bolt
    eugraph_query_engine
    eugraph_metadata
    eugraph_thrift
    Folly::folly
    Folly::folly_deps
    spdlog::spdlog
    ${CMAKE_DL_LIBS}
)

if(EUGRAPH_ENABLE_WEB_CONSOLE)
    target_link_libraries(eugraph-server PRIVATE eugraph_web)
    target_compile_definitions(eugraph-server PRIVATE EUGRAPH_ENABLE_WEB_CONSOLE=1)
endif()

add_dependencies(eugraph-server wiredtiger_ext)

add_executable(eugraph-shell
    src/program/shell/shell_main.cpp
)

target_include_directories(eugraph-shell PRIVATE
    "${PROJECT_SOURCE_DIR}/src"
)

target_link_libraries(eugraph-shell PRIVATE
    taywee::args
    eugraph_shell_lib
    ${CMAKE_DL_LIBS}
)

# ==================== CSV Loader ====================

add_library(eugraph_loader_lib STATIC
    src/program/loader/csv_loader.cpp
    src/program/loader/csv_reader.cpp
    src/program/loader/loader_progress.cpp
    src/program/shell/rpc_client.cpp
)

target_include_directories(eugraph_loader_lib PUBLIC
    "${PROJECT_SOURCE_DIR}/src"
)

# 预扫描计数用的 vendored 头文件（third_party/csv/csv.h，BSD-3）；只在 csv_reader.cpp 内部使用
target_include_directories(eugraph_loader_lib PRIVATE
    "${PROJECT_SOURCE_DIR}/third_party/csv"
)

target_link_libraries(eugraph_loader_lib PUBLIC
    eugraph_thrift
    # loader 复用 query engine 的查询/解析能力（时序解析器在 eugraph_lib 中）。
    eugraph_query_engine
    eugraph_lib
    nlohmann_json::nlohmann_json
    Folly::folly
    Folly::folly_deps
    spdlog::spdlog
)

add_executable(eugraph-loader
    src/program/loader/loader_main.cpp
)

target_include_directories(eugraph-loader PRIVATE
    "${PROJECT_SOURCE_DIR}/src"
)

target_link_libraries(eugraph-loader PRIVATE
    taywee::args
    eugraph_loader_lib
    ${CMAKE_DL_LIBS}
)

# Test targets
if(EUGRAPH_BUILD_TESTS)
    enable_testing()

    # Main test suite (KeyCodec, ValueCodec, GraphStore with WT backend)
    add_executable(eugraph_tests
        tests/test_key_codec.cpp
        tests/test_value_codec.cpp
        tests/test_graph_store_wt.cpp
        tests/test_storage_op_metrics.cpp
    )

    target_include_directories(eugraph_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(eugraph_tests PRIVATE
        eugraph_lib
        GTest::gtest
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    add_dependencies(eugraph_tests wiredtiger_ext)

    include(GoogleTest)
    gtest_add_tests(TARGET eugraph_tests)
    # 单元测试：NUMA 拓扑解析与节点归属（纯函数，无需 libnuma / NUMA 硬件）
    # 会话池 / 事务结局（纯逻辑，不依赖 WiredTiger ⇒ 可用假句柄单测 ✓）
    add_executable(session_pool_tests
        tests/test_session_pool.cpp
        tests/test_txn_controller.cpp
        tests/test_graph_session.cpp
        tests/test_session_lease.cpp
        tests/test_cursor_provider.cpp
    )
    target_include_directories(session_pool_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        "${WT_INSTALL_DIR}/include")
    target_link_libraries(session_pool_tests PRIVATE spdlog::spdlog)
    target_link_libraries(session_pool_tests PRIVATE eugraph_lib GTest::gtest GTest::gtest_main spdlog::spdlog Threads::Threads)
    gtest_add_tests(TARGET session_pool_tests)

    add_executable(graph_session_pool_tests tests/test_graph_session_pool.cpp)
    target_include_directories(graph_session_pool_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(graph_session_pool_tests PRIVATE
        eugraph_lib GTest::gtest GTest::gtest_main spdlog::spdlog Threads::Threads)
    gtest_add_tests(TARGET graph_session_pool_tests)


    add_executable(wt_connection_store_tests tests/test_wt_connection_store.cpp)
    target_include_directories(wt_connection_store_tests PRIVATE
        ${CMAKE_SOURCE_DIR}/src
        "${WT_INSTALL_DIR}/include")
    target_link_libraries(wt_connection_store_tests PRIVATE
        eugraph_lib GTest::gtest GTest::gtest_main spdlog::spdlog Threads::Threads)
    gtest_add_tests(TARGET wt_connection_store_tests)

    add_executable(numa_topology_tests tests/common/numa_topology_test.cpp)
    target_include_directories(numa_topology_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
    add_test(NAME numa_topology_tests COMMAND numa_topology_tests)

    # IoScheduler: storage calls must actually run on the IO executor and the
    # caller coroutine must resume on its own executor (compute/IO separation).
    add_executable(io_scheduler_tests tests/test_io_scheduler.cpp)
    target_include_directories(io_scheduler_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(io_scheduler_tests PRIVATE
        eugraph_lib Folly::folly Folly::folly_deps
        GTest::gtest GTest::gtest_main Threads::Threads)
    gtest_add_tests(TARGET io_scheduler_tests)

    # Thrift stream hop: operator generator runs on compute, consumer stays on
    # the network IO executor (fbthrift handler/stream thread).
    add_executable(query_stream_hop_tests tests/test_query_stream_hop.cpp)
    target_include_directories(query_stream_hop_tests PRIVATE ${CMAKE_SOURCE_DIR}/src)
    target_link_libraries(query_stream_hop_tests PRIVATE
        eugraph_query_engine Folly::folly Folly::folly_deps
        GTest::gtest GTest::gtest_main Threads::Threads)
    gtest_add_tests(TARGET query_stream_hop_tests)


    # WiredTiger raw API tests
    add_executable(wt_tests
        tests/test_wiredtiger.cpp
    )

    target_include_directories(wt_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(wt_tests PRIVATE
        "${WT_LIB}"
        GTest::gtest
        GTest::gtest_main
        Threads::Threads
        ${CMAKE_DL_LIBS}
    )

    add_dependencies(wt_tests wiredtiger_ext)
    gtest_add_tests(TARGET wt_tests)

    # Cypher parser tests
    add_executable(cypher_parser_tests
        tests/test_cypher_parser.cpp
    )

    target_include_directories(cypher_parser_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${ANTLR_GENERATED_DIR}"
    )

    target_link_libraries(cypher_parser_tests PRIVATE
        eugraph_compute
        GTest::gtest
        GTest::gtest_main
    )

    gtest_add_tests(TARGET cypher_parser_tests)

    # Query executor end-to-end tests
    add_executable(query_executor_tests
        tests/test_query_executor.cpp
        tests/test_pattern_legality_analyzer.cpp
    )

    target_include_directories(query_executor_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(query_executor_tests PRIVATE
        eugraph_query_engine
        eugraph_metadata
        eugraph_server_config
        Folly::folly
        Folly::folly_deps
        GTest::gtest
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    add_dependencies(query_executor_tests wiredtiger_ext)
    gtest_add_tests(TARGET query_executor_tests)

    # Server startup configuration: JSON schema, env/cli precedence and validation.
    add_executable(server_config_tests
        tests/test_server_config.cpp
    )

    target_include_directories(server_config_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
    )

    target_link_libraries(server_config_tests PRIVATE
        eugraph_server_config
        GTest::gtest
        GTest::gtest_main
        spdlog::spdlog
    )

    gtest_add_tests(TARGET server_config_tests)

    # MemoryTracker accounting primitive (no storage/WiredTiger needed).
    add_executable(memory_tracker_tests
        tests/test_memory_tracker.cpp
    )

    target_include_directories(memory_tracker_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
    )

    target_link_libraries(memory_tracker_tests PRIVATE
        eugraph_query_engine
        Folly::folly
        Folly::folly_deps
        GTest::gtest
        GTest::gtest_main
    )

    gtest_add_tests(TARGET memory_tracker_tests)

    # Spill codec / SpillContext / record framing tests.
    add_executable(spill_tests
        tests/test_spill.cpp
    )

    target_include_directories(spill_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
    )

    target_link_libraries(spill_tests PRIVATE
        eugraph_query_engine
        Folly::folly
        Folly::folly_deps
        GTest::gtest
        GTest::gtest_main
    )

    gtest_add_tests(TARGET spill_tests)

    # Portable 128-bit integer arithmetic (MSVC two-limb implementation and
    # native __int128 on GCC/Clang).
    add_executable(int128_tests
        tests/test_int128.cpp
    )

    target_include_directories(int128_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
    )

    target_link_libraries(int128_tests PRIVATE
        GTest::gtest
        GTest::gtest_main
    )

    gtest_add_tests(TARGET int128_tests)

    # Verify the WiredTiger source patch is idempotent across Debug/Release and
    # migrates checkouts produced by the old Debug-only rewrite.
    add_test(NAME wiredtiger_patch_idempotence
             COMMAND ${CMAKE_COMMAND}
                     "-DWT_SOURCE_DIR=${PROJECT_SOURCE_DIR}/third_party/wiredtiger"
                     "-DPATCH_SCRIPT=${PROJECT_SOURCE_DIR}/scripts/patch-wiredtiger.cmake"
                     "-DTEST_WORK_DIR=${CMAKE_CURRENT_BINARY_DIR}/wiredtiger_patch_test"
                     -P "${PROJECT_SOURCE_DIR}/tests/test_wiredtiger_patch.cmake")

    # Exercise the opt-in [io-trace] statement log path (StreamContext destructor,
    # dispatch counter/summary). The normal gtest run keeps EUGRAPH_IO_TRACE unset.
    add_test(NAME io_trace_logging
             COMMAND query_executor_tests --gtest_filter=QueryExecutorTest.ShortestPathEndpointPropertiesTriggerPrefetch --gtest_brief=1)
    set_tests_properties(io_trace_logging PROPERTIES ENVIRONMENT "EUGRAPH_IO_TRACE=1")

    # Exercise the opt-in [op-trace] operator timing/row-count path.
    add_test(NAME op_trace_logging
             COMMAND query_executor_tests --gtest_filter=QueryExecutorTest.ShortestPathEndpointPropertiesTriggerPrefetch --gtest_brief=1)
    set_tests_properties(op_trace_logging PROPERTIES ENVIRONMENT "EUGRAPH_OP_TRACE=1")

    # Typed expression evaluator tests
    add_executable(evaluator_typed_tests
        tests/test_evaluator_typed.cpp
    )

    target_include_directories(evaluator_typed_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
    )

    target_link_libraries(evaluator_typed_tests PRIVATE
        eugraph_query_engine
        Folly::folly
        GTest::gtest
        GTest::gtest_main
    )

    gtest_add_tests(TARGET evaluator_typed_tests)

    # Optimizer tests
    add_executable(optimizer_tests
        tests/test_optimizer.cpp
    )

    target_include_directories(optimizer_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(optimizer_tests PRIVATE
        eugraph_query_engine
        eugraph_metadata
        Folly::folly
        Folly::folly_deps
        GTest::gtest
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    add_dependencies(optimizer_tests wiredtiger_ext)
    gtest_add_tests(TARGET optimizer_tests)

    # Topology type tests (Phase A of the topology/semantic split refactor)
    add_executable(topology_types_tests
        tests/test_topology_types.cpp
    )

    target_include_directories(topology_types_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
    )

    target_link_libraries(topology_types_tests PRIVATE
        eugraph_query_engine
        Folly::folly
        Folly::folly_deps
        GTest::gtest
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    gtest_add_tests(TARGET topology_types_tests)

    # Columnar storage (DataChunk / Column / ColumnBuffer) tests
    add_executable(data_chunk_tests
        tests/test_data_chunk.cpp
    )

    target_include_directories(data_chunk_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
    )

    target_link_libraries(data_chunk_tests PRIVATE
        eugraph_query_engine
        Folly::folly
        Folly::folly_deps
        GTest::gtest
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    gtest_add_tests(TARGET data_chunk_tests)

    # Metadata service tests
    add_executable(metadata_tests
        tests/test_metadata_service.cpp
    )

    target_include_directories(metadata_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(metadata_tests PRIVATE
        eugraph_metadata
        Folly::folly
        Folly::folly_deps
        GTest::gtest
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    add_dependencies(metadata_tests wiredtiger_ext)
    gtest_add_tests(TARGET metadata_tests)

    # RPC integration tests (handler + thrift types)
    add_executable(rpc_integration_tests
        tests/test_rpc_integration.cpp
    )

    target_include_directories(rpc_integration_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(rpc_integration_tests PRIVATE
        eugraph_shell_lib
        eugraph_query_engine
        eugraph_metadata
        eugraph_thrift
        Folly::folly
        Folly::folly_deps
        GTest::gtest
        ${CMAKE_DL_LIBS}
    )
    # Bolt handshake and WebSocket rejection coverage runs on all platforms;
    # Windows also covers Bolt/Thrift lifecycle and real-process graceful shutdown.
    target_link_libraries(rpc_integration_tests PRIVATE eugraph_bolt)
    if(WIN32)
        target_link_libraries(rpc_integration_tests PRIVATE ws2_32)
        add_dependencies(rpc_integration_tests eugraph-server)
    endif()

    add_dependencies(rpc_integration_tests wiredtiger_ext)
    gtest_add_tests(TARGET rpc_integration_tests)

    # Restart persistence tests (data survives store close/reopen)
    add_executable(restart_persistence_tests
        tests/test_restart_persistence.cpp
    )

    target_include_directories(restart_persistence_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(restart_persistence_tests PRIVATE
        eugraph_query_engine
        eugraph_metadata
        Folly::folly
        Folly::folly_deps
        GTest::gtest
        ${CMAKE_DL_LIBS}
    )

    add_dependencies(restart_persistence_tests wiredtiger_ext)
    gtest_add_tests(TARGET restart_persistence_tests)

    # Index key codec + metadata codec tests
    add_executable(index_codec_tests
        tests/test_index_key_codec.cpp
    )

    target_include_directories(index_codec_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(index_codec_tests PRIVATE
        eugraph_lib
        GTest::gtest
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    add_dependencies(index_codec_tests wiredtiger_ext)
    gtest_add_tests(TARGET index_codec_tests)

    # Index runtime model / admission protocol (pure unit tests, no WT data)
    add_executable(bench_hash_join
        tests/bench_hash_join.cpp
    )

    target_include_directories(bench_hash_join PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${PROJECT_SOURCE_DIR}/tests"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(bench_hash_join PRIVATE
        eugraph_query_engine
        eugraph_metadata
        Folly::folly
        Folly::folly_deps
        GTest::gtest
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )
    add_dependencies(bench_hash_join wiredtiger_ext)

    add_executable(graph_stats_tests
        tests/test_graph_stats.cpp
    )

    target_include_directories(graph_stats_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(graph_stats_tests PRIVATE
        eugraph_lib
        GTest::gtest
        GTest::gtest_main
        Threads::Threads
    )

    gtest_add_tests(TARGET graph_stats_tests)

    add_executable(index_runtime_tests
        tests/test_index_runtime.cpp
    )

    target_include_directories(index_runtime_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(index_runtime_tests PRIVATE
        eugraph_lib
        eugraph_index
        GTest::gtest
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    add_dependencies(index_runtime_tests wiredtiger_ext)
    gtest_add_tests(TARGET index_runtime_tests)

    # Index write router (pure unit tests, no WT data)
    add_executable(index_write_router_tests
        tests/test_index_write_router.cpp
    )

    target_include_directories(index_write_router_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(index_write_router_tests PRIVATE
        eugraph_lib
        eugraph_index
        GTest::gtest
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    add_dependencies(index_write_router_tests wiredtiger_ext)
    gtest_add_tests(TARGET index_write_router_tests)

    # Index write applier (routes to delta/index; real WT tables + real GraphSession)
    add_executable(index_write_applier_tests
        tests/test_index_write_applier.cpp
    )

    target_include_directories(index_write_applier_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${PROJECT_SOURCE_DIR}/tests"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(index_write_applier_tests PRIVATE
        eugraph_lib
        eugraph_metadata
        eugraph_query_engine
        GTest::gtest
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    add_dependencies(index_write_applier_tests wiredtiger_ext)
    gtest_add_tests(TARGET index_write_applier_tests)

    # Index build service (queue/threads/cancel/shutdown; no WT data)
    add_executable(index_build_service_tests
        tests/test_index_build_service.cpp
    )

    target_include_directories(index_build_service_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(index_build_service_tests PRIVATE
        eugraph_lib
        GTest::gtest
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    add_dependencies(index_build_service_tests wiredtiger_ext)
    gtest_add_tests(TARGET index_build_service_tests)

    # Index store integration tests
    add_executable(index_store_tests
        tests/test_index_store.cpp
    )

    target_include_directories(index_store_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(index_store_tests PRIVATE
        eugraph_lib
        GTest::gtest
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    add_dependencies(index_store_tests wiredtiger_ext)
    gtest_add_tests(TARGET index_store_tests)

    # Index E2E tests (meta + data + query engine integration)
    add_executable(index_e2e_tests
        tests/test_index_e2e.cpp
    )

    target_include_directories(index_e2e_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(index_e2e_tests PRIVATE
        eugraph_query_engine
        eugraph_metadata
        Folly::folly
        Folly::folly_deps
        GTest::gtest
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    add_dependencies(index_e2e_tests wiredtiger_ext)
    gtest_add_tests(TARGET index_e2e_tests)

    # CSV Loader unit tests (no server needed)
    add_executable(csv_reader_tests
        tests/test_csv_reader.cpp
    )

    target_include_directories(csv_reader_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
    )

    target_link_libraries(csv_reader_tests PRIVATE
        eugraph_loader_lib
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    gtest_add_tests(TARGET csv_reader_tests)

    # CSV Loader progress / plan formatting unit tests (no server needed)
    add_executable(loader_progress_tests
        tests/test_loader_progress.cpp
    )

    target_include_directories(loader_progress_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
    )

    target_link_libraries(loader_progress_tests PRIVATE
        eugraph_loader_lib
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    gtest_add_tests(TARGET loader_progress_tests)

    # CSV Loader integration tests
    add_executable(loader_integration_tests
        tests/test_loader_integration.cpp
    )

    target_include_directories(loader_integration_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(loader_integration_tests PRIVATE
        eugraph_loader_lib
        eugraph_compute
        eugraph_shell_lib
        eugraph_query_engine
        eugraph_metadata
        eugraph_thrift
        Folly::folly
        Folly::folly_deps
        GTest::gtest
        ${CMAKE_DL_LIBS}
    )

    add_dependencies(loader_integration_tests wiredtiger_ext)
    gtest_add_tests(TARGET loader_integration_tests TEST_LIST LOADER_E2E_TEST_NAMES)

    # 该夹具（tests/test_loader_integration.cpp）**刻意不析构**内嵌的 ThriftServer：它把
    # ThriftServer 的 thread manager 换成了自己的 IO 线程池，「析构」与「先 stop() 再析构」
    # 两种写法实测都会卡在 join 上（见该文件 TearDown 的注释）。它泄漏的是**一个事件循环线程
    # 及其运行时**：这类分配只在该线程存活时可达，所以 CI（detect_leaks=1:halt_on_error=1）
    # 会报成 56 字节直接泄漏，而本地常因线程尚存而报不出。
    # 注意：把 server_.release() 的指针存进全局容器**解决不了**（试过）——可达的是那个对象，
    # 不是被泄漏线程的运行时。
    # 因此只对本目标关掉泄漏检测，其余目标照旧；**根治**是查清那个 thread manager 的关闭顺序，
    # 修好后删掉这一行。
    set_tests_properties(${LOADER_E2E_TEST_NAMES} PROPERTIES ENVIRONMENT "ASAN_OPTIONS=detect_leaks=0")

    # Catalog + GraphManager tests
    add_executable(catalog_tests
        tests/test_catalog_and_graph_manager.cpp
    )

    target_include_directories(catalog_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(catalog_tests PRIVATE
        eugraph_shell_lib
        eugraph_query_engine
        eugraph_metadata
        eugraph_thrift
        Folly::folly
        Folly::folly_deps
        GTest::gtest
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    add_dependencies(catalog_tests wiredtiger_ext)
    gtest_add_tests(TARGET catalog_tests)

    # Database DDL tests (parser + GraphService integration)
    add_executable(database_ddl_tests
        tests/test_database_ddl.cpp
    )

    target_include_directories(database_ddl_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(database_ddl_tests PRIVATE
        eugraph_shell_lib
        eugraph_query_engine
        eugraph_metadata
        eugraph_thrift
        Folly::folly
        Folly::folly_deps
        GTest::gtest
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    add_dependencies(database_ddl_tests wiredtiger_ext)
    gtest_add_tests(TARGET database_ddl_tests)

    # Vertex serialization tests
    add_executable(vertex_serialization_tests
        tests/test_vertex_serialization.cpp
    )

    target_include_directories(vertex_serialization_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
        "${WT_INSTALL_DIR}/include"
    )

    target_link_libraries(vertex_serialization_tests PRIVATE
        eugraph_shell_lib
        eugraph_query_engine
        eugraph_metadata
        eugraph_thrift
        Folly::folly
        Folly::folly_deps
        GTest::gtest
        GTest::gtest_main
        ${CMAKE_DL_LIBS}
    )

    add_dependencies(vertex_serialization_tests wiredtiger_ext)
    gtest_add_tests(TARGET vertex_serialization_tests)

    # PackStream codec tests
    add_executable(packstream_tests
        tests/test_packstream.cpp
    )

    target_include_directories(packstream_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
    )

    target_link_libraries(packstream_tests PRIVATE
        eugraph_bolt
        GTest::gtest
        GTest::gtest_main
    )

    gtest_add_tests(TARGET packstream_tests)

    # Bolt value mapping tests
    add_executable(bolt_values_tests
        tests/test_bolt_values.cpp
    )

    target_include_directories(bolt_values_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
    )

    target_link_libraries(bolt_values_tests PRIVATE
        eugraph_bolt
        GTest::gtest
        GTest::gtest_main
    )

    gtest_add_tests(TARGET bolt_values_tests)

    # Web console routing (pure logic; the Drogon adapter is covered by the
    # integration test below).
    if(EUGRAPH_ENABLE_WEB_CONSOLE)
        add_executable(web_router_tests
            tests/test_web_router.cpp
        )

        target_include_directories(web_router_tests PRIVATE
            "${PROJECT_SOURCE_DIR}/src"
        )

        target_link_libraries(web_router_tests PRIVATE
            eugraph_web
            GTest::gtest
            GTest::gtest_main
        )

        gtest_add_tests(TARGET web_router_tests)
    endif()

    # WebSocket Origin / handshake parsing.
    add_executable(ws_origin_tests
        tests/test_ws_origin.cpp
    )

    target_include_directories(ws_origin_tests PRIVATE
        "${PROJECT_SOURCE_DIR}/src"
    )

    target_link_libraries(ws_origin_tests PRIVATE
        eugraph_bolt
        GTest::gtest
        GTest::gtest_main
    )

    gtest_add_tests(TARGET ws_origin_tests)

    # TCK tests (Cucumber BDD for openCypher TCK) — requires eugraph-server built
    if(NOT DEFINED SKIP_TCK_TESTS AND NOT WIN32)
        add_subdirectory(tests/tck)
    endif()

    # Bolt Python driver integration tests — requires eugraph-server, neo4j, pytest
    if(NOT DEFINED SKIP_BOLT_INTEGRATION_TESTS AND NOT WIN32)
        find_program(PYTEST_EXECUTABLE pytest)
        if(PYTEST_EXECUTABLE)
            set(BOLT_PYTHON_TEST_SCRIPT "${PROJECT_SOURCE_DIR}/tests/bolt/test_python_driver_matrix.py")
            add_test(NAME bolt_python_driver_integration_tests
                COMMAND bash "${PROJECT_SOURCE_DIR}/scripts/run-bolt-python-tests.sh"
                    "$<TARGET_FILE:eugraph-server>"
                    "${PYTEST_EXECUTABLE}"
                    "${BOLT_PYTHON_TEST_SCRIPT}"
                WORKING_DIRECTORY "${PROJECT_BINARY_DIR}"
            )
            set_tests_properties(bolt_python_driver_integration_tests PROPERTIES
                    RESOURCE_LOCK "bolt_driver_port" # 三个驱动测试**互斥串行**：固定端口组不再互相踩
                TIMEOUT 600
                LABELS "bolt;integration;python"
                ENVIRONMENT "BOLT_PORT=17690;THRIFT_PORT=19090"
            )

            # Bolt Java driver integration test — requires eugraph-server, a JDK,
            # and the official neo4j-java-driver jars (e.g. from cypher-shell).
            find_program(JAVA_EXECUTABLE java)
            # **不要钉死小版本**：CI 与本机镜像里的驱动版本会漂移（曾因 5.28.14 vs 5.28.15
            # 导致该测试**静默不被注册**）。先在提示目录按 glob 取任意 5.28.x；
            # 也可用 -DNEO4J_JAVA_DRIVER_JAR=<path> 显式指定；都找不到才回落到固定名。
            if(NOT NEO4J_JAVA_DRIVER_JAR)
                file(GLOB NEO4J_JAVA_DRIVER_JAR_CANDIDATES
                    /usr/share/cypher-shell/lib/neo4j-java-driver-5.28.*.jar
                    /usr/share/neo4j/lib/neo4j-java-driver-5.28.*.jar)
                list(SORT NEO4J_JAVA_DRIVER_JAR_CANDIDATES)
                list(LENGTH NEO4J_JAVA_DRIVER_JAR_CANDIDATES _neo4j_jar_n)
                if(_neo4j_jar_n GREATER 0)
                    list(GET NEO4J_JAVA_DRIVER_JAR_CANDIDATES -1 NEO4J_JAVA_DRIVER_JAR)
                    message(STATUS "neo4j-java-driver jar: ${NEO4J_JAVA_DRIVER_JAR}")
                endif()
            endif()
            if(NOT NEO4J_JAVA_DRIVER_JAR)
                find_file(NEO4J_JAVA_DRIVER_JAR
                    NAMES neo4j-java-driver-5.28.14.jar
                    HINTS /usr/share/cypher-shell/lib /usr/share/neo4j/lib)
            endif()
            if(JAVA_EXECUTABLE AND NEO4J_JAVA_DRIVER_JAR)
                get_filename_component(NEO4J_JAVA_DRIVER_LIB_DIR "${NEO4J_JAVA_DRIVER_JAR}" DIRECTORY)
                set(BOLT_JAVA_TEST_SCRIPT "${PROJECT_SOURCE_DIR}/tests/bolt/test_java_driver_matrix.py")
                add_test(NAME bolt_java_driver_integration_tests
                    COMMAND bash "${PROJECT_SOURCE_DIR}/scripts/run-bolt-java-tests.sh"
                        "$<TARGET_FILE:eugraph-server>"
                        "${PYTEST_EXECUTABLE}"
                        "${BOLT_JAVA_TEST_SCRIPT}"
                        "${JAVA_EXECUTABLE}"
                        "${NEO4J_JAVA_DRIVER_LIB_DIR}"
                    WORKING_DIRECTORY "${PROJECT_BINARY_DIR}"
                )
                # 每个驱动测试独占一组端口：ctest 会并行跑这几个测试，
                # 共用端口时后启动的 server 会绑定失败，或探测连到先启动的实例。
                set_tests_properties(bolt_java_driver_integration_tests PROPERTIES
                    RESOURCE_LOCK "bolt_driver_port" # 三个驱动测试**互斥串行**：固定端口组不再互相踩
                    TIMEOUT 600
                    LABELS "bolt;integration;java"
                    ENVIRONMENT "BOLT_PORT=17691;THRIFT_PORT=19091"
                )
            else()
                message(STATUS "java or neo4j-java-driver not found — skipping Bolt Java driver integration test")
            endif()

            # Bolt JS WebSocket driver integration tests — requires eugraph-server,
            # neo4j-driver (browser bundle), node, and npm.
            find_program(NODE_EXECUTABLE node)
            find_program(NPM_EXECUTABLE npm)
            if(NODE_EXECUTABLE AND NPM_EXECUTABLE)
                set(BOLT_JS_WS_TEST_SCRIPT "${PROJECT_SOURCE_DIR}/tests/bolt/test_js_driver_matrix.py")
                add_test(NAME bolt_js_ws_driver_integration_tests
                    COMMAND bash "${PROJECT_SOURCE_DIR}/scripts/run-bolt-js-ws-tests.sh"
                        "$<TARGET_FILE:eugraph-server>"
                        "${PYTEST_EXECUTABLE}"
                        "${BOLT_JS_WS_TEST_SCRIPT}"
                        "${NODE_EXECUTABLE}"
                        "${NPM_EXECUTABLE}"
                    WORKING_DIRECTORY "${PROJECT_BINARY_DIR}"
                )
                set_tests_properties(bolt_js_ws_driver_integration_tests PROPERTIES
                    RESOURCE_LOCK "bolt_driver_port" # 三个驱动测试**互斥串行**：固定端口组不再互相踩
                    TIMEOUT 600
                    LABELS "bolt;integration;websocket;javascript"
                    ENVIRONMENT "BOLT_PORT=17692;THRIFT_PORT=19092"
                )
            else()
                message(STATUS "node/npm not found — skipping JS Bolt WS driver integration tests")
            endif()
        else()
            message(STATUS "pytest not found — skipping Bolt integration tests")
        endif()
    endif()
endif()

if(EUGRAPH_BUILD_TESTS AND EUGRAPH_ENABLE_WEB_CONSOLE AND NOT DEFINED SKIP_WEB_CONSOLE_TESTS AND NOT WIN32)
    find_program(PYTEST_EXECUTABLE_WEB pytest)
    if(PYTEST_EXECUTABLE_WEB)
        add_test(NAME web_console_integration_tests
            COMMAND bash "${PROJECT_SOURCE_DIR}/scripts/run-web-console-tests.sh"
                "$<TARGET_FILE:eugraph-server>"
                "${PYTEST_EXECUTABLE_WEB}"
                "${PROJECT_SOURCE_DIR}/tests/web/test_web_console.py"
            WORKING_DIRECTORY "${PROJECT_BINARY_DIR}"
        )
        set_tests_properties(web_console_integration_tests PROPERTIES
            RESOURCE_LOCK "web_console_port"
            TIMEOUT 300
            LABELS "web;integration"
            ENVIRONMENT "WEB_PORT=17474;BOLT_PORT=17694;THRIFT_PORT=19094"
        )
    else()
        message(STATUS "pytest not found — skipping web console integration test")
    endif()
endif()

if(EUGRAPH_ENABLE_BENCHMARK)
    find_package(benchmark CONFIG REQUIRED)
    add_subdirectory(benchmark/evaluator)
    add_subdirectory(benchmark/storage)
    add_subdirectory(benchmark/scheduler)
endif()
