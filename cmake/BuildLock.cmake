# Serialize builds of one build directory on Unix Ninja generators.
option(VITARECOMP_BUILD_LOCK "Allow only one Ninja at a time per build directory" ON)

if(NOT CMAKE_GENERATOR MATCHES "Ninja" OR NOT CMAKE_HOST_UNIX)
    return()
endif()

set(_vitarecomp_wrapper "${CMAKE_BINARY_DIR}/ninja-locked")
if(NOT CMAKE_MAKE_PROGRAM STREQUAL _vitarecomp_wrapper)
    set(VITARECOMP_REAL_NINJA "${CMAKE_MAKE_PROGRAM}" CACHE FILEPATH
        "Ninja executable run by the build lock wrapper" FORCE)
endif()

if(VITARECOMP_BUILD_LOCK)
    configure_file("${CMAKE_CURRENT_LIST_DIR}/ninja_locked.py.in" "${_vitarecomp_wrapper}" @ONLY
        FILE_PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE GROUP_READ GROUP_EXECUTE
                         WORLD_READ WORLD_EXECUTE)
    set(CMAKE_MAKE_PROGRAM "${_vitarecomp_wrapper}" CACHE FILEPATH "" FORCE)
else()
    set(CMAKE_MAKE_PROGRAM "${VITARECOMP_REAL_NINJA}" CACHE FILEPATH "" FORCE)
endif()
