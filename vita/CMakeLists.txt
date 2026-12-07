# PS Vita build of ReiPan-SimplifiedChinese
#   Original Simplified Chinese project: https://github.com/kasumi-ko/ReiPan-SimplifiedChinese (kasumi-ko)
#   Upstream:                             https://github.com/Mikompilation/ReiPan
#   License: GNU AGPL-3.0 (see ../LICENSE)
#
# The game code and PS2 SDK layer are compiled from this repository (..).  The only
# parts replaced for the Vita are the host-side pieces that need a desktop GPU or
# desktop UI: the SDL_GPU renderer (reipan_renderer.cpp), the ImGui/RmlUi menus
# and the ImGui debug windows.  Their replacements live in ./src.

cmake_minimum_required(VERSION 3.20)

if(NOT DEFINED CMAKE_TOOLCHAIN_FILE)
    if(DEFINED ENV{VITASDK})
        set(CMAKE_TOOLCHAIN_FILE "$ENV{VITASDK}/share/vita.toolchain.cmake" CACHE PATH "toolchain file")
    else()
        message(FATAL_ERROR "Please define VITASDK to point to your SDK path!")
    endif()
endif()

project(ReiPanVita LANGUAGES C CXX)
include("$ENV{VITASDK}/share/vita.cmake" REQUIRED)

set(VITA_APP_NAME "Zero3 CHS")
set(VITA_TITLEID  "ZERO30CHS")
set(VITA_VERSION  "00.01")
set(VITA_MKSFOEX_FLAGS "${VITA_MKSFOEX_FLAGS} -d ATTRIBUTE2=12")  # extended memory mode

set(REIPAN_DIR "${CMAKE_CURRENT_SOURCE_DIR}/.." CACHE PATH "ReiPan-SimplifiedChinese sources (this repository)")
if(NOT EXISTS "${REIPAN_DIR}/src/system/os/system.c")
    message(FATAL_ERROR "ReiPan sources not found in ${REIPAN_DIR}; build from vita/ inside the repository")
endif()

set(CMAKE_C_STANDARD 23)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

list(APPEND CMAKE_MODULE_PATH "${REIPAN_DIR}/cmake")
set(BUILD_SHARED_LIBS OFF)

# ── third-party ──────────────────────────────────────────────────────────────
find_package(SDL3 REQUIRED CONFIG)
find_package(ZLIB REQUIRED)
if(NOT TARGET ZLIB::ZLIBSTATIC)
    add_library(ZLIB::ZLIBSTATIC ALIAS ZLIB::ZLIB)
endif()
include(cglm)     # FetchContent, same version as upstream
set(SPDLOG_USE_STD_FORMAT OFF CACHE BOOL "" FORCE)
set(SPDLOG_NO_TLS ON CACHE BOOL "" FORCE)
set(SPDLOG_NO_THREAD_ID ON CACHE BOOL "" FORCE)
set(SPDLOG_FWRITE_UNLOCKED OFF CACHE BOOL "" FORCE)  # not declared by Vita newlib
include(spdlog)   # FetchContent, same version as upstream
# newlib only declares fileno() & co. with the POSIX/GNU feature macros on.
target_compile_definitions(spdlog PRIVATE _GNU_SOURCE=1)

# ── ReiPan sources ───────────────────────────────────────────────────────────
file(GLOB_RECURSE REIPAN_TRANSLATION_UNITS CONFIGURE_DEPENDS
    "${REIPAN_DIR}/src/*.c"
    "${REIPAN_DIR}/src/*.cpp")

# Desktop-only host pieces, replaced by ./src.
list(FILTER REIPAN_TRANSLATION_UNITS EXCLUDE REGEX "/src/reipan/rendering/reipan_renderer\\.cpp$")
list(FILTER REIPAN_TRANSLATION_UNITS EXCLUDE REGEX "/src/reipan/reipan_ui/")
list(FILTER REIPAN_TRANSLATION_UNITS EXCLUDE REGEX "/src/reipan/debug/reipan_(events_window|warp)\\.cpp$")
list(FILTER REIPAN_TRANSLATION_UNITS EXCLUDE REGEX "/src/reipan/io/reipan_xbox_motors\\.cpp$")

# FF3 is C++ throughout; upstream builds every .c as C++ too.
set_source_files_properties(${REIPAN_TRANSLATION_UNITS} PROPERTIES LANGUAGE CXX)

# ── Vita host layer ──────────────────────────────────────────────────────────
file(GLOB VITA_SOURCES CONFIGURE_DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp")

# Every renderer / UI entry point not yet implemented in ./src gets a no-op body,
# regenerated whenever ./src changes, so the port links at every stage.
set(GEN_DIR "${CMAKE_CURRENT_BINARY_DIR}/generated")
set(STUB_HEADERS
    "${REIPAN_DIR}/src/reipan/rendering/reipan_renderer.h"
    "${REIPAN_DIR}/src/reipan/reipan_ui/reipan_ui.h"
    "${REIPAN_DIR}/src/reipan/reipan_ui/reipan_rml_pause.h"
    "${REIPAN_DIR}/src/reipan/reipan_ui/reipan_rml_options.h"
    "${REIPAN_DIR}/src/reipan/reipan_ui/reipan_rml_gamefiles.h"
    "${REIPAN_DIR}/src/reipan/reipan_ui/reipan_rmlui.h"
    "${REIPAN_DIR}/src/reipan/io/reipan_xbox_motors.h"
    "${REIPAN_DIR}/src/reipan/debug/reipan_warp.h"
    "${REIPAN_DIR}/src/reipan/reipan_debug.h")
find_package(Python3 REQUIRED COMPONENTS Interpreter)
add_custom_command(
    OUTPUT "${GEN_DIR}/vita_stubs.cpp"
    COMMAND ${CMAKE_COMMAND} -E make_directory "${GEN_DIR}"
    COMMAND Python3::Interpreter "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_stubs.py"
            --out "${GEN_DIR}/vita_stubs.cpp"
            --src-root "${REIPAN_DIR}/src"
            --implemented ${VITA_SOURCES}
            --headers ${STUB_HEADERS}
    DEPENDS "${CMAKE_CURRENT_SOURCE_DIR}/tools/gen_stubs.py" ${VITA_SOURCES} ${STUB_HEADERS}
    VERBATIM)

add_executable(ReiPanVita
    ${REIPAN_TRANSLATION_UNITS}
    ${VITA_SOURCES}
    "${GEN_DIR}/vita_stubs.cpp")

set(PROJECT_NAME_FOR_VERSION "${PROJECT_NAME}")
set(REIPAN_RELEASE_VERSION "vita-${VITA_VERSION}")
set(REIPAN_PROJECT_AUTHOR "kasumi-ko / Mikompilation (Vita build: unofficial)")
set(REIPAN_PROJECT_URL "https://github.com/kasumi-ko/ReiPan-SimplifiedChinese")
configure_file("${REIPAN_DIR}/cmake/reipan_version.h.in" "${GEN_DIR}/reipan_version.h" @ONLY)

target_include_directories(ReiPanVita PRIVATE
    "${REIPAN_DIR}/src"
    "${REIPAN_DIR}/src/sdk"
    "${REIPAN_DIR}/src/main"
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${GEN_DIR}")

# Same as upstream: the EE base types and C runtime are ambient in every TU.
# vita_prefix.h guards newlib's 32-bit u_long, then includes ReiPan's pc_prefix.h.
target_compile_options(ReiPanVita PRIVATE
    -include "${CMAKE_CURRENT_SOURCE_DIR}/src/vita_prefix.h")

target_compile_definitions(ReiPanVita PRIVATE
    REIPAN_SLPS_25544_CHS=1
    # No REIPAN_NATIVE_60_HZ: the PS2's own 30 Hz (two V-blanks a tick).  At
    # 60 Hz a tick is 1/60 s of game time, so a Vita frame of 26-33 ms played
    # the game in slow motion; at 30 Hz the same frame keeps real time.
    REIPAN_VITA=1)

# The build for playing: no debug switches file, no sampled timers, and only
# warnings and errors in reipan.log.  -DVITA_FINAL=OFF for a measuring build.
option(VITA_FINAL "Release build without debug switches, timers or the perf log" ON)
if(VITA_FINAL)
    target_compile_definitions(ReiPanVita PRIVATE VITA_FINAL=1)
endif()

target_compile_options(ReiPanVita PRIVATE
    -mcpu=cortex-a9 -mfpu=neon -mfloat-abi=hard
    -fno-strict-aliasing
    # The ARM EABI default sizes an enum to its values; ReiPan was written for
    # 4-byte enums (the EE->IOP command queue walks IOP_COMMAND_ENUM words).
    -fno-short-enums
    -ffunction-sections -fdata-sections
    $<$<COMPILE_LANGUAGE:CXX>:-fpermissive>
    -Wno-psabi)
# Upstream code is compiled as-is; keep its warnings out of the Vita log.
set_source_files_properties(${REIPAN_TRANSLATION_UNITS} PROPERTIES COMPILE_OPTIONS "-w")

# __sce_headroom: room vita-elf-create needs after the code segment for the
# import/export tables; without it the data segment can start too close.
target_link_options(ReiPanVita PRIVATE -Wl,--gc-sections -Wl,-q -Wl,--defsym=__sce_headroom=0x4000
    -Wl,--no-enum-size-warning)

# Movies: the MPEG-2 decoder from scripts/build_ffmpeg.sh.  vitasdk's own
# libavcodec has no MPEG-2 decoder, so ours is linked by path and its headers
# go ahead of vitasdk's.  Without it movies play their audio over black.
set(VITA_FFMPEG_DIR "${CMAKE_SOURCE_DIR}/deps/ffmpeg")
if(EXISTS "${VITA_FFMPEG_DIR}/lib/libavcodec.a")
    target_include_directories(ReiPanVita BEFORE PRIVATE "${VITA_FFMPEG_DIR}/include")
    target_compile_definitions(ReiPanVita PRIVATE REIPAN_HAVE_FFMPEG=1)
    target_link_libraries(ReiPanVita PRIVATE
        "${VITA_FFMPEG_DIR}/lib/libavcodec.a"
        "${VITA_FFMPEG_DIR}/lib/libswscale.a"
        "${VITA_FFMPEG_DIR}/lib/libavutil.a")
    message(STATUS "FFmpeg: ${VITA_FFMPEG_DIR} -- movie video enabled")
else()
    message(STATUS "FFmpeg: run scripts/build_ffmpeg.sh for movie video")
endif()

target_link_libraries(ReiPanVita PRIVATE
    SDL3::SDL3-static
    spdlog::spdlog
    cglm
    ZLIB::ZLIBSTATIC
    vitaGL
    vitashark
    SceShaccCgExt
    SceShaccCg_stub
    mathneon
    taihen_stub
    SceKernelDmacMgr_stub
    SceGxm_stub
    SceDisplay_stub
    SceAppMgr_stub
    SceAppUtil_stub
    SceCommonDialog_stub
    SceSysmodule_stub
    SceAvPlayer_stub
    ScePower_stub
    SceCtrl_stub
    SceTouch_stub
    SceMotion_stub
    SceHid_stub
    SceAudio_stub
    SceAudioIn_stub
    SceIofilemgr_stub
    SceProcessmgr_stub
    SceCamera_stub
    SceRtc_stub
    pthread
    m
    stdc++)

vita_create_self(eboot.bin ReiPanVita UNSAFE)
vita_create_vpk(${PROJECT_NAME}.vpk ${VITA_TITLEID} eboot.bin
    VERSION ${VITA_VERSION}
    NAME ${VITA_APP_NAME}
    # Bubble and LiveArea, made from assets/cover.webp by scripts/make_livearea.ps1.
    FILE ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/icon0.png sce_sys/icon0.png
    FILE ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/livearea/contents/bg.png sce_sys/livearea/contents/bg.png
    FILE ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/livearea/contents/startup.png sce_sys/livearea/contents/startup.png
    FILE ${CMAKE_CURRENT_SOURCE_DIR}/sce_sys/livearea/contents/template.xml sce_sys/livearea/contents/template.xml
    FILE ${REIPAN_DIR}/LICENSE LICENSE
    FILE ${CMAKE_CURRENT_SOURCE_DIR}/NOTICE.txt NOTICE.txt)
