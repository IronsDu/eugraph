# Chainload toolchain for building Linux vcpkg ports with Clang.
# Used by triplets/x64-linux-clang-release.cmake so vcpkg static libraries
# (especially folly/fbthrift) use the same compiler and Itanium C++ ABI /
# COMDAT group layout as Clang-compiled EuGraph targets.

if(NOT _EUGRAPH_LINUX_CLANG_TOOLCHAIN)
    set(_EUGRAPH_LINUX_CLANG_TOOLCHAIN 1)

    if(NOT DEFINED CMAKE_C_COMPILER)
        set(CMAKE_C_COMPILER "clang")
    endif()
    if(NOT DEFINED CMAKE_CXX_COMPILER)
        set(CMAKE_CXX_COMPILER "clang++")
    endif()
endif()

include("${CMAKE_CURRENT_LIST_DIR}/../../vcpkg/scripts/toolchains/linux.cmake")
