vcpkg_from_github(
    OUT_SOURCE_PATH SOURCE_PATH
    REPO an-tao/trantor
    REF "v${VERSION}"
    SHA512 a875e5bf8c8d871d1a3ddeeb79891773eed4f13772aa8c09ce6bdd60fa7af621eed6986935c0b70b58e790618934ca82a7ebd4ba5faf2b534b8ecb6f74d6bad1
    HEAD_REF master
    PATCHES
        000-fix-deps.patch
        001-disable-werror.patch
)

# Windows-only: both libevent and trantor statically embed wepoll and export
# the same global epoll_* symbols. Trantor's fork also adds epoll_post_signal
# (and EPOLLEVENT) which libevent does not provide, so keep both implementations
# but rename trantor's internal symbols. Linux/macOS don't compile this branch.
vcpkg_replace_string("${SOURCE_PATH}/CMakeLists.txt"
    [=[set(private_headers ${private_headers} third_party/wepoll/Wepoll.h trantor/utils/WindowsSupport.h)]=]
    [=[set(private_headers ${private_headers} third_party/wepoll/Wepoll.h trantor/utils/WindowsSupport.h)
  target_compile_definitions(trantor PRIVATE
      epoll_create=trantor_epoll_create
      epoll_create1=trantor_epoll_create1
      epoll_close=trantor_epoll_close
      epoll_ctl=trantor_epoll_ctl
      epoll_wait=trantor_epoll_wait
      epoll_post_signal=trantor_epoll_post_signal)]=])

vcpkg_cmake_configure(
    SOURCE_PATH "${SOURCE_PATH}"
)

vcpkg_cmake_install()

# Fix CMake files
vcpkg_cmake_config_fixup(CONFIG_PATH lib/cmake/Trantor)

vcpkg_fixup_pkgconfig()

file(REMOVE_RECURSE "${CURRENT_PACKAGES_DIR}/debug/include")

file(INSTALL "${SOURCE_PATH}/License" DESTINATION "${CURRENT_PACKAGES_DIR}/share/${PORT}" RENAME copyright)

vcpkg_copy_pdbs()
