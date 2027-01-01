# Windows overlay ports

Only the `windows-*` CMake presets reference this directory
(`VCPKG_OVERLAY_PORTS=ports/windows;ports`); Linux keeps using `ports/` and
macOS keeps using `ports/macos;ports` with the same `builtin-baseline`.

vcpkg resolves a port present in several overlay directories to the one listed
**first**, which is why the Windows presets put `ports/windows` before `ports`.
These directories are copies of the ports at the pinned vcpkg baseline with
Windows-only build adjustments:

| Port | Change |
|------|--------|
| `folly` | `-DCMAKE_CXX_STANDARD=20` and `-DMSVC_LANGUAGE_VERSION=c++20`: Folly's MSVC compiler module appends `/std:${MSVC_LANGUAGE_VERSION}` and defaults to `/std:c++17`, which would override CMake's standard flag and compile out the coroutine sources (`FOLLY_HAS_COROUTINES=0`) |
| `fbthrift`, `fizz`, `wangle`, `mvfst` | `-DCMAKE_CXX_STANDARD=20` for the same coroutine ABI reason |
| `mvfst` | carries the existing root `ports/mvfst` `<cstdlib>` fix plus C++20 (Windows requires static linkage, which the static triplet provides) |
| `trantor` | renames trantor's internal wepoll `epoll_*` symbols to `trantor_epoll_*` via target compile definitions so its wepoll (which adds `EPOLLEVENT`/`epoll_post_signal`) can coexist with libevent's own wepoll copy pulled in by Folly; without this the static server link fails with duplicate `epoll_*` symbols |

The Windows presets use `VCPKG_TARGET_TRIPLET=x64-windows-static` (local
debug) or `x64-windows-static-release` (release-only overlay triplet in
`triplets/`, used by CI): folly's Windows port requires static library linkage,
and `fbthrift`/`mvfst` declare `static` support. The vcpkg toolchain selects the
matching `/MT`/`/MTd` CRT.

When bumping `builtin-baseline` in `vcpkg.json`, refresh these copies from
`vcpkg/ports/<name>` and re-apply the changes above.
