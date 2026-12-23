cmake_minimum_required(VERSION 3.20)
project(DiabolikPort VERSION 0.2.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

include(cmake/BuildLock.cmake)

# Use ccache when available so regenerated translation units rebuild quickly.
option(VITARECOMP_CCACHE "Compile through ccache when installed" ON)
if(VITARECOMP_CCACHE AND NOT CMAKE_CXX_COMPILER_LAUNCHER)
    find_program(VITARECOMP_CCACHE_PROGRAM ccache)
    if(VITARECOMP_CCACHE_PROGRAM)
        set(CMAKE_CXX_COMPILER_LAUNCHER "${VITARECOMP_CCACHE_PROGRAM}")
        message(STATUS "Compiling through ${VITARECOMP_CCACHE_PROGRAM}")
    endif()
endif()

# Cap concurrent compiles of generated AOT translation units to fit in 16 GB RAM
# without memory thrashing (1 concurrent generated TU per 4 GiB of RAM).
cmake_host_system_information(RESULT _vitarecomp_memory_mib QUERY TOTAL_PHYSICAL_MEMORY)
math(EXPR _vitarecomp_default_jobs "${_vitarecomp_memory_mib} / 4096")
if(_vitarecomp_default_jobs LESS 1)
    set(_vitarecomp_default_jobs 1)
endif()
set(VITARECOMP_GENERATED_JOBS "${_vitarecomp_default_jobs}" CACHE STRING
    "Maximum concurrent compiles of generated AOT units (Ninja generators only)")
if(NOT VITARECOMP_GENERATED_JOBS MATCHES "^[1-9][0-9]*$")
    message(FATAL_ERROR "VITARECOMP_GENERATED_JOBS must be a positive integer")
endif()
set_property(GLOBAL APPEND PROPERTY JOB_POOLS vitarecomp_generated=${VITARECOMP_GENERATED_JOBS})

set(VITARECOMP_GENERATED_OPT_LEVEL "2" CACHE STRING
    "Optimization level for generated AOT units (0, 1, 2, 3, s, g)")
option(VITARECOMP_BUILD_TESTS "Build VitaRecomp unit tests" ON)
option(VITARECOMP_BUILD_SDL2 "Link SDL2 into HLE/target builds when available" ON)
set(VITARECOMP_TARGET "" CACHE STRING
    "Game target to build from targets/<name> (e.g. limited_v, more_blood); empty builds tools, HLE, and tests")

# Core static recompiler & ARMv7 runtime library.
add_library(vitarecomp_core OBJECT
    src/arm_decoder.cpp
    src/arm_interpreter.cpp
    src/guest_memory.cpp
    src/neon_exec.cpp
    src/nid_registry.cpp
    src/program_analysis.cpp
    src/runtime.cpp
    src/vita_elf.cpp
)
target_include_directories(vitarecomp_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_compile_definitions(vitarecomp_core PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:_CRT_SECURE_NO_WARNINGS>)
if(MSVC)
    target_compile_options(vitarecomp_core PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(vitarecomp_core PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endif()

# Reusable PS Vita HLE runtime (shared across Limited V Edition & More,Blood).
add_subdirectory(hle)

# Recompiler CLI tools.
add_executable(vita_analyze tools/vita_analyze.cpp)
target_link_libraries(vita_analyze PRIVATE vitarecomp_core)
target_compile_definitions(vita_analyze PRIVATE
    VITARECOMP_DEFAULT_NIDS_CSV="${CMAKE_CURRENT_SOURCE_DIR}/configs/vita_nids.csv")

add_executable(vita_recomp tools/vita_recomp.cpp)
target_link_libraries(vita_recomp PRIVATE vitarecomp_core)
target_compile_definitions(vita_recomp PRIVATE
    VITARECOMP_DEFAULT_NIDS_CSV="${CMAKE_CURRENT_SOURCE_DIR}/configs/vita_nids.csv")

# Game-specific targets (targets/limited_v, targets/more_blood).
add_subdirectory(targets)

if(VITARECOMP_BUILD_TESTS)
    enable_testing()
    add_executable(vitarecomp_tests tests/test_recompiler.cpp)
    target_link_libraries(vitarecomp_tests PRIVATE vitarecomp_core vita_hle)
    add_dependencies(vitarecomp_tests vita_analyze vita_recomp)
    target_compile_definitions(vitarecomp_tests PRIVATE
        VITARECOMP_ANALYZE_PATH="$<TARGET_FILE:vita_analyze>"
        VITARECOMP_RECOMP_PATH="$<TARGET_FILE:vita_recomp>"
        VITARECOMP_DEFAULT_NIDS_CSV="${CMAKE_CURRENT_SOURCE_DIR}/configs/vita_nids.csv")
    add_test(NAME vitarecomp_tests COMMAND vitarecomp_tests)
endif()
