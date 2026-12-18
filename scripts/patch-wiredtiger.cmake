# WiredTiger is configured/built as an ExternalProject from the pinned
# third_party/wiredtiger submodule. Its CMakeLists pull in benchmark, example and
# test subdirectories that are irrelevant (and expensive) here; comment those
# lines out before configure.
#
# Done in CMake rather than sed: GNU sed and BSD sed disagree on `-i` and on
# block syntax (`s///; }`), and a `;` inside an ExternalProject PATCH_COMMAND
# argument is consumed as a CMake list separator.
#
# Invoked as:
#   cmake -DWT_SOURCE_DIR=<wiredtiger source dir> -P scripts/patch-wiredtiger.cmake

if(NOT DEFINED WT_SOURCE_DIR)
    message(FATAL_ERROR "patch-wiredtiger.cmake: -DWT_SOURCE_DIR=<dir> is required")
endif()

# Prefix every matching line that does not already start with '#' by
# "# PATCHED: ". This preserves the previous sed `/^[^#]/ { /<pattern>/s/^/.../ }`
# behaviour and is idempotent: `[^#\n]*` cannot span a leading '#'.
function(eugraph_comment_lines file pattern)
    if(NOT EXISTS "${file}")
        return()
    endif()
    file(READ "${file}" original)
    set(content "${original}")
    string(REGEX REPLACE
        "(^|\n)([^#\n]*${pattern})"
        "\\1# PATCHED: \\2"
        content "${content}")
    if(NOT content STREQUAL original)
        file(WRITE "${file}" "${content}")
    endif()
endfunction()

set(_wt_cmake "${WT_SOURCE_DIR}/CMakeLists.txt")
eugraph_comment_lines("${_wt_cmake}" "add_subdirectory\\(bench/wtperf\\)")
eugraph_comment_lines("${_wt_cmake}" "add_subdirectory\\(bench/tiered\\)")
eugraph_comment_lines("${_wt_cmake}" "add_subdirectory\\(bench/wt2853_perf\\)")
eugraph_comment_lines("${_wt_cmake}" "add_subdirectory\\(examples\\)")
eugraph_comment_lines("${_wt_cmake}" "add_subdirectory\\(test\\)")
eugraph_comment_lines("${_wt_cmake}" "add_subdirectory\\(tools/checksum_bitflip\\)")

set(_wt_ext_cmake "${WT_SOURCE_DIR}/ext/CMakeLists.txt")
eugraph_comment_lines("${_wt_ext_cmake}" "add_subdirectory\\(test/fail_fs\\)")

# Windows-only WiredTiger source adjustments (WT_BUILD_TYPE is passed only by
# the Windows ExternalProject invocation; Linux/macOS keep the baseline source).
# Patched text is independent of WT_BUILD_TYPE: Debug and Release share one
# submodule checkout and must produce identical files.
if(DEFINED WT_BUILD_TYPE AND NOT WT_BUILD_TYPE STREQUAL "")
    set(_wt_base_cmake "${WT_SOURCE_DIR}/cmake/configs/base.cmake")
    if(EXISTS "${_wt_base_cmake}")
        file(READ "${_wt_base_cmake}" _wt_original)
        set(_wt_base "${_wt_original}")

        # WT unconditionally runs FindPython3(Interpreter Development REQUIRED)
        # even when -DENABLE_PYTHON=OFF, which fails on machines without a
        # Python development install. EuGraph only needs the C static library.
        # Match the original standalone call only, so repeated patching is a no-op.
        if(NOT _wt_base MATCHES "if\\(NOT DEFINED ENABLE_PYTHON OR ENABLE_PYTHON\\)")
            string(REPLACE
                "source_python3_package(python_libs python_version python_executable)"
                "if(NOT DEFINED ENABLE_PYTHON OR ENABLE_PYTHON)\n    source_python3_package(python_libs python_version python_executable)\nendif()"
                _wt_base "${_wt_base}")
        endif()

        # WT's Windows config hard-codes /MD or /MT regardless of the build
        # configuration, which clashes with CMake's /MDd or /MTd in Debug and
        # pollutes a shared checkout when switching configurations. Use a
        # generator expression (evaluated in the WT subproject) and migrate the
        # older Debug-only /MDd, /MTd rewrite.
        string(REGEX REPLACE "add_compile_options\\(/MDd?\\)"
            "add_compile_options(\"/MD$<$<CONFIG:Debug>:d>\")" _wt_base "${_wt_base}")
        string(REGEX REPLACE "add_compile_options\\(/MTd?\\)"
            "add_compile_options(\"/MT$<$<CONFIG:Debug>:d>\")" _wt_base "${_wt_base}")

        if(NOT _wt_base STREQUAL _wt_original)
            file(WRITE "${_wt_base_cmake}" "${_wt_base}")
        endif()
    endif()
endif()
