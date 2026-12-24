# MUA3 Native for Android (arm64): the game runtime as libmain.so, loaded by SDL's activity.
#   scripts/android/build.ps1 configures and builds this with the NDK; scripts/android/build_apk.py makes the APK.
# The Windows build (../CMakeLists.txt) is separate and does not include this folder.
cmake_minimum_required(VERSION 3.24)
project(MUA3Android LANGUAGES C CXX ASM)

if(NOT ANDROID)
    message(FATAL_ERROR "Configure with the NDK's android.toolchain.cmake (see scripts/android/build.ps1)")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

set(ROOT ${CMAKE_CURRENT_SOURCE_DIR}/..)
set(SRC ${ROOT}/src)
set(EXT ${ROOT}/external)

add_subdirectory(${EXT}/dynarmic/externals/fmt ${CMAKE_BINARY_DIR}/fmt EXCLUDE_FROM_ALL)

# SDL3 (window, input, audio): a shared library beside libmain.so, loaded by SDL's own activity (its Java side is
# compiled into the APK by scripts/android/build_apk.py).
set(SDL_SHARED ON CACHE BOOL "" FORCE)
set(SDL_STATIC OFF CACHE BOOL "" FORCE)
set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
set(SDL_EXAMPLES OFF CACHE BOOL "" FORCE)
add_subdirectory(${EXT}/SDL ${CMAKE_BINARY_DIR}/SDL EXCLUDE_FROM_ALL)

execute_process(COMMAND git describe --tags --always --dirty WORKING_DIRECTORY "${ROOT}"
                OUTPUT_VARIABLE MUA3_VERSION OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
set(MUA3_VERSION_NAME "" CACHE STRING "Version shown by release builds (empty: git describe)")
if(MUA3_VERSION_NAME)
    set(MUA3_VERSION "${MUA3_VERSION_NAME}")
endif()
if(NOT MUA3_VERSION)
    set(MUA3_VERSION "dev")
endif()

# The runtime shared with Windows. Left out: the Direct3D renderer, the recompiled-code CPU (the game's own code
# runs directly here: core/cpu/direct), and Windows-only tools.
file(GLOB_RECURSE CORE_SOURCES CONFIGURE_DEPENDS ${SRC}/core/*.cpp ${SRC}/gpu/*.cpp)
list(FILTER CORE_SOURCES EXCLUDE REGEX "gpu/d3d11/|core/cpu/cpu_dynarmic|core/cpu/recomp/")
# Not ported yet (src/android/stubs.cpp stands in): LAN play's sockets. Code mods have their own file here
# (src/android/mods_exefs_android.cpp): the Windows one builds a patch module with a compiler.
list(FILTER CORE_SOURCES EXCLUDE REGEX "services/bsd\\.cpp|services/ldn\\.cpp|hle/ldn_net\\.cpp|hle/mods_exefs\\.cpp")
file(GLOB ANDROID_SOURCES CONFIGURE_DEPENDS ${SRC}/android/*.cpp)

add_library(main SHARED
    ${SRC}/common/common.cpp
    ${SRC}/crypto/crypto.cpp
    ${SRC}/loader/storage.cpp
    ${SRC}/loader/formats.cpp
    ${SRC}/loader/installer.cpp
    ${SRC}/loader/verify.cpp
    ${CORE_SOURCES}
    ${SRC}/core/cpu/direct/direct_stubs.S
    ${SRC}/platform/input.cpp
    ${SRC}/platform/audio.cpp
    ${SRC}/app/debug_chapter.cpp
    ${SRC}/app/debug_hero.cpp
    ${ANDROID_SOURCES})
# src/android/compat first: its windows.h and friends stand in for the few small Win32 calls shared code makes.
target_include_directories(main PRIVATE ${SRC}/android/compat ${SRC} ${EXT}/imgui)
# (Achievements need RecompLauncher for Android to start the game: not built in yet.)
target_compile_definitions(main PRIVATE MUA3_WITH_JIT=0 MUA3_WITH_ACHIEVEMENTS=0 NOMINMAX)
# (the version only where it is used: a new version then rebuilds two files, not everything)
set_source_files_properties(${SRC}/android/crash_android.cpp ${SRC}/common/crash.cpp
                            PROPERTIES COMPILE_DEFINITIONS MUA3_VERSION="${MUA3_VERSION}")
set_source_files_properties(${SRC}/core/cpu/direct/direct_stubs.S PROPERTIES COMPILE_OPTIONS "")
target_compile_options(main PRIVATE $<$<COMPILE_LANGUAGE:CXX>:-include${SRC}/android/compat/crt_names.h>)
target_compile_options(fmt PRIVATE -include cstdlib) # (this fmt uses malloc without it)
target_compile_options(main PRIVATE -fdeclspec)
target_compile_options(main PRIVATE -march=armv8-a+crypto -fno-strict-aliasing -ffp-contract=off
                                    -Wno-unused-value -Wno-nonportable-include-path)
target_link_libraries(main PRIVATE fmt::fmt SDL3::SDL3-shared vulkan log android mediandk)
# (--no-dependent-libraries: shared files name Windows libraries in #pragma comment(lib))
target_link_options(main PRIVATE -Wl,--no-undefined -Wl,--no-dependent-libraries)
