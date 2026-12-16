# Cross-compile to aarch64 Linux (arm64) -- OPTIONAL.
#
# On an arm64 machine this file is not used at all: a plain
#   cmake -B build -DCMAKE_BUILD_TYPE=Release
# builds natively. Reach for this only when the host is x86_64 and the target is
# aarch64 (CI, or a board without a compiler).
#
# Requires: aarch64-linux-gnu-gcc/g++ and aarch64 SDL2/SDL2_ttf dev packages.
#   Debian/Ubuntu (arm64 packages come from ports, not the main archive):
#     sudo dpkg --add-architecture arm64
#     echo "deb [arch=arm64] http://ports.ubuntu.com/ubuntu-ports $(. /etc/os-release; echo $VERSION_CODENAME) main universe" \
#       | sudo tee /etc/apt/sources.list.d/arm64-ports.list
#     sudo apt update
#     sudo apt install gcc-aarch64-linux-gnu libsdl2-dev:arm64 libsdl2-ttf-dev:arm64
#
# No CMAKE_SYSROOT: a Debian cross toolchain already carries its own sysroot
# (/usr/aarch64-linux-gnu), and the SDL2 dev package installs into the host's
# multiarch directories (/usr/lib/aarch64-linux-gnu, /usr/include/...). Setting
# a sysroot on top of that hides those and find_package(SDL2) fails.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(TOOLCHAIN_PREFIX aarch64-linux-gnu-)
set(CMAKE_C_COMPILER ${TOOLCHAIN_PREFIX}gcc)
set(CMAKE_CXX_COMPILER ${TOOLCHAIN_PREFIX}g++)

# Search the cross sysroot and the multiarch trees; never use the host's x86
# libraries (the program search stays on the host, for cmake/rsync/...).
set(CMAKE_LIBRARY_ARCHITECTURE aarch64-linux-gnu)
set(CMAKE_FIND_ROOT_PATH /usr/aarch64-linux-gnu /usr)
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE BOTH)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE BOTH)

# Where SDL2's config-mode package file lives, so find_package(SDL2) resolves
# the arm64 copy and not the x86 one.
list(APPEND CMAKE_PREFIX_PATH /usr/lib/aarch64-linux-gnu/cmake /usr/lib/aarch64-linux-gnu)

set(ENV{PKG_CONFIG_LIBDIR} /usr/lib/aarch64-linux-gnu/pkgconfig)
set(ENV{PKG_CONFIG_PATH} "")

# A distro libSDL2.so links X11/Wayland/ALSA/Pulse directly. When cross-linking
# against arm64 SDL2 packages whose arm64 dependencies are not installed in the
# sysroot, ld would try to resolve symbols inside libSDL2.so and fail. Those
# libraries are only needed on the target at run time, so skip that check.
set(CMAKE_EXE_LINKER_FLAGS_INIT "-Wl,--allow-shlib-undefined")
