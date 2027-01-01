# Verify that scripts/patch-wiredtiger.cmake is idempotent, configuration
# independent, and able to migrate old /MTd /MDd checkouts. Run through CTest
# with -DWT_SOURCE_DIR=... -DPATCH_SCRIPT=... -DTEST_WORK_DIR=...
cmake_minimum_required(VERSION 3.20)

foreach(var WT_SOURCE_DIR PATCH_SCRIPT TEST_WORK_DIR)
    if(NOT DEFINED ${var} OR "${${var}}" STREQUAL "")
        message(FATAL_ERROR "test_wiredtiger_patch.cmake: -D${var}=... is required")
    endif()
endforeach()
if(NOT EXISTS "${PATCH_SCRIPT}")
    message(FATAL_ERROR "patch script not found: ${PATCH_SCRIPT}")
endif()

set(work_dir "${TEST_WORK_DIR}")
file(REMOVE_RECURSE "${work_dir}")

set(files "CMakeLists.txt" "ext/CMakeLists.txt" "cmake/configs/base.cmake")
foreach(layout clean mixed legacy)
    foreach(rel ${files})
        if(NOT EXISTS "${WT_SOURCE_DIR}/${rel}")
            message(FATAL_ERROR "missing WiredTiger source file: ${WT_SOURCE_DIR}/${rel}")
        endif()
        file(READ "${WT_SOURCE_DIR}/${rel}" content)
        get_filename_component(dir "${work_dir}/${layout}/${rel}" DIRECTORY)
        file(MAKE_DIRECTORY "${dir}")
        file(WRITE "${work_dir}/${layout}/${rel}" "${content}")
    endforeach()
endforeach()

function(eugraph_run_patch root config)
    execute_process(
        COMMAND "${CMAKE_COMMAND}"
                "-DWT_SOURCE_DIR=${root}"
                "-DWT_BUILD_TYPE=${config}"
                -P "${PATCH_SCRIPT}"
        RESULT_VARIABLE rc
        OUTPUT_VARIABLE out
        ERROR_VARIABLE err)
    if(NOT rc EQUAL 0)
        message(FATAL_ERROR "patch failed for ${config}: ${rc}\n${out}\n${err}")
    endif()
endfunction()

set(base_rel "cmake/configs/base.cmake")

eugraph_run_patch("${work_dir}/clean" "Release")
file(READ "${work_dir}/clean/${base_rel}" expected_release)

eugraph_run_patch("${work_dir}/clean" "Release")
file(READ "${work_dir}/clean/${base_rel}" repeated_release)
if(NOT repeated_release STREQUAL expected_release)
    message(FATAL_ERROR "WiredTiger patch changed base.cmake on repeated Release run")
endif()

eugraph_run_patch("${work_dir}/mixed" "Debug")
file(READ "${work_dir}/mixed/${base_rel}" debug_text)
if(debug_text MATCHES "add_compile_options\\(/M[DT]d?\\)")
    message(FATAL_ERROR "Debug patch left a literal /MT or /MD compile option")
endif()
eugraph_run_patch("${work_dir}/mixed" "Release")
file(READ "${work_dir}/mixed/${base_rel}" mixed_release)
if(NOT mixed_release STREQUAL expected_release)
    message(FATAL_ERROR "Debug -> Release patching produced different base.cmake")
endif()

# A checkout patched by the older Debug-only script contains literal /MTd /MDd.
string(REPLACE "add_compile_options(\"/MT$<$<CONFIG:Debug>:d>\")" "add_compile_options(/MTd)"
       legacy_text "${expected_release}")
string(REPLACE "add_compile_options(\"/MD$<$<CONFIG:Debug>:d>\")" "add_compile_options(/MDd)"
       legacy_text "${legacy_text}")
file(WRITE "${work_dir}/legacy/${base_rel}" "${legacy_text}")
eugraph_run_patch("${work_dir}/legacy" "Release")
file(READ "${work_dir}/legacy/${base_rel}" migrated_text)
if(NOT migrated_text STREQUAL expected_release)
    message(FATAL_ERROR "Legacy /MTd /MDd migration produced unexpected base.cmake")
endif()

message(STATUS "WiredTiger patch idempotence and legacy migration verified")
