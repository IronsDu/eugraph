set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE static)
set(VCPKG_LIBRARY_LINKAGE static)

# Windows CI builds the Release configuration and only needs release packages.
# Skipping the debug configuration roughly halves cold dependency build time.
set(VCPKG_BUILD_TYPE release)
