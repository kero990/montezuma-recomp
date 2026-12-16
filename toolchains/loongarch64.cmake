# Cross-compile to loongarch64 Linux -- OPTIONAL and UNTESTED.
#
# On a loongarch64 machine this file is not used: a plain
#   cmake -B build -DCMAKE_BUILD_TYPE=Release
# builds natively. This file exists for cross builds from another host, and is
# written by analogy with toolchains/aarch64.cmake (which is tested); nobody has
# run it against a loongarch64 SDL2 yet. Corrections welcome.
#
# Requires a loongarch64-linux-gnu toolchain and loongarch64 SDL2/SDL2_ttf dev
# packages (Ubuntu 24.04+ ships gcc-loongarch64-linux-gnu; the SDL2 packages
# usually have to be built for the target).
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR loongarch64)

set(TOOLCHAIN_PREFIX loongarch64-linux-gnu-)
set(CMAKE_C_COMPILER ${TOOLCHAIN_PREFIX}gcc)

# No CMAKE_SYSROOT: the same trap as in the aarch64 file. A cross gcc carries
# its own sysroot already, and a second one hides the multiarch trees where the
# target's SDL2 dev package installed itself.
set(CMAKE_LIBRARY_ARCHITECTURE loongarch64-linux-gnu)
set(CMAKE_FIND_ROOT_PATH /usr/loongarch64-linux-gnu /usr)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE BOTH)

list(APPEND CMAKE_PREFIX_PATH
     /usr/lib/loongarch64-linux-gnu/cmake /usr/lib/loongarch64-linux-gnu)

set(ENV{PKG_CONFIG_LIBDIR} /usr/lib/loongarch64-linux-gnu/pkgconfig)
set(ENV{PKG_CONFIG_PATH} "")
