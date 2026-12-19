# =============================================================================
# The Treasures of Montezuma - native recompilation for 64-bit Unix hosts
# =============================================================================
# The guest is 32-bit *semantics* (uint32_t addresses offset by RECOMP_MEM_BASE);
# the host is whatever 64-bit architecture compiles this project -- x86_64,
# aarch64, riscv64, loongarch64. No Wine, no -m32, no MSVC. The same command
# works on either machine, no toolchain file:
#
#   x86_64 Linux:   cmake -B build -DCMAKE_BUILD_TYPE=Release
#   arm64  Linux:   cmake -B build -DCMAKE_BUILD_TYPE=Release
#   cmake --build build -j"$(nproc)"
#
# Cross-compiling is supported but is not the normal path: see toolchains/.
#
# Two inputs deliberately live outside this repository:
#   recompiled C sources   src/game/recomp/gen/  (docs/RECOMPILED_CODE.md)
#   the game itself        exe + Data/ + Music/  (docs/GAME_DATA.md)
# Configure fails with an explanation if either is missing.
# =============================================================================

cmake_minimum_required(VERSION 3.20)
project(montezuma_recomp VERSION 0.1.3 LANGUAGES C)
if(IOS)
    # platform/ios/mz_ios_ui.m (import guide + device log) is Objective-C.
    enable_language(OBJC)
endif()

# Version string shown in the startup log and in the mobile bundle metadata.
# Until the port is playable end to end every release is a pre-release tag
# (v0.1.3-pre.1, v0.1.3-pre.2, v0.1.3-pre.3, ...); CI marks those GitHub
# releases as pre-releases. Override with -DMONTEZUMA_VERSION=... for a tag build.
set(MONTEZUMA_VERSION "${PROJECT_VERSION}-pre.8" CACHE STRING
    "Port version string (the git tag is v<MONTEZUMA_VERSION>)")

set(CMAKE_C_STANDARD 17)
set(CMAKE_C_STANDARD_REQUIRED ON)

# --- Host --------------------------------------------------------------------
if(NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
    message(FATAL_ERROR
        "This build requires a 64-bit host. The guest's 4 GB address space is "
        "mapped into a reserved region above 4 GB, which needs a 64-bit address "
        "space. Compile natively for x86_64/aarch64/riscv64/loongarch64 "
        "(do NOT use -m32).")
endif()
string(TOLOWER "${CMAKE_SYSTEM_PROCESSOR}" MONTEZUMA_HOST_ARCH)
if(CMAKE_CROSSCOMPILING)
    message(STATUS "cross build: ${CMAKE_HOST_SYSTEM_PROCESSOR} -> ${MONTEZUMA_HOST_ARCH}")
else()
    message(STATUS "native build: ${MONTEZUMA_HOST_ARCH} (no toolchain file needed)")
endif()

# "It builds on my machine but not on yours" is almost always a different
# compiler or libc, not a different CMake. Record what configured this tree
# so two builds can be compared line by line. Concrete example: crash_trace.c
# called _exit() without <unistd.h> and only compiled because glibc >= 2.40
# pulls <unistd.h> in through <signal.h> -> <bits/sigstksz.h>; an older glibc
# reports "implicit declaration of _exit".
message(STATUS "compiler: ${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}")
message(STATUS "  cc:     ${CMAKE_C_COMPILER}")
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
    execute_process(COMMAND getconf GNU_LIBC_VERSION
                    OUTPUT_VARIABLE _mz_libc OUTPUT_STRIP_TRAILING_WHITESPACE
                    ERROR_QUIET)
    if(NOT _mz_libc STREQUAL "")
        message(STATUS "  libc:   ${_mz_libc}")
    endif()
endif()

# --- Fixed guest memory base -------------------------------------------------
# RECOMP_MEM_BASE makes ADDR(va) a constant add instead of reloading g_mem_base
# after every store. guest_mem.c must mmap the guest's 4 GB at the same address
# (pass HLE_MEM_BASE to it; we define the same macro here). 16 TiB is free on
# 64-bit Linux with a 4-level page table (48-bit user VA). If a host refuses
# that address (a 39-bit VA kernel), configure with MONTEZUMA_DYNAMIC_MEM=ON and
# the host picks the base at run time; it is slower, not different.
set(MONTEZUMA_MEM_BASE "0x100000000000ull" CACHE STRING "Guest 4GB mapping base")
# Android arm64 kernels commonly run with a 39-bit user address space
# (512 GiB), where 16 TiB cannot be mapped at all; let the host pick the base
# there. Same behaviour, only every guest access reloads g_mem_base.
# iOS refuses the fixed 16 TiB slot too: on device mmap() with that hint either
# lands elsewhere (something already owns the range) or is outside the range the
# kernel maps for an app, and startup aborts with "cannot reserve the guest's
# 4 GB at 0x100000000000 (RECOMP_MEM_BASE): the range is in use". Pick the base
# at run time there as well (the same path Android uses).
if(ANDROID OR IOS)
    set(_mz_dyn_mem_default ON)
else()
    set(_mz_dyn_mem_default OFF)
endif()
option(MONTEZUMA_DYNAMIC_MEM "Let the host pick the guest mapping base" ${_mz_dyn_mem_default})
if(NOT MONTEZUMA_DYNAMIC_MEM)
    add_compile_definitions(RECOMP_MEM_BASE=${MONTEZUMA_MEM_BASE})
    message(STATUS "guest memory base: ${MONTEZUMA_MEM_BASE}")
else()
    message(STATUS "guest memory base: chosen at run time")
endif()

# --- SDL2 / SDL2_ttf (window, input, audio, fonts) ---------------------------
# Android, iOS and macOS link a prebuilt SDL stack described by
# MONTEZUMA_SDL2_DIR (cmake/PlatformSDL.cmake). Desktop Linux uses the
# distro's package config / pkg-config below.
if(ANDROID OR APPLE)
    include("${CMAKE_SOURCE_DIR}/cmake/PlatformSDL.cmake")
else()
# CMake ships no FindSDL2 module: SDL2 provides its own package config. Search
# CONFIG first so CMAKE_PREFIX_PATH / SDL2_DIR / PKG_CONFIG_PATH are honoured,
# with a pkg-config fallback for trees that only ship .pc files. A cached
# SDL2_DIR in an existing build tree beats any new prefix path: configure in a
# fresh build dir, or pass -U SDL2_DIR -U SDL2_INCLUDE_DIR -U SDL2_LIBRARY when
# switching installations.
find_package(SDL2 CONFIG QUIET)
if(NOT SDL2_FOUND)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(PC_SDL2 QUIET sdl2>=2.0.0)
        if(PC_SDL2_FOUND)
            set(SDL2_FOUND TRUE)
            set(SDL2_VERSION "${PC_SDL2_VERSION}")
            set(SDL2_INCLUDE_DIRS "${PC_SDL2_INCLUDE_DIRS}")
            set(SDL2_LIBRARIES "${PC_SDL2_LIBRARIES}")
        endif()
    endif()
endif()
if(NOT SDL2_FOUND)
    message(FATAL_ERROR
        "SDL2 not found. Install the development package:\n"
        "  Debian/Ubuntu   sudo apt install libsdl2-dev libsdl2-ttf-dev\n"
        "  Fedora          sudo dnf install SDL2-devel SDL2_ttf-devel\n"
        "  Arch            sudo pacman -S sdl2 sdl2_ttf\n"
        "  openSUSE        sudo zypper install libSDL2-devel libSDL2_ttf-devel\n"
        "Or point -DCMAKE_PREFIX_PATH=/path/to/prefix (or -DSDL2_DIR=...) at a\n"
        "custom SDL2, in a clean build directory.")
endif()

# A config package can report FOUND from a stale cached SDL2_DIR. Verify the
# chosen headers actually compile against the chosen libraries, and make the
# selection visible so a wrong -I path cannot silently win at build time.
foreach(_d IN LISTS SDL2_INCLUDE_DIRS)
    if(NOT IS_DIRECTORY "${_d}")
        message(FATAL_ERROR "SDL2 include dir does not exist: ${_d}\n"
                            "Reconfigure in a clean build directory.")
    endif()
endforeach()
if(NOT SDL2_LIBRARIES)
    message(FATAL_ERROR "SDL2_FOUND is true but SDL2_LIBRARIES is empty; "
                        "the SDL2 package config is broken.")
endif()
include(CheckCSourceCompiles)
set(_save_req_inc "${CMAKE_REQUIRED_INCLUDES}")
set(_save_req_lib "${CMAKE_REQUIRED_LIBRARIES}")
set(CMAKE_REQUIRED_INCLUDES ${SDL2_INCLUDE_DIRS})
set(CMAKE_REQUIRED_LIBRARIES ${SDL2_LIBRARIES})
check_c_source_compiles(
    "#include <SDL2/SDL.h>\nint main(void) { return SDL_Init(0); }"
    MONTEZUMA_SDL2_USABLE)
set(CMAKE_REQUIRED_INCLUDES "${_save_req_inc}")
set(CMAKE_REQUIRED_LIBRARIES "${_save_req_lib}")
unset(_save_req_inc)
unset(_save_req_lib)
if(NOT MONTEZUMA_SDL2_USABLE)
    message(FATAL_ERROR
        "SDL2 headers and libraries do not compile together.\n"
        "  version:  ${SDL2_VERSION}\n"
        "  includes: ${SDL2_INCLUDE_DIRS}\n"
        "  libs:     ${SDL2_LIBRARIES}\n"
        "Check SDL2_DIR / CMAKE_PREFIX_PATH, then reconfigure in a clean dir.")
endif()
message(STATUS "SDL2: ${SDL2_VERSION} (config: ${SDL2_DIR})")
message(STATUS "  includes: ${SDL2_INCLUDE_DIRS}")
message(STATUS "  libs:     ${SDL2_LIBRARIES}")

find_package(SDL2_ttf CONFIG QUIET)
if(NOT SDL2_ttf_FOUND)
    find_package(PkgConfig QUIET)
    if(PkgConfig_FOUND)
        pkg_check_modules(PC_SDL2_TTF QUIET SDL2_ttf)
        if(PC_SDL2_TTF_FOUND)
            set(SDL2_ttf_FOUND TRUE)
            set(SDL2_ttf_VERSION "${PC_SDL2_TTF_VERSION}")
            set(SDL2_TTF_INCLUDE_DIRS "${PC_SDL2_TTF_INCLUDE_DIRS}")
            set(SDL2_TTF_LIBRARIES "${PC_SDL2_TTF_LIBRARIES}")
        endif()
    endif()
endif()
if(NOT SDL2_ttf_FOUND)
    message(FATAL_ERROR
        "SDL2_ttf not found. vendor/win32hle/screen.c includes\n"
        "  <SDL2/SDL_ttf.h>\n"
        "unconditionally, so it is a build requirement (not optional).\n"
        "Install libsdl2-ttf-dev / SDL2_ttf-devel, or point CMAKE_PREFIX_PATH at it.")
endif()
message(STATUS "SDL2_ttf: ${SDL2_ttf_VERSION} (config: ${SDL2_ttf_DIR})")
endif()   # ANDROID OR APPLE

# --- Source lists ------------------------------------------------------------
set(VENDOR_DIR "${CMAKE_SOURCE_DIR}/vendor/win32hle")

# win32hle core + shims. Exclude the selftests; they have their own main().
file(GLOB HLE_SOURCES CONFIGURE_DEPENDS "${VENDOR_DIR}/*.c")
list(FILTER HLE_SOURCES EXCLUDE REGEX "_selftest\\.c$")

# The recompiled tree. It is not in this repository: it is a mechanical
# translation of the game's executable, and docs/RECOMPILED_CODE.md explains how
# to supply your own and check it against MANIFEST.sha256.
set(MONTEZUMA_GEN_DIR "${CMAKE_SOURCE_DIR}/src/game/recomp/gen" CACHE PATH
    "Directory holding the recompiled C sources (recomp_funcs.h, recomp_dispatch.c, split/)")
set(GEN_DIR "${MONTEZUMA_GEN_DIR}")
if(NOT EXISTS "${GEN_DIR}/recomp_funcs.h")
    message(FATAL_ERROR
        "The recompiled C sources are missing.\n"
        "  expected: ${GEN_DIR}/recomp_funcs.h\n"
        "They are generated from your own copy of the game, not distributed.\n"
        "Generate them first (needs the game EXE and pcrecomp, ~5 minutes):\n"
        "  tools/recompile.sh --exe /path/to/game/TheTreasuresofMontezuma.exe\n"
        "See docs/RECOMPILED_CODE.md. With a tree from elsewhere, check it with\n"
        "  python3 tools/verify_gen.py --gen ${GEN_DIR}\n"
        "or point this build at it:\n"
        "  cmake -B build -DMONTEZUMA_GEN_DIR=/path/to/recomp/gen")
endif()

# The raw lift files are 26-79 MB per translation unit and gcc 15 hits an ICE
# (RTL/GIMPLE segfault) on them, which is why the tree is split at function
# boundaries into ~410 files. The raw files are not shipped; this option is for
# a tree that still has them.
option(MONTEZUMA_USE_RAW_GEN "Compile the unsplit generated files instead of split/" OFF)
if(MONTEZUMA_USE_RAW_GEN)
    file(GLOB GEN_SOURCES CONFIGURE_DEPENDS "${GEN_DIR}/recomp_*.c")
    list(FILTER GEN_SOURCES EXCLUDE REGEX "recomp_dispatch\\.c$")
    if(NOT GEN_SOURCES)
        message(FATAL_ERROR "MONTEZUMA_USE_RAW_GEN=ON but ${GEN_DIR}/recomp_*.c is empty.")
    endif()
    list(APPEND GEN_SOURCES "${GEN_DIR}/recomp_dispatch.c")
else()
    file(GLOB GEN_SOURCES CONFIGURE_DEPENDS "${GEN_DIR}/split/recomp_*.c")
    if(NOT GEN_SOURCES)
        message(FATAL_ERROR
            "${GEN_DIR}/split/ has no recomp_*.c files. The build uses the split "
            "tree; see docs/RECOMPILED_CODE.md.")
    endif()
    list(APPEND GEN_SOURCES "${GEN_DIR}/recomp_dispatch.c")
endif()
list(LENGTH GEN_SOURCES GEN_SOURCE_COUNT)
message(STATUS "recompiled sources: ${GEN_SOURCE_COUNT} translation units from ${GEN_DIR}")

set(MAIN_SOURCES
    "${CMAKE_SOURCE_DIR}/src/main.c"
    "${CMAKE_SOURCE_DIR}/src/mz_platform.c"
    "${CMAKE_SOURCE_DIR}/src/montezuma_d3d8.c"
    "${CMAKE_SOURCE_DIR}/src/d3d8_render.c"
    "${CMAKE_SOURCE_DIR}/src/mz_trace.c"
    "${CMAKE_SOURCE_DIR}/src/mz_vtx_repack.c"
    "${CMAKE_SOURCE_DIR}/src/mz_tex_handle.c"
    "${CMAKE_SOURCE_DIR}/src/mz_tex_fmt.c"
    "${CMAKE_SOURCE_DIR}/src/d3d8_rs_map.c"
    "${CMAKE_SOURCE_DIR}/src/mz_shadergen.c"
    "${CMAKE_SOURCE_DIR}/src/mz_sm2dec.c"
    "${CMAKE_SOURCE_DIR}/src/mz_sm2glsl.c"
    "${CMAKE_SOURCE_DIR}/src/montezuma_jmp.c"
    "${CMAKE_SOURCE_DIR}/src/montezuma_patch.c"
    "${CMAKE_SOURCE_DIR}/src/crash_trace.c"
    "${CMAKE_SOURCE_DIR}/src/mz_perf.c"
    "${CMAKE_SOURCE_DIR}/src/mz_vk_backend.c"
)

# Optional GPU path.  OFF on desktop by default: the default build has no
# Vulkan header dependency and keeps the CPU rasteriser as the only renderer.
# ON by default on Android, where the CPU rasteriser cannot drive real-time
# play.  Turning it on adds mz_vk.c and enables the `vk` backend
# (MONTEZUMA_RENDER_BACKEND=vk).  `vkprobe` needs no Vulkan headers at all
# and is available in every build.
if(ANDROID)
    set(_mz_vk_default ON)
else()
    set(_mz_vk_default OFF)
endif()
option(MONTEZUMA_VK "Build the Vulkan 1.0 offscreen GPU backend" ${_mz_vk_default})
set(MZ_VK_INCLUDE "" CACHE PATH "Vulkan-Headers (or MoltenVK) include directory")
if(NOT MZ_VK_INCLUDE AND DEFINED ENV{VULKAN_INCLUDE_DIR})
    set(MZ_VK_INCLUDE "$ENV{VULKAN_INCLUDE_DIR}")
endif()
# iOS has no Vulkan loader to dlopen: MoltenVK is linked into the app and
# vkGetInstanceProcAddr is taken from the linked library. There is nothing to
# dlopen on iOS, so the linked mode is not optional there.
if(IOS)
    add_compile_definitions(MZ_IOS=1)
endif()
option(MONTEZUMA_VK_LINKED "Link the Vulkan implementation instead of dlopen()ing it at run time" OFF)
if(IOS AND MONTEZUMA_VK AND NOT MONTEZUMA_VK_LINKED)
    set(MONTEZUMA_VK_LINKED ON CACHE BOOL
        "Link the Vulkan implementation instead of dlopen()ing it at run time" FORCE)
    message(STATUS "iOS: MONTEZUMA_VK_LINKED forced ON (MoltenVK is statically linked)")
endif()
set(MONTEZUMA_VK_LIB "" CACHE FILEPATH "Vulkan library linked with MONTEZUMA_VK_LINKED (e.g. libMoltenVK.a)")
if(MONTEZUMA_VK)
    list(APPEND MAIN_SOURCES "${CMAKE_SOURCE_DIR}/src/mz_vk.c")
    list(APPEND MAIN_SOURCES "${CMAKE_SOURCE_DIR}/src/mz_vk_embed.c")
endif()

if(ANDROID)
    # SDLActivity loads libSDL2.so, then libmain.so, and dlsym()s SDL_main;
    # the app is a shared library whose OUTPUT_NAME is "main".
    add_library(montezuma SHARED
        ${MAIN_SOURCES}
        ${HLE_SOURCES}
        ${GEN_SOURCES}
    )
    set_target_properties(montezuma PROPERTIES OUTPUT_NAME main)
else()
    add_executable(montezuma
        ${MAIN_SOURCES}
        ${HLE_SOURCES}
        ${GEN_SOURCES}
    )
endif()

target_include_directories(montezuma PRIVATE
    "${CMAKE_SOURCE_DIR}/src"
    "${VENDOR_DIR}"
    "${GEN_DIR}"
)
# Version string only for main.c's startup log. A source-file property keeps
# the compile flags of the 433 lifted translation units byte-identical to the
# tested build (changing them would rebuild everything for nothing).
set_source_files_properties("${CMAKE_SOURCE_DIR}/src/main.c" PROPERTIES
    COMPILE_DEFINITIONS "MONTEZUMA_VERSION=\"${MONTEZUMA_VERSION}\"")
if(MONTEZUMA_VK)
    if(MZ_VK_INCLUDE)
        target_include_directories(montezuma PRIVATE "${MZ_VK_INCLUDE}")
    elseif(ANDROID)
        # the NDK sysroot ships <vulkan/vulkan.h>
    elseif(APPLE)
        message(FATAL_ERROR
            "MONTEZUMA_VK=ON on Apple needs -DMZ_VK_INCLUDE=/path/to/MoltenVK/include\n"
            "(MoltenVK ships the Vulkan 1.0 headers).")
    else()
        message(FATAL_ERROR "MONTEZUMA_VK=ON needs -DMZ_VK_INCLUDE=/path/to/Vulkan-Headers/include")
    endif()
    # Scope the define to the adapter only: the 432 generated recomp units must
    # keep byte-identical flags to the default build (gcc 15 ICEs on some of
    # them when the flags change, and they have no Vulkan dependency).
    set_source_files_properties("${CMAKE_SOURCE_DIR}/src/mz_vk_backend.c"
        PROPERTIES COMPILE_DEFINITIONS MZ_WITH_VK=1)
    if(MONTEZUMA_VK_LINKED)
        set_source_files_properties("${CMAKE_SOURCE_DIR}/src/mz_vk.c"
            PROPERTIES COMPILE_DEFINITIONS MZ_VK_LINKED=1)
        if(NOT MONTEZUMA_VK_LIB)
            message(FATAL_ERROR "MONTEZUMA_VK_LINKED=ON needs -DMONTEZUMA_VK_LIB=/path/to/libMoltenVK.a")
        endif()
        target_link_libraries(montezuma PRIVATE "${MONTEZUMA_VK_LIB}")
    endif()
endif()

# --- Warnings: strict for our code, relaxed for generated/vendor ------------
if(NOT MSVC)
    # -Werror=implicit-function-declaration: gcc 14 and clang 16 made this
    # an error by default, but older toolchains only warn, and a header that
    # happens to be included indirectly can hide the problem from every
    # compiler at once. Treat it as fatal everywhere so a missing include is
    # caught here instead of on someone else's distro.
    target_compile_options(montezuma PRIVATE -Wall -Wextra -Wno-unused-parameter
                                          -Werror=implicit-function-declaration)
endif()

# clang's musttail (recomp_types.h) cannot be used in a function that owns
# an EHP frame, because the frame's cleanup pop has to run on the way out.
# Exactly one lifted function has one, so disable musttail only for the
# chunks that contain an EH frame instead of for the whole tree.
if(CMAKE_C_COMPILER_ID MATCHES "Clang")
    set(_mz_eh_srcs "")
    foreach(_f IN LISTS GEN_SOURCES)
        file(STRINGS "${_f}" _mz_eh_hit REGEX "recomp_ehframe_t _ehf" LIMIT_COUNT 1)
        if(_mz_eh_hit)
            list(APPEND _mz_eh_srcs "${_f}")
        endif()
    endforeach()
    if(_mz_eh_srcs)
        list(LENGTH _mz_eh_srcs _mz_eh_n)
        message(STATUS "clang: musttail disabled for ${_mz_eh_n} chunk(s) with an EH frame")
        set_source_files_properties(${_mz_eh_srcs} PROPERTIES
            COMPILE_DEFINITIONS "RECOMP_NO_MUSTTAIL")
    endif()
    unset(_mz_eh_srcs)
    unset(_mz_eh_hit)
endif()

# Generated code is mechanically translated: -O0 keeps the build fast and
# avoids pathological optimisation on large translation units. vendor and our
# sources keep the build-type optimisation via per-source properties.
#
# Size: -O0 is what makes the binary look enormous. The lifted tree is a
# statement-per-x86-instruction translation with a separate C variable for
# every guest register/flag, so it expands ~150x over the original 1.8 MB
# .text into ~266 MB of host .text. That is file size, not resident memory:
# the text is mmap'd and only pages actually executed get faulted in.
# -O1/-O2 roughly halves it (0.44-0.50x measured on sampled chunks), but
# optimising lifted code is risky: the translation depends on exact
# load/store order and contains UB the original x86 tolerated (signed
# overflow, over-wide shifts, type punning) that an optimiser may assume
# away. The default stays -O0; opt in only with a full play-through test.
set(MONTEZUMA_LIFT_OPT "-O0" CACHE STRING
    "Optimisation level for the lifted code (-O0 safest; -O1/-O2 smaller, needs testing)")
# The generated .c files do NOT include recomp_funcs.h themselves (the tool's
# template omits it), so GCC treats every cross-function call as an
# implicit-declaration error. Force-include the declarations for all units.
# The lifted code is straight-line stores in functions up to 100k lines. The
# uninitialized-variable dataflow pass over those costs ~0.7s and thousands
# of warnings per TU, and clang 21 has crashed inside it outright ("double
# free or corruption" in runUninitializedVariablesAnalysis on
# recomp_0007_03.c). There is nothing for it to find: every guest register
# and flag is initialised at the top of each lifted function. Skip it, and
# the unused-* noise that the mechanical translation guarantees.
set_source_files_properties(${GEN_SOURCES} PROPERTIES COMPILE_OPTIONS
    "${MONTEZUMA_LIFT_OPT};-Wno-uninitialized;-Wno-unused-variable;-Wno-unused-label;-Wno-unused-but-set-variable;-include;${GEN_DIR}/recomp_funcs.h")

# Debug aid: line tables for one translation unit, so a host PC reported by the
# SIGSEGV handler maps back to the exact guest VA via addr2line. Costs nothing
# for the other files. Override the file name with
# -DMONTEZUMA_DEBUG_GEN_FILE=<name under gen/split>.
set(MONTEZUMA_DEBUG_GEN_FILE "" CACHE STRING
    "Gen file(s) (in gen/split) to compile with -g1 line tables")
if(MONTEZUMA_DEBUG_GEN_FILE)
    foreach(_dbg IN LISTS MONTEZUMA_DEBUG_GEN_FILE)
        set_source_files_properties("${GEN_DIR}/split/${_dbg}"
            PROPERTIES COMPILE_OPTIONS
            "-O0;-g1;-include;${GEN_DIR}/recomp_funcs.h")
    endforeach()
endif()

# Debug aid: stack-drift detector. Every `ret` must still see RECOMP_RETADDR on
# the stack; an HLE shim that pops the wrong number of argument bytes shifts esp
# and this names the drifting function before the shifted stack turns into a
# wild pointer further up. Slower (one check per transfer) - off by default.
option(MONTEZUMA_RET_CHECK "Check the return-address sentinel at every ret" OFF)
if(MONTEZUMA_RET_CHECK)
    add_compile_definitions(RECOMP_RET_CHECK)
    message(STATUS "recomp ret-address drift detector: ON")
endif()

# --- SDL2 link (target vs plain variables across distros) -------------------
if(TARGET SDL2::SDL2)
    target_link_libraries(montezuma PRIVATE SDL2::SDL2)
else()
    target_include_directories(montezuma PRIVATE ${SDL2_INCLUDE_DIRS})
    target_link_libraries(montezuma PRIVATE ${SDL2_LIBRARIES})
endif()
if(SDL2_ttf_FOUND)
    if(TARGET SDL2_ttf::SDL2_ttf)
        target_link_libraries(montezuma PRIVATE SDL2_ttf::SDL2_ttf)
    else()
        target_link_libraries(montezuma PRIVATE ${SDL2_TTF_LIBRARIES})
    endif()
else()
    message(STATUS "SDL2_ttf not found: the in-window menu will have no text")
endif()

# Android: libmain.so calls the NDK's AAssetManager (asset bootstrap) and the
# platform logging shim.
if(ANDROID)
    target_link_libraries(montezuma PRIVATE android log)
endif()

find_package(Threads REQUIRED)
target_link_libraries(montezuma PRIVATE Threads::Threads)
if(NOT APPLE)
    target_link_libraries(montezuma PRIVATE m)
endif()
# dlopen() lives in libdl before glibc 2.34 (merged into libc after that).
# Without it the build only links on new distros and fails on the glibc 2.28
# baseline (Debian 10) with "undefined reference to dlopen".
if(NOT APPLE AND NOT ANDROID)
    target_link_libraries(montezuma PRIVATE ${CMAKE_DL_LIBS})
endif()

# --- iOS: app bundle --------------------------------------------------------
if(IOS)
    set_target_properties(montezuma PROPERTIES
        MACOSX_BUNDLE TRUE
        MACOSX_BUNDLE_BUNDLE_NAME "Montezuma"
        MACOSX_BUNDLE_GUI_IDENTIFIER "org.montezuma.recomp"
        MACOSX_BUNDLE_SHORT_VERSION_STRING "${MONTEZUMA_VERSION}"
        MACOSX_BUNDLE_BUNDLE_VERSION "${PROJECT_VERSION}"
        MACOSX_BUNDLE_INFO_PLIST "${CMAKE_SOURCE_DIR}/platform/ios/Info.plist.in")
    # Native UIKit helpers: the in-app game-file import guide and stderr ->
    # Documents/montezuma.log (platform/ios/mz_ios_ui.m, ARC).
    set(_mz_ios_ui "${CMAKE_SOURCE_DIR}/platform/ios/mz_ios_ui.m")
    target_sources(montezuma PRIVATE "${_mz_ios_ui}")
    set_source_files_properties("${_mz_ios_ui}" PROPERTIES
        COMPILE_FLAGS "-fobjc-arc")
    # App icon: asset catalog compiled by Xcode's actool into Assets.car; the
    # Info.plist selects it with CFBundleIconName=AppIcon.
    set_target_properties(montezuma PROPERTIES
        XCODE_ATTRIBUTE_ASSETCATALOG_COMPILER_APPICON_NAME "AppIcon"
        XCODE_ATTRIBUTE_CLANG_ENABLE_OBJC_ARC "YES")
    set(_mz_ios_assets "${CMAKE_SOURCE_DIR}/platform/ios/Assets.xcassets")
    if(IS_DIRECTORY "${_mz_ios_assets}")
        target_sources(montezuma PRIVATE "${_mz_ios_assets}")
        set_source_files_properties("${_mz_ios_assets}" PROPERTIES
            MACOSX_PACKAGE_LOCATION "Resources")
    else()
        message(WARNING "missing ${_mz_ios_assets}: the app will have no icon")
    endif()
    # What SDL2's own iOS apps link. Add/remove here if the Mac build names a
    # missing symbol; this list has not been exercised on a Mac yet.
    # IOSurface/IOKit/Accelerate: what MoltenVK's static library references.
    # CoreBluetooth/CoreHaptics: SDL2's iOS HID and rumble code (CoreHaptics
    # in the current SDK release).  libc++: MoltenVK is a C++ static library.
    foreach(_fw UIKit Foundation CoreGraphics QuartzCore CoreFoundation
                AudioToolbox AVFoundation CoreMotion GameController
                Metal OpenGLES Security CoreVideo CoreMedia
                IOSurface IOKit Accelerate CoreBluetooth CoreHaptics)
        target_link_libraries(montezuma PRIVATE "-framework ${_fw}")
    endforeach()
    target_link_libraries(montezuma PRIVATE c++)
endif()

# --- Large stack: mechanically-translated call graph can recurse deeply -----
if(CMAKE_C_COMPILER_ID MATCHES "GNU|Clang" AND UNIX AND NOT APPLE AND NOT ANDROID)
    target_link_options(montezuma PRIVATE -Wl,-z,stack-size=8388608)
    # -rdynamic exports the executable's symbols so the SIGSEGV handler's
    # backtrace_symbols_fd() prints function names, not bare offsets. Without
    # it a crash inside a shim is indistinguishable from a crash in lifted code.
    target_link_options(montezuma PRIVATE -rdynamic)
endif()

# AArch64 BL has a +/-128 MiB range; the lifted tree's .text is ~280 MB,
# so calls between far sections overflow R_AARCH64_CALL26. GNU ld's default
# stub heuristic groups veneers after all input sections, which can leave
# them out of range. -1 flips the heuristic to favour distance: put the
# stubs next to the sections that need them.
if(CMAKE_C_COMPILER_ID STREQUAL "GNU" AND
   CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64)$")
    target_link_options(montezuma PRIVATE "-Wl,--stub-group-size=-1")
    message(STATUS "aarch64 long-branch stubs: --stub-group-size=-1")
endif()

# --- Runtime data: the game directory ---------------------------------------
# Nothing is copied into the build tree: the guest is launched with the path to
# the installed game's EXE, whose directory becomes the process cwd and guest C:
# (the game opens "Data\..." relative to it). Point MONTEZUMA_GAME_DIR at your
# copy so CMake can write a launcher, or just pass the path at run time.
set(MONTEZUMA_GAME_DIR "" CACHE PATH
    "Installed game directory (TheTreasuresofMontezuma.exe + Data/ + Music/ + bass.dll)")
set(_game_dir "${MONTEZUMA_GAME_DIR}")
if(NOT _game_dir AND DEFINED ENV{MONTEZUMA_GAME_DIR})
    set(_game_dir "$ENV{MONTEZUMA_GAME_DIR}")
endif()
if(NOT _game_dir AND EXISTS "${CMAKE_SOURCE_DIR}/assets/TheTreasuresofMontezuma.exe")
    set(_game_dir "${CMAKE_SOURCE_DIR}/assets")
endif()
if(ANDROID OR APPLE)
    # No shell launcher on mobile/bundle platforms: tools/build_android.sh
    # stages the game data into the APK's assets/game; on iOS the app bundle
    # carries it and the first start copies it to a writable directory.
    message(STATUS "game files: staged by the platform packaging step (see docs/BUILD-MOBILE.md)")
elseif(_game_dir)
    if(EXISTS "${_game_dir}/TheTreasuresofMontezuma.exe")
        file(WRITE "${CMAKE_BINARY_DIR}/run-game.sh"
"#!/bin/sh
# Written by CMake from MONTEZUMA_GAME_DIR; reconfigure to change it.
exec \"${CMAKE_BINARY_DIR}/montezuma\" \"${_game_dir}/TheTreasuresofMontezuma.exe\" \"$@\"
")
        file(CHMOD "${CMAKE_BINARY_DIR}/run-game.sh"
             PERMISSIONS OWNER_READ OWNER_WRITE OWNER_EXECUTE
                         GROUP_READ GROUP_EXECUTE WORLD_READ WORLD_EXECUTE)
        message(STATUS "game files: ${_game_dir}  (launcher: ${CMAKE_BINARY_DIR}/run-game.sh)")
    else()
        message(STATUS "game files: ${_game_dir} has no TheTreasuresofMontezuma.exe; no launcher written")
    endif()
else()
    message(STATUS "game files: not set (docs/GAME_DATA.md); run ./build/montezuma <path to exe>")
endif()

message(STATUS "montezuma: ${CMAKE_C_COMPILER_ID} ${CMAKE_C_COMPILER_VERSION}, "
               "${MONTEZUMA_HOST_ARCH}, SDL2=${SDL2_VERSION}")
