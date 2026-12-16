# =============================================================================
# PlatformSDL.cmake - SDL2 / SDL2_ttf from a prebuilt prefix (Android, Apple)
# =============================================================================
# Desktop Linux finds SDL2 through the distro packages (see CMakeLists.txt).
# On Android, iOS and macOS the build links a prebuilt SDL stack described by
# one directory, MONTEZUMA_SDL2_DIR (tools/build_sdl_android.sh fills one for
# Android arm64-v8a):
#
#   <dir>/include/SDL2/SDL.h, SDL_ttf.h
#   <dir>/lib/libSDL2.so      (Android)  / libSDL2.dylib, libSDL2.a (Apple)
#   <dir>/lib/libSDL2_ttf.so  / libSDL2_ttf.dylib, libSDL2_ttf.a
#   <dir>/lib/libfreetype.so  / libfreetype.dylib, libfreetype.a  (optional,
#                                                                  static is fine)
#
# It sets the same variables as the desktop path (SDL2_FOUND, SDL2_VERSION,
# SDL2_INCLUDE_DIRS, SDL2_LIBRARIES, SDL2_ttf_FOUND, SDL2_TTF_LIBRARIES) plus
# the imported targets SDL2::SDL2 and SDL2_ttf::SDL2_ttf that the link section
# of CMakeLists.txt already knows how to use.

if(NOT MONTEZUMA_SDL2_DIR AND DEFINED ENV{MONTEZUMA_SDL2_DIR})
    set(MONTEZUMA_SDL2_DIR "$ENV{MONTEZUMA_SDL2_DIR}")
endif()
set(MONTEZUMA_SDL2_DIR "${MONTEZUMA_SDL2_DIR}" CACHE PATH
    "Prebuilt SDL2/SDL2_ttf prefix for Android/iOS/macOS (include/ + lib/)")

if(NOT MONTEZUMA_SDL2_DIR)
    message(FATAL_ERROR
        "This platform links a prebuilt SDL2 stack: pass -DMONTEZUMA_SDL2_DIR=<prefix>\n"
        "(or set MONTEZUMA_SDL2_DIR in the environment).\n"
        "  Android  tools/build_sdl_android.sh builds SDL2, freetype and SDL2_ttf into one.\n"
        "  macOS    a prefix with include/SDL2 and lib/libSDL2.dylib,\n"
        "           e.g. Homebrew's /opt/homebrew or /usr/local.\n"
        "  iOS      a prefix built for the iOS SDK (static .a libraries).")
endif()

set(_mz_sdl_inc "${MONTEZUMA_SDL2_DIR}/include")
set(_mz_sdl_lib "${MONTEZUMA_SDL2_DIR}/lib")
if(NOT IS_DIRECTORY "${_mz_sdl_inc}/SDL2")
    message(FATAL_ERROR "MONTEZUMA_SDL2_DIR=${MONTEZUMA_SDL2_DIR} has no include/SDL2 directory")
endif()
if(NOT IS_DIRECTORY "${_mz_sdl_lib}")
    message(FATAL_ERROR "MONTEZUMA_SDL2_DIR=${MONTEZUMA_SDL2_DIR} has no lib directory")
endif()

# What a normal install of that platform carries: .so on Android, .a (static)
# on iOS, .dylib then .a on macOS. A prefix built by CMake may hold both the
# shared and the static library, so pick by suffix order.
if(ANDROID)
    set(_mz_sdl_exts ".so" ".a")
elseif(IOS)
    set(_mz_sdl_exts ".a")
else()
    set(_mz_sdl_exts ".dylib" ".a")
endif()

function(_mz_sdl_lib out_var)
    set(_found "")
    foreach(_name IN LISTS ARGN)
        foreach(_ext IN LISTS _mz_sdl_exts)
            if(NOT _found AND EXISTS "${_mz_sdl_lib}/${_name}${_ext}")
                set(_found "${_mz_sdl_lib}/${_name}${_ext}")
            endif()
        endforeach()
    endforeach()
    set(${out_var} "${_found}" PARENT_SCOPE)
endfunction()

function(_mz_sdl_import target path inc)
    get_filename_component(_base "${path}" NAME)
    if(_base MATCHES "\\.a$")
        add_library(${target} STATIC IMPORTED GLOBAL)
    else()
        add_library(${target} SHARED IMPORTED GLOBAL)
    endif()
    set_target_properties(${target} PROPERTIES
        IMPORTED_LOCATION "${path}"
        # both <SDL2/SDL.h> and <SDL_vulkan.h> (include path styles differ
        # between the distro package and a CMake install prefix)
        INTERFACE_INCLUDE_DIRECTORIES "${inc};${inc}/SDL2")
endfunction()

# --- SDL2 -------------------------------------------------------------------
_mz_sdl_lib(_sdl2_lib libSDL2)
if(NOT _sdl2_lib)
    message(FATAL_ERROR
        "MONTEZUMA_SDL2_DIR=${MONTEZUMA_SDL2_DIR}: no libSDL2{.so,.dylib,.a} under lib/")
endif()
_mz_sdl_import(SDL2::SDL2 "${_sdl2_lib}" "${_mz_sdl_inc}")
set(SDL2_FOUND TRUE)
set(SDL2_INCLUDE_DIRS "${_mz_sdl_inc}")
set(SDL2_LIBRARIES SDL2::SDL2)

# iOS: SDL2's UIKit main (SDL_uikit_main.c) lives in libSDL2main.a when SDL is
# built static; the app's main() is SDL_main. Android does not use it (the
# SDLActivity Java class loads libmain.so and dlsyms SDL_main itself).
if(IOS)
    _mz_sdl_lib(_sdl2main_lib libSDL2main)
    if(_sdl2main_lib)
        _mz_sdl_import(SDL2::SDL2main "${_sdl2main_lib}" "${_mz_sdl_inc}")
        set_property(TARGET SDL2::SDL2 APPEND PROPERTY
                     INTERFACE_LINK_LIBRARIES SDL2::SDL2main)
    else()
        message(STATUS "iOS: libSDL2main.a not in ${MONTEZUMA_SDL2_DIR}/lib "
                       "(expected when SDL2 is built with SDL_MAIN_NEEDED)")
    endif()
endif()

# Version from the header the prefix actually ships (not from the package).
file(READ "${_mz_sdl_inc}/SDL2/SDL_version.h" _mz_sdl_ver_txt)
string(REGEX REPLACE ".*#define SDL_MAJOR_VERSION +([0-9]+).*" "\\1"
       _mz_sdl_vmaj "${_mz_sdl_ver_txt}")
string(REGEX REPLACE ".*#define SDL_MINOR_VERSION +([0-9]+).*" "\\1"
       _mz_sdl_vmin "${_mz_sdl_ver_txt}")
string(REGEX REPLACE ".*#define SDL_PATCHLEVEL +([0-9]+).*" "\\1"
       _mz_sdl_vpat "${_mz_sdl_ver_txt}")
set(SDL2_VERSION "${_mz_sdl_vmaj}.${_mz_sdl_vmin}.${_mz_sdl_vpat}")

# --- SDL2_ttf ---------------------------------------------------------------
_mz_sdl_lib(_sdl2_ttf_lib libSDL2_ttf)
if(_sdl2_ttf_lib AND EXISTS "${_mz_sdl_inc}/SDL2/SDL_ttf.h")
    _mz_sdl_import(SDL2_ttf::SDL2_ttf "${_sdl2_ttf_lib}" "${_mz_sdl_inc}")
    # freetype is a private dependency of SDL2_ttf in the source, but a static
    # SDL2_ttf still needs it on the link line, so attach it when present.
    _mz_sdl_lib(_freetype_lib libfreetype)
    if(_freetype_lib)
        _mz_sdl_import(Freetype::Freetype "${_freetype_lib}" "${_mz_sdl_inc}")
        set_property(TARGET SDL2_ttf::SDL2_ttf APPEND PROPERTY
                     INTERFACE_LINK_LIBRARIES Freetype::Freetype)
    endif()
    set(SDL2_ttf_FOUND TRUE)
    set(SDL2_TTF_LIBRARIES SDL2_ttf::SDL2_ttf)
    set(SDL2_ttf_VERSION "prebuilt")
else()
    set(SDL2_ttf_FOUND FALSE)
    message(STATUS
        "SDL2_ttf: not found in ${MONTEZUMA_SDL2_DIR}/lib "
        "(the in-window menu will have no text)")
endif()
