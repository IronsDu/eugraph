# Build the same SpillContext as the server, without having to build the full query engine.
set(spill_source "${PROJECT_SOURCE_DIR}/src/query/physical_plan/spill/spill_context.cpp")
add_executable(windows_spill_repro spill_repro.cpp "${spill_source}")

# Only the ownership probe needs instrumentation. Insert a scope observer immediately
# after each file lock. Destructors run in reverse order, so it runs BEFORE unlock.
# Never write into src/ or link the instrumented copy into the server.
set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${spill_source}")
file(READ "${spill_source}" source)
string(REGEX REPLACE "(std::lock_guard<std::mutex>[ \t]+[a-zA-Z0-9_]+[({]file[.]io_mutex_[)}];)"
    "\\1 LockOwnerCheck owner_check(__func__);" observed "${source}")
file(WRITE "${CMAKE_CURRENT_BINARY_DIR}/observed_spill.inc" "${observed}")
add_executable(windows_spill_owner_repro spill_repro.cpp)
target_compile_definitions(windows_spill_owner_repro PRIVATE OBSERVE_SPILL_LOCKS)
target_include_directories(windows_spill_owner_repro PRIVATE "${CMAKE_CURRENT_BINARY_DIR}")

foreach(target windows_spill_repro windows_spill_owner_repro)
    target_sources(${target} PRIVATE "${PROJECT_SOURCE_DIR}/src/common/types/query_error.cpp")
    target_include_directories(${target} PRIVATE "${PROJECT_SOURCE_DIR}/src")
    target_link_libraries(${target} PRIVATE Folly::folly Folly::folly_deps GTest::gtest_main)
endforeach()
