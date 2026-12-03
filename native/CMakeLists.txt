# Mario Party 5, native (docs/NATIVE_PLAN.md): the game's code translated by WiiCompiled, linked
# with this runtime and aurora. Adapted from HMMMGC's runtime/CMakeLists.txt (GPL-3.0).
#
#   tools/build_native.py   translates the disc and configures/builds this project
cmake_minimum_required(VERSION 3.25)
project(mp5_native LANGUAGES C CXX ASM)
if(WIN32)
    enable_language(RC)
endif()

set(WIICOMPILED_DIR "" CACHE PATH "a WiiCompiled checkout: its guest ABI headers and its copy of aurora")
set(TRANSLATED_GAME_DIR "" CACHE PATH "what the translator wrote for MP5 (main.dol + the REL pack)")
set(REL_PACK_DIR "" CACHE PATH "tools/mp5_rel_pack.py's output (rel_homes.inc)")
set(X86_CPU_PROFILE "v3" CACHE STRING "x86-64 micro-architecture level (v2 or v3)")

set(WIICOMPILED_RUNTIME_DIR "${WIICOMPILED_DIR}/runtime")
set(AURORA_DIR "${WIICOMPILED_DIR}/aurora-main")
if(NOT IS_DIRECTORY "${WIICOMPILED_RUNTIME_DIR}/include/guest_abi" OR NOT IS_DIRECTORY "${AURORA_DIR}/include/aurora")
    message(FATAL_ERROR "WIICOMPILED_DIR must be a WiiCompiled checkout (with runtime/ and aurora-main/)")
endif()
if(NOT EXISTS "${TRANSLATED_GAME_DIR}/data_sections_init.cpp")
    message(FATAL_ERROR "TRANSLATED_GAME_DIR must hold the translator's output")
endif()
if(NOT EXISTS "${REL_PACK_DIR}/rel_homes.inc")
    message(FATAL_ERROR "REL_PACK_DIR must hold rel_homes.inc (tools/mp5_rel_pack.py)")
endif()

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()
if(NOT CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    message(FATAL_ERROR "the translated code is written for Clang (set CMAKE_CXX_COMPILER=clang++)")
endif()

# The game's floating point as the console's: no contraction into fused operations, no reordering.
set(strict_floating_point -fno-fast-math -ffp-contract=off)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    list(APPEND strict_floating_point -march=x86-64-${X86_CPU_PROFILE})
endif()

# The translated game.
file(GLOB translated_shards CONFIGURE_DEPENDS
     "${TRANSLATED_GAME_DIR}/build_shards/base_common/*.cpp"
     "${TRANSLATED_GAME_DIR}/build_shards/base_registration/*.cpp"
     "${TRANSLATED_GAME_DIR}/build_shards/base_dispatch/*.cpp")
# The data blobs are ELF assembly; on Windows the read-only section is .rdata.
set(translated_blobs "${TRANSLATED_GAME_DIR}/data_sections_init_blobs.S")
if(WIN32)
    file(READ "${translated_blobs}" blobs_assembly)
    string(REPLACE ".section .rodata,\"a\",@progbits" ".section .rdata,\"dr\"" blobs_assembly "${blobs_assembly}")
    string(REPLACE ".section .note.GNU-stack,\"\",@progbits" "" blobs_assembly "${blobs_assembly}")
    set(translated_blobs "${CMAKE_BINARY_DIR}/data_sections_init_blobs_coff.S")
    file(WRITE "${translated_blobs}" "${blobs_assembly}")
    set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${TRANSLATED_GAME_DIR}/data_sections_init_blobs.S")
endif()
add_library(translated_game OBJECT
    ${translated_shards}
    "${TRANSLATED_GAME_DIR}/data_sections_init.cpp"
    "${translated_blobs}")
target_include_directories(translated_game PRIVATE
    "${WIICOMPILED_RUNTIME_DIR}/include"
    "${TRANSLATED_GAME_DIR}"
    "${TRANSLATED_GAME_DIR}/build_shards/base_common")
target_compile_options(translated_game PRIVATE ${strict_floating_point} -O2 -fno-slp-vectorize -w)

# WiiCompiled's floating-point and quantized load/store helpers.
add_library(wiicompiled_isa_helpers OBJECT
    "${WIICOMPILED_RUNTIME_DIR}/src/fpu_helpers.cpp"
    "${WIICOMPILED_RUNTIME_DIR}/src/ppc_quantized.cpp")
target_include_directories(wiicompiled_isa_helpers PRIVATE "${WIICOMPILED_RUNTIME_DIR}/include")
target_compile_options(wiicompiled_isa_helpers PRIVATE ${strict_floating_point} -O2 -fno-slp-vectorize -w)

# aurora: graphics, controllers and the memory card. The runtime has its own disc and video
# interface.
set(AURORA_DAWN_PROVIDER package CACHE STRING "" FORCE)
set(AURORA_SDL3_PROVIDER vendor CACHE STRING "" FORCE)
set(AURORA_ENABLE_GX ON CACHE BOOL "" FORCE)
set(AURORA_ENABLE_DVD OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_CARD ON CACHE BOOL "" FORCE)
set(AURORA_ENABLE_THP ON CACHE BOOL "" FORCE)
set(AURORA_ENABLE_RMLUI OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(AURORA_ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
set(AURORA_TARGET_RVL OFF CACHE BOOL "" FORCE)
add_subdirectory("${AURORA_DIR}" "${CMAKE_BINARY_DIR}/aurora" EXCLUDE_FROM_ALL SYSTEM)

# The runtime: everything of ours, nothing from the disc (docs/RELEASE_PLAN.md). A static library
# so the release can ship it and the player's PC links the game into it. Linked whole: save-state
# modules and native overrides register themselves from objects nothing else refers to.
file(GLOB_RECURSE runtime_sources CONFIGURE_DEPENDS src/*.cpp src/*.S)
add_library(mp5_runtime STATIC ${runtime_sources})
target_include_directories(mp5_runtime PUBLIC src "${WIICOMPILED_RUNTIME_DIR}/include")
target_compile_options(mp5_runtime PRIVATE ${strict_floating_point} -Wall -Wextra -Wno-unused-parameter)
target_link_libraries(mp5_runtime PUBLIC wiicompiled_isa_helpers aurora::core aurora::gx aurora::vi
                                         aurora::pad aurora::card aurora::thp imgui zstd::libzstd)
if(WIN32)
    # VirtualAlloc2 and MapViewOfFile3 (guest_memory_windows.cpp), and the crash reports' stack walk.
    target_link_libraries(mp5_runtime PUBLIC onecore dbghelp psapi winmm winhttp bcrypt ws2_32
                                             ole32 oleaut32 shell32)
endif()

# An exe: the runtime with a game side (the translated game, or none).
function(mp5_program name)
    add_executable(${name} ${ARGN})
    target_compile_options(${name} PRIVATE ${strict_floating_point})
    # (CMake's WHOLE_ARCHIVE feature writes --push-state, which lld for MinGW does not take.)
    target_link_libraries(${name} PRIVATE -Wl,--whole-archive mp5_runtime -Wl,--no-whole-archive mp5_runtime)
    if(WIN32)
        # A fixed image base (no ASLR): save states (save_state.h) hold return addresses into this
        # program on the game's stacks, so it must load at the same address in every run.
        target_link_options(${name} PRIVATE -static -Wl,--disable-dynamicbase)
        target_sources(${name} PRIVATE windows/mp5-native.rc)
    else()
        target_link_options(${name} PRIVATE -rdynamic)
    endif()
endfunction()

# The game: the runtime and the translated code from the player's disc.
mp5_program(mp5-native game/rel_homes.cpp)
target_include_directories(mp5-native PRIVATE "${REL_PACK_DIR}")
target_link_libraries(mp5-native PRIVATE translated_game)

# No game yet: the exe of a release (select the disc, build the game in the folder).
mp5_program(mp5-setup game/no_game.cpp)
