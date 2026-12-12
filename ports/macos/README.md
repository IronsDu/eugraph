# macOS overlay ports

Only the `macos-debug` / `macos-release` CMake presets reference this directory
(`VCPKG_OVERLAY_PORTS=ports/macos;ports`); Linux keeps using `ports/` with the same
`builtin-baseline` and is not affected.

vcpkg resolves a port present in several overlay directories to the one listed
**first**, which is why `macos-*` presets put `ports/macos` before `ports`.

These directories are copies of the ports at the pinned vcpkg baseline with
macOS-only adjustments:

| Port | Change |
|------|--------|
| `fbthrift` | drop the `supports: x64 & static` architecture restriction (static linkage still required) |
| `folly` | skip `__sanitizer_annotate_contiguous_container` on Apple: Apple libc++ does not declare it even with ASan, and the call is only an ASan false-positive hint |
| `folly`, `fbthrift`, `fizz`, `wangle`, `mvfst` | `-DCMAKE_CXX_STANDARD=20`: the ports default to C++17, which compiles folly/fbthrift coroutine code to nothing (`FOLLY_HAS_COROUTINES=0`) while EuGraph uses them from C++20 |
| `benchmark` | drop the bogus `-Werror=old-style-cast` from the CMake options: it is a compiler flag, and CMake 4 (preinstalled on the macOS runner) rejects it as an unknown warning category |

When bumping `builtin-baseline` in `vcpkg.json`, refresh these copies from
`vcpkg/ports/<name>` and re-apply the changes above.
