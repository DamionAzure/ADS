cmake_minimum_required(VERSION 3.15)
project(ads C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

# The library — this is the artifact any language links against or dlopens.
add_library(ads SHARED
    src/ads_region.c
    src/ads_synchronizer.c
    src/ads_state_table.c
    src/ads_allocator.c
    src/ads_dispatcher.c
    src/ads_api.c
)

# The shared-library SOVERSION IS the ABI version, read from the one place it
# is defined (src/ads_internal.h) so the two can never disagree. On Linux
# this makes the dynamic loader refuse to bind a program built against
# libads.so.3 to some other libads.so.N -- a second line of defence behind
# the region's own version + layout-fingerprint check.
file(STRINGS src/ads_internal.h _abi_line REGEX "^#define ADS_ABI_VERSION [0-9]+u")
string(REGEX REPLACE ".*ADS_ABI_VERSION ([0-9]+)u.*" "\\1" ADS_ABI "${_abi_line}")
if (NOT ADS_ABI MATCHES "^[0-9]+$")
    message(FATAL_ERROR "could not read ADS_ABI_VERSION from src/ads_internal.h")
endif()
message(STATUS "ADS ABI version ${ADS_ABI}")
set_target_properties(ads PROPERTIES VERSION ${ADS_ABI}.0.0 SOVERSION ${ADS_ABI})

target_include_directories(ads PUBLIC include)
target_compile_definitions(ads PRIVATE ADS_BUILD_DLL)

if (WIN32)
    set_target_properties(ads PROPERTIES OUTPUT_NAME "ads")
else()
    set_target_properties(ads PROPERTIES OUTPUT_NAME "ads")
    target_compile_options(ads PRIVATE -fvisibility=hidden -Wall -Wextra)
endif()

if (UNIX)
    find_package(Threads REQUIRED)
    target_link_libraries(ads PRIVATE Threads::Threads)
endif()

if (UNIX AND NOT APPLE)
    # shm_open/shm_unlink/ftruncate live in librt on glibc < 2.34 (still
    # common on e.g. older enterprise distros); glibc >= 2.34 folded them
    # into libc so this is a no-op there, but linking it is harmless and
    # keeps the build portable either way. macOS's libc already has them.
    target_link_libraries(ads PRIVATE rt)
endif()

# ── Example ──────────────────────────────────────────────────────────────
add_executable(ads_example examples/example.c)
target_link_libraries(ads_example PRIVATE ads)
target_include_directories(ads_example PRIVATE include)

# ── Tests and benchmarks ─────────────────────────────────────────────────
# Tests are compiled together with the sources (several need internal
# symbols the shared library deliberately hides), by tests/run_all.py,
# which also fails on any "[FAIL]" line -- most tests print failures but
# historically returned 0.
enable_testing()
find_package(Python3 COMPONENTS Interpreter)
if (Python3_FOUND AND UNIX)
    add_test(NAME ads_tests
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tests/run_all.py --cc ${CMAKE_C_COMPILER}
             WORKING_DIRECTORY ${CMAKE_CURRENT_SOURCE_DIR})
    add_test(NAME ads_abi_exports
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/abi_tools.py check $<TARGET_FILE:ads>)
    add_test(NAME ads_def_current
             COMMAND ${Python3_EXECUTABLE} -I ${CMAKE_CURRENT_SOURCE_DIR}/tools/abi_tools.py check-def)
    add_executable(bench_pingpong EXCLUDE_FROM_ALL bench/bench_pingpong.c)
    target_link_libraries(bench_pingpong PRIVATE ads)
    add_executable(bench_threads EXCLUDE_FROM_ALL bench/bench_threads.c)
    target_link_libraries(bench_threads PRIVATE ads m)
endif()
