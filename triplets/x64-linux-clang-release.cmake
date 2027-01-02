set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE dynamic)
set(VCPKG_LIBRARY_LINKAGE static)

set(VCPKG_CMAKE_SYSTEM_NAME Linux)
set(VCPKG_BUILD_TYPE release)

# Compile all vcpkg ports with Clang instead of the default system GCC.
# Mixing Clang-compiled EuGraph translation units with GCC-compiled libfolly.a /
# libconcurrency.a drops virtual thunks due to GCC vs Clang COMDAT group
# differences and causes ThriftServer to SIGSEGV at startup.
set(VCPKG_CHAINLOAD_TOOLCHAIN_FILE "${CMAKE_CURRENT_LIST_DIR}/toolchains/linux-clang.cmake")

# Clang < 19 disables -fsized-deallocation by default, whereas fbthrift's
# `async` target adds PUBLIC -fsized-deallocation. Mixing TUs with and without
# __cpp_sized_deallocation breaks folly::allocateOverAligned/deallocateOverAligned
# (F14NodeMap allocates 32B via 16B quanta without sized-deallocation and frees
# 24B via ::operator delete(ptr, 24) with sized-deallocation -> ASan
# new-delete-type-mismatch). Match GCC and Clang 19+ defaults uniformly.
set(VCPKG_C_FLAGS "")
set(VCPKG_CXX_FLAGS "-fsized-deallocation")

# folly/fizz/wangle/mvfst/fbthrift default to C++17 when CMAKE_CXX_STANDARD is
# unset. Under GCC folly passes -fcoroutines in C++17, whereas Clang only
# enables C++20 coroutines (FOLLY_HAS_COROUTINES=1) under C++20.
if(PORT MATCHES "^(folly|fizz|wangle|mvfst|fbthrift)$")
    set(VCPKG_CMAKE_CONFIGURE_OPTIONS -DCMAKE_CXX_STANDARD=20)
endif()
