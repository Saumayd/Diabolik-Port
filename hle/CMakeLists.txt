add_library(vita_hle STATIC
    src/hle_runtime.cpp
    src/sce_kernel.cpp
    src/sce_libc.cpp
    src/sce_iofilemgr.cpp
    src/sce_gxm.cpp
    src/sce_display.cpp
    src/sce_ctrl_touch.cpp
    src/sce_audio_av.cpp
    src/sce_power.cpp
    src/sce_apputil.cpp
    src/sce_sysmodule.cpp
    src/sce_systemgesture.cpp
    src/sce_commondialog.cpp
    src/save_dialog.cpp
    src/sce_fios2.cpp
    src/sce_motion.cpp
    src/sce_nptrophy.cpp
    src/sce_rtcuser.cpp
    src/sce_screenshot.cpp
    src/sce_videodecuser.cpp
    src/sce_displayuser.cpp
    src/sce_threadmgrcoredumptime.cpp
)

target_include_directories(vita_hle
    PUBLIC
        ${CMAKE_CURRENT_SOURCE_DIR}/include
        ${CMAKE_SOURCE_DIR}/include
)

target_compile_definitions(vita_hle PRIVATE
    $<$<CXX_COMPILER_ID:MSVC>:_CRT_SECURE_NO_WARNINGS>)

if(MSVC)
    target_compile_options(vita_hle PRIVATE /W4 /permissive- /EHsc)
else()
    target_compile_options(vita_hle PRIVATE -Wall -Wextra -Wpedantic -Wshadow)
endif()

if(WIN32)
    target_sources(vita_hle PRIVATE src/gxm_d3d11.cpp)
    target_link_libraries(vita_hle PRIVATE d3d11 d3dcompiler)
endif()

if(VITARECOMP_BUILD_SDL2)
    find_package(SDL2 CONFIG QUIET)
    if(SDL2_FOUND)
        target_link_libraries(vita_hle PUBLIC SDL2::SDL2)
        target_compile_definitions(vita_hle PUBLIC VITAHLE_HAS_SDL2=1)
    endif()
endif()

if(WIN32)
    option(VITARECOMP_USE_WMF "Use native Windows Media Foundation H.264 decoder instead of FFmpeg" ON)
else()
    option(VITARECOMP_USE_WMF "Use native Windows Media Foundation H.264 decoder instead of FFmpeg" OFF)
endif()

if(WIN32 AND VITARECOMP_USE_WMF)
    target_link_libraries(vita_hle PRIVATE mfplat mfuuid wmcodecdspuuid ole32)
    set_property(TARGET vita_hle PROPERTY VITAHLE_HAS_WMF TRUE)
    set_source_files_properties(src/sce_videodecuser.cpp PROPERTIES
        COMPILE_DEFINITIONS VITAHLE_HAS_WMF=1)
else()
    get_filename_component(VITARECOMP_COMPILER_BIN "${CMAKE_CXX_COMPILER}" DIRECTORY)
    find_path(VITARECOMP_AVCODEC_INCLUDE_DIR libavcodec/avcodec.h
        HINTS "${VITARECOMP_COMPILER_BIN}/../include")
    find_library(VITARECOMP_AVCODEC_LIBRARY avcodec HINTS "${VITARECOMP_COMPILER_BIN}/../lib")
    find_library(VITARECOMP_AVUTIL_LIBRARY avutil HINTS "${VITARECOMP_COMPILER_BIN}/../lib")
    find_library(VITARECOMP_SWSCALE_LIBRARY swscale HINTS "${VITARECOMP_COMPILER_BIN}/../lib")
    if(VITARECOMP_AVCODEC_INCLUDE_DIR AND VITARECOMP_AVCODEC_LIBRARY
       AND VITARECOMP_AVUTIL_LIBRARY AND VITARECOMP_SWSCALE_LIBRARY)
        target_include_directories(vita_hle SYSTEM PRIVATE ${VITARECOMP_AVCODEC_INCLUDE_DIR})
        target_link_libraries(vita_hle PRIVATE ${VITARECOMP_AVCODEC_LIBRARY}
            ${VITARECOMP_AVUTIL_LIBRARY} ${VITARECOMP_SWSCALE_LIBRARY})
        set_property(TARGET vita_hle PROPERTY VITAHLE_HAS_FFMPEG TRUE)
        set_source_files_properties(src/sce_videodecuser.cpp PROPERTIES
            COMPILE_DEFINITIONS VITAHLE_HAS_FFMPEG=1)
    endif()
endif()
