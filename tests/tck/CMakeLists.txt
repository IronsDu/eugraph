# ==================== TCK Tests (Cucumber BDD for openCypher TCK) ====================
#
# The amp-cucumber-cpp-runner is built as an ExternalProject in a vcpkg-free
# environment to avoid ALIAS target conflicts (GTest, fmt, nlohmann_json are
# all provided by both vcpkg and the runner's submodules).
#
# We build the runner, copy its artifacts to a staging dir, and import them.

option(TCK_RUN_TESTS "Register TCK tests with CTest (many expected failures)" ON)

include(ExternalProject)

set(EUGRAPH_CCR_STAGE_DIR "" CACHE PATH
    "Optional prebuilt amp-cucumber-cpp-runner staging directory (skips ExternalProject build when populated)")
if(EUGRAPH_CCR_STAGE_DIR)
    set(CUKE_STAGE "${EUGRAPH_CCR_STAGE_DIR}")
else()
    set(CUKE_STAGE "${CMAKE_CURRENT_BINARY_DIR}/ccr-stage")
endif()
file(MAKE_DIRECTORY "${CUKE_STAGE}/include/cucumber-cpp")
file(MAKE_DIRECTORY "${CUKE_STAGE}/include/cucumber_cpp")
file(MAKE_DIRECTORY "${CUKE_STAGE}/include/gherkin")
file(MAKE_DIRECTORY "${CUKE_STAGE}/include/messages")
file(MAKE_DIRECTORY "${CUKE_STAGE}/lib")

if(EXISTS "${CUKE_STAGE}/.ccr_stage_ready" AND EXISTS "${CUKE_STAGE}/lib/libcucumber_cpp.runner.a")
    message(STATUS "Using prebuilt amp-cucumber-cpp-runner stage: ${CUKE_STAGE} (skipping ccr_ext build)")
    add_custom_target(ccr_ext)
else()
    # Write patch script to avoid CMake semicolon-escaping issues in PATCH_COMMAND
    set(CCR_PATCH_SCRIPT "${CMAKE_CURRENT_BINARY_DIR}/patch_ccr.sh")
    file(WRITE "${CCR_PATCH_SCRIPT}" "\
#!/bin/bash
set -e
SRC=\"$1\"
sed -i.bak 's|add_compile_options(-fsanitize=address -fsanitize=undefined)|# PATCHED: sanitizers removed|' \"$SRC/CMakeLists.txt\"
sed -i.bak 's|add_link_options(-fsanitize=address -fsanitize=undefined)|# PATCHED: sanitizers removed|' \"$SRC/CMakeLists.txt\"
sed -i.bak 's|add_subdirectory(compatibility)|# PATCHED: skip compatibility tests|' \"$SRC/CMakeLists.txt\"
sed -i.bak 's|const auto currentTestCaseStartedId = idGenerator->next_id();|&\\n        testCaseContext.InsertAt<std::string>(\"scenario.name\", pickle.name);\\n        testCaseContext.InsertAt<std::string>(\"scenario.uri\", pickle.uri);|' \"$SRC/cucumber_cpp/library/runtime/TestCaseRunner.cpp\"
# Patch Body.cpp: add global flags for step failure/skip detection (idempotent)
grep -q 'gCcrStepHadFailure' \"$SRC/cucumber_cpp/library/util/Body.cpp\" || \\
    sed -i.bak 's|^namespace cucumber_cpp::library::util$|bool gCcrStepHadFailure = false;\\nbool gCcrStepWasSkipped = false;\\n\\nnamespace cucumber_cpp::library::util|' \"$SRC/cucumber_cpp/library/util/Body.cpp\"
grep -q 'gCcrStepHadFailure = true' \"$SRC/cucumber_cpp/library/util/Body.cpp\" || \\
    sed -i.bak 's|testStepResult.status = util::TestStepResultStatus::FAILED;|&\\n                    gCcrStepHadFailure = true;|' \"$SRC/cucumber_cpp/library/util/Body.cpp\"
grep -q 'gCcrStepWasSkipped' \"$SRC/cucumber_cpp/library/util/Body.cpp\" || \\
    sed -i.bak 's|if (testPartResult.fatally_failed())|if (testPartResult.skipped())\\n                    gCcrStepWasSkipped = true;\\n\\n                &|' \"$SRC/cucumber_cpp/library/util/Body.cpp\"
# `sed -i.bak` is accepted by both GNU and BSD sed; drop the backups so the
# ExternalProject source tree stays clean.
rm -f \"$SRC/CMakeLists.txt.bak\" \"$SRC/cucumber_cpp/library/runtime/TestCaseRunner.cpp.bak\" \"$SRC/cucumber_cpp/library/util/Body.cpp.bak\"
")

    # PATCH_COMMAND removes sanitizer flags that cause ABI incompatibility with vcpkg
    ExternalProject_Add(ccr_ext
        GIT_REPOSITORY https://github.com/philips-software/amp-cucumber-cpp-runner.git
        GIT_TAG v4.0.1
        GIT_SUBMODULES_RECURSE ON
        SOURCE_SUBDIR ""  # build from project root
        PATCH_COMMAND bash "${CCR_PATCH_SCRIPT}" <SOURCE_DIR>
        CMAKE_ARGS
            -DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}
            -DCMAKE_C_COMPILER=${CMAKE_C_COMPILER}
            -DCMAKE_CXX_COMPILER=${CMAKE_CXX_COMPILER}
            -DCMAKE_C_COMPILER_LAUNCHER=${CMAKE_C_COMPILER_LAUNCHER}
            -DCMAKE_CXX_COMPILER_LAUNCHER=${CMAKE_CXX_COMPILER_LAUNCHER}
            -DCCR_FETCH_DEPS=ON
            -DCCR_BUILD_TESTS=OFF
            -DCMAKE_CXX_STANDARD=20
            "-DCMAKE_CXX_FLAGS=-Wno-error=deprecated-declarations"
        INSTALL_COMMAND bash "${CMAKE_CURRENT_SOURCE_DIR}/copy_ccr_artifacts.sh"
            <SOURCE_DIR> <BINARY_DIR> "${CUKE_STAGE}"
        BUILD_BYPRODUCTS
            "${CUKE_STAGE}/lib/libcucumber_cpp.library.a"
            "${CUKE_STAGE}/lib/libcucumber_cpp.runner.a"
            "${CUKE_STAGE}/lib/libcucumber_cpp.library.api.a"
            "${CUKE_STAGE}/lib/libcucumber_cpp.library.assemble.a"
            "${CUKE_STAGE}/lib/libcucumber_cpp.library.cucumber_expression.a"
            "${CUKE_STAGE}/lib/libcucumber_cpp.library.engine.a"
            "${CUKE_STAGE}/lib/libcucumber_cpp.library.formatter.a"
            "${CUKE_STAGE}/lib/libcucumber_cpp.library.formatter.helper.a"
            "${CUKE_STAGE}/lib/libcucumber_cpp.library.query.a"
            "${CUKE_STAGE}/lib/libcucumber_cpp.library.runtime.a"
            "${CUKE_STAGE}/lib/libcucumber_cpp.library.support.a"
            "${CUKE_STAGE}/lib/libcucumber_cpp.library.tag_expression.a"
            "${CUKE_STAGE}/lib/libcucumber_cpp.library.util.a"
            "${CUKE_STAGE}/lib/libcucumber_gherkin.a"
            "${CUKE_STAGE}/lib/libcucumber_messages.a"
            "${CUKE_STAGE}/lib/libpugixml.a"
    )
endif()

# ---- Import cucumber-cpp-runner libraries ----

# Helper macro to import a static library from staging
macro(ccr_import target lib_name)
    add_library(${target} STATIC IMPORTED)
    set_target_properties(${target} PROPERTIES
        IMPORTED_LOCATION "${CUKE_STAGE}/lib/${lib_name}"
        INTERFACE_INCLUDE_DIRECTORIES "${CUKE_STAGE}/include;${CUKE_STAGE}/include/cucumber-cpp;${CUKE_STAGE}/include/gherkin;${CUKE_STAGE}/include/messages"
    )
endmacro()

ccr_import(ccr_library libcucumber_cpp.library.a)
ccr_import(ccr_runner libcucumber_cpp.runner.a)
ccr_import(ccr_api libcucumber_cpp.library.api.a)
ccr_import(ccr_assemble libcucumber_cpp.library.assemble.a)
ccr_import(ccr_cuke_expr libcucumber_cpp.library.cucumber_expression.a)
ccr_import(ccr_engine libcucumber_cpp.library.engine.a)
ccr_import(ccr_formatter libcucumber_cpp.library.formatter.a)
ccr_import(ccr_formatter_helper libcucumber_cpp.library.formatter.helper.a)
ccr_import(ccr_query libcucumber_cpp.library.query.a)
ccr_import(ccr_runtime libcucumber_cpp.library.runtime.a)
ccr_import(ccr_support libcucumber_cpp.library.support.a)
ccr_import(ccr_tag_expr libcucumber_cpp.library.tag_expression.a)
ccr_import(ccr_util libcucumber_cpp.library.util.a)
ccr_import(ccr_gherkin libcucumber_gherkin.a)
ccr_import(ccr_messages libcucumber_messages.a)
ccr_import(ccr_pugixml libpugixml.a)

# Set up dependency chain so linker order is correct.
# cucumber_cpp.runner -> cucumber_cpp.library
target_link_libraries(ccr_runner INTERFACE ccr_library)

# cucumber_cpp.library depends on all sub-libraries + external deps
set(CCR_SUB_LIBS
    ccr_api ccr_engine ccr_formatter ccr_tag_expr ccr_util ccr_support
    ccr_assemble ccr_cuke_expr ccr_query ccr_runtime ccr_formatter_helper
)
target_link_libraries(ccr_library INTERFACE
    ${CCR_SUB_LIBS}
    ccr_gherkin ccr_messages ccr_pugixml
    GTest::gtest GTest::gmock
)

# Sub-library dependency declarations (matching cucumber-cpp-runner's own CMake)
target_link_libraries(ccr_api INTERFACE ccr_cuke_expr ccr_formatter ccr_runtime ccr_support ccr_util)
target_link_libraries(ccr_assemble INTERFACE ccr_cuke_expr ccr_support ccr_util)
target_link_libraries(ccr_cuke_expr INTERFACE ccr_pugixml)  # uses fmt from vcpkg
target_link_libraries(ccr_engine INTERFACE
    ccr_util ccr_cuke_expr ccr_support ccr_assemble ccr_runtime
)
target_link_libraries(ccr_formatter INTERFACE
    ccr_cuke_expr ccr_formatter_helper ccr_query ccr_support ccr_util
)
target_link_libraries(ccr_query INTERFACE ccr_gherkin ccr_util)
target_link_libraries(ccr_runtime INTERFACE ccr_assemble ccr_cuke_expr ccr_support ccr_util)
target_link_libraries(ccr_support INTERFACE ccr_cuke_expr ccr_tag_expr ccr_util)
target_link_libraries(ccr_tag_expr INTERFACE ccr_gherkin)
target_link_libraries(ccr_util INTERFACE ccr_gherkin)
target_link_libraries(ccr_formatter_helper INTERFACE ccr_cuke_expr ccr_support ccr_query)

# ccr_runner provides main()
target_link_libraries(ccr_runner INTERFACE GTest::gtest)

# ---- TCK step definitions library ----

add_library(tck_steps_lib STATIC
    tck_context.cpp
)

target_include_directories(tck_steps_lib PUBLIC
    "${PROJECT_SOURCE_DIR}/src"
    "${PROJECT_SOURCE_DIR}/tests/tck"
    "${CUKE_STAGE}/include"
    "${CUKE_STAGE}/include/cucumber-cpp"
    "${CUKE_STAGE}/include/gherkin"
    "${CUKE_STAGE}/include/messages"
)

target_link_libraries(tck_steps_lib PUBLIC
    eugraph_shell_lib
    eugraph_thrift
    eugraph_thrift_fmt
    Folly::folly
    spdlog::spdlog
)

# ---- TCK test executable ----

add_executable(tck_tests
    tck_steps.cpp
)

target_include_directories(tck_tests PRIVATE
    "${PROJECT_SOURCE_DIR}/src"
    "${PROJECT_SOURCE_DIR}/tests/tck"
    "${CUKE_STAGE}/include"
    "${CUKE_STAGE}/include/cucumber-cpp"
    "${CUKE_STAGE}/include/gherkin"
    "${CUKE_STAGE}/include/messages"
)

target_compile_definitions(tck_tests PRIVATE
    TCK_GRAPHS_DIR="${PROJECT_SOURCE_DIR}/third_party/openCypher/tck/graphs"
)

target_link_libraries(tck_tests PRIVATE
    tck_steps_lib
    ccr_runner
)

# Use --start-group/--end-group to handle circular dependencies between static libs.
# Apple ld64 has no --start-group; -force_load gives the same guarantee (every
# archive member is available regardless of link order).
if(APPLE)
    target_link_options(tck_tests PRIVATE
        "-Wl,-force_load,$<TARGET_FILE:ccr_runner>"
        "-Wl,-force_load,$<TARGET_FILE:ccr_library>"
        "-Wl,-force_load,$<TARGET_FILE:ccr_api>"
        "-Wl,-force_load,$<TARGET_FILE:ccr_engine>"
        "-Wl,-force_load,$<TARGET_FILE:ccr_formatter>"
        "-Wl,-force_load,$<TARGET_FILE:ccr_tag_expr>"
        "-Wl,-force_load,$<TARGET_FILE:ccr_util>"
        "-Wl,-force_load,$<TARGET_FILE:ccr_support>"
        "-Wl,-force_load,$<TARGET_FILE:ccr_assemble>"
        "-Wl,-force_load,$<TARGET_FILE:ccr_cuke_expr>"
        "-Wl,-force_load,$<TARGET_FILE:ccr_query>"
        "-Wl,-force_load,$<TARGET_FILE:ccr_runtime>"
        "-Wl,-force_load,$<TARGET_FILE:ccr_formatter_helper>"
        "-Wl,-force_load,$<TARGET_FILE:ccr_gherkin>"
        "-Wl,-force_load,$<TARGET_FILE:ccr_messages>"
        "-Wl,-force_load,$<TARGET_FILE:ccr_pugixml>"
    )
else()
    target_link_options(tck_tests PRIVATE
        -Wl,--start-group
        $<TARGET_FILE:ccr_runner>
        $<TARGET_FILE:ccr_library>
        $<TARGET_FILE:ccr_api>
        $<TARGET_FILE:ccr_engine>
        $<TARGET_FILE:ccr_formatter>
        $<TARGET_FILE:ccr_tag_expr>
        $<TARGET_FILE:ccr_util>
        $<TARGET_FILE:ccr_support>
        $<TARGET_FILE:ccr_assemble>
        $<TARGET_FILE:ccr_cuke_expr>
        $<TARGET_FILE:ccr_query>
        $<TARGET_FILE:ccr_runtime>
        $<TARGET_FILE:ccr_formatter_helper>
        $<TARGET_FILE:ccr_gherkin>
        $<TARGET_FILE:ccr_messages>
        $<TARGET_FILE:ccr_pugixml>
        -Wl,--end-group
    )
endif()

add_dependencies(tck_tests eugraph-server ccr_ext)

# Report path: prefer env var (set by CI), fallback to build dir.
if(DEFINED ENV{TCK_REPORT_PATH})
    set(TCK_REPORT_FILE "$ENV{TCK_REPORT_PATH}")
else()
    set(TCK_REPORT_FILE "${CMAKE_BINARY_DIR}/tck-report.md")
endif()

# Baseline report path for comparison (set by CI).
if(DEFINED ENV{TCK_BASELINE_REPORT_PATH})
    set(TCK_BASELINE_REPORT_FILE "$ENV{TCK_BASELINE_REPORT_PATH}")
else()
    set(TCK_BASELINE_REPORT_FILE "")
endif()

# Step results path (generated by tck_tests, consumed by run_tck.py).
if(DEFINED ENV{TCK_STEP_RESULTS_PATH})
    set(TCK_STEP_RESULTS_FILE "$ENV{TCK_STEP_RESULTS_PATH}")
else()
    set(TCK_STEP_RESULTS_FILE "${CMAKE_BINARY_DIR}/tck-step-results.json")
endif()

# Step baseline path for comparison (set by CI).
if(DEFINED ENV{TCK_STEP_BASELINE_PATH})
    set(TCK_STEP_BASELINE_FILE "$ENV{TCK_STEP_BASELINE_PATH}")
else()
    set(TCK_STEP_BASELINE_FILE "")
endif()

# Register with CTest so CI can optionally run the TCK tests.
# Uses Python script to manage server lifecycle (start/stop), so server
# crashes are not silently hidden by auto-restart logic.
if(TCK_RUN_TESTS)
    set(TCK_BASELINE_ARG "")
    if(TCK_BASELINE_REPORT_FILE)
        set(TCK_BASELINE_ARG "--baseline-report" "${TCK_BASELINE_REPORT_FILE}")
    endif()
    set(TCK_STEP_RESULTS_ARG "--step-results-file" "${TCK_STEP_RESULTS_FILE}")
    set(TCK_STEP_BASELINE_ARG "")
    if(TCK_STEP_BASELINE_FILE)
        set(TCK_STEP_BASELINE_ARG "--step-baseline-file" "${TCK_STEP_BASELINE_FILE}")
    endif()
    # "相对基线的新增回归即失败"由 run_tck.py 在【运行期】读 TCK_FAIL_ON_REGRESSION 决定。
    # 这里不能写成 if(DEFINED ENV{...})：那是在【配置期】求值，而 CI 只在跑 ctest 那一步
    # 才设这个变量，命令行早已固化，flag 永远传不进去（曾经的 bug）。
    add_test(NAME tck_tests
        COMMAND python3 "${CMAKE_CURRENT_SOURCE_DIR}/run_tck.py"
            --server-bin "$<TARGET_FILE:eugraph-server>"
            --tck-bin "$<TARGET_FILE:tck_tests>"
            # 可以给多个 --features：上游 openCypher TCK + 我们自己的用例目录
            # （不做软链，直接用源码树路径）
            --features "${PROJECT_SOURCE_DIR}/third_party/openCypher/tck/features"
            --features "${PROJECT_SOURCE_DIR}/tests/tck/features-eugraph"
            --report "${TCK_REPORT_FILE}"
            ${TCK_BASELINE_ARG}
            ${TCK_STEP_RESULTS_ARG}
            ${TCK_STEP_BASELINE_ARG}
        WORKING_DIRECTORY "${CMAKE_CURRENT_BINARY_DIR}"
    )
    # TCK runs a dedicated eugraph-server on fixed temp paths (/tmp/eugraph_tck_data)
    # and exercises all 4,072 scenarios; keep it isolated from parallel unit tests.
    set_tests_properties(tck_tests PROPERTIES RUN_SERIAL TRUE)
endif()
