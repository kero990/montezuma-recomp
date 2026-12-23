#!/usr/bin/env bash
# =============================================================================
# build_linux_glibc228.sh - build the Linux desktop port on Debian 10 (glibc 2.28)
# =============================================================================
# Run INSIDE a debian:10 (x86_64) container. The project is pure C (C17 + a few
# GNU extensions), not C++, so Debian 10's gcc 8.3 compiles it unchanged.
#
# Produces a desktop tarball whose only hard runtime dependencies are
#   glibc <= 2.28, libsdl2-2.0.so.0, libsdl2_ttf-2.0.so.0, libm
# (+ libvulkan.so.1 loaded with dlopen() when the Vulkan backend is used).
#
# Usage (inside the container):
#   build_linux_glibc228.sh --arch x64   [--src /work] [--out /out] [--jobs 2]
#   build_linux_glibc228.sh --arch arm64 [--src /work] [--out /out] [--jobs 2]
#
#   x64    native build with gcc 8.3, libsdl2-dev 2.0.9, libsdl2-ttf-dev 2.0.15
#   arm64  cross build with gcc-aarch64-linux-gnu 8.3 + the arm64 SDL2 debs
#          from the Debian 10 archive extracted into /
#
# The apt repositories of buster are on archive.debian.org (deb.debian.org no
# longer serves them, and the Release files carry an expired Valid-Until).
# =============================================================================
set -euo pipefail

ARCH=""
SRC=/work
OUT=/out
JOBS=2

while [ $# -gt 0 ]; do
    case "$1" in
        --arch)    ARCH="$2"; shift 2 ;;
        --src)     SRC="$2"; shift 2 ;;
        --out)     OUT="$2"; shift 2 ;;
        --jobs|-j) JOBS="$2"; shift 2 ;;
        -j[0-9]*)  JOBS="${1#-j}"; shift ;;
        -h|--help) sed -n '2,24p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

case "$ARCH" in
    x64|x86_64) ARCH=x64; STAGE_ARCH=x86_64 ;;
    arm64|aarch64) ARCH=arm64; STAGE_ARCH=arm64 ;;
    *) echo "usage: $0 --arch x64|arm64 ..." >&2; exit 2 ;;
esac

DEBIAN_VER=$(cat /etc/debian_version 2>/dev/null || echo "?")
case "$DEBIAN_VER" in
    10.*|10) ;;
    *) echo "ERROR: expected Debian 10 (glibc 2.28), found '${DEBIAN_VER}'." >&2
       echo "Run this script in a debian:10 container." >&2
       exit 1 ;;
esac

echo "== Debian ${DEBIAN_VER}, arch target ${ARCH}, jobs ${JOBS}"

# --- apt: point buster at archive.debian.org --------------------------------
rm -f /etc/apt/sources.list.d/*.list 2>/dev/null || true
cat > /etc/apt/sources.list <<'EOF'
deb [trusted=yes] http://archive.debian.org/debian buster main
deb [trusted=yes] http://archive.debian.org/debian-security buster/updates main
EOF
cat > /etc/apt/apt.conf.d/99archive <<'EOF'
Acquire::Check-Valid-Until "false";
Acquire::Check-Date "false";
Acquire::Retries "3";
EOF

export DEBIAN_FRONTEND=noninteractive
apt-get update
COMMON_PKGS="ca-certificates curl xz-utils build-essential pkg-config patchelf"
if [ "$ARCH" = arm64 ]; then
    # gcc-aarch64-linux-gnu only Recommends the cross libc; without it the
    # linker cannot find Scrt1.o / crti.o / -lc.
    apt-get install -y --no-install-recommends $COMMON_PKGS \
        gcc-aarch64-linux-gnu binutils-aarch64-linux-gnu libc6-dev-arm64-cross
else
    apt-get install -y --no-install-recommends $COMMON_PKGS \
        libsdl2-dev libsdl2-ttf-dev
fi

# --- Vulkan headers (newer than buster's 1.1.97: VK_EXT_headless_surface) ---
# Only headers are needed: the loader (libvulkan.so.1) is dlopen()ed at run
# time, so nothing is linked against a Vulkan library.
VK_HEADERS_VER=1.3.296
VK_INC=/opt/vulkan-headers/include
if [ ! -f "$VK_INC/vulkan/vulkan.h" ]; then
    echo "== fetching Vulkan-Headers ${VK_HEADERS_VER}"
    curl -fL --retry 3 -o /tmp/vkheaders.tar.gz \
        "https://github.com/KhronosGroup/Vulkan-Headers/archive/refs/tags/v${VK_HEADERS_VER}.tar.gz"
    mkdir -p /opt/vulkan-headers
    tar -xzf /tmp/vkheaders.tar.gz -C /opt/vulkan-headers --strip-components=1
    rm -f /tmp/vkheaders.tar.gz
fi
[ -f "$VK_INC/vulkan/vulkan.h" ] || { echo "ERROR: Vulkan headers missing" >&2; exit 1; }

# --- CMake >= 3.20: buster ships 3.13, download a portable upstream build ---
CMV=$(cmake --version 2>/dev/null | head -n 1 || true)
if ! echo "$CMV" | grep -qE 'version (3\.(2[0-9]|[3-9][0-9])|[4-9]\.)'; then
    echo "== installing CMake 3.25.3 (portable Linux x86_64 tarball, needs glibc 2.17)"
    CM_URLS="https://github.com/Kitware/CMake/releases/download/v3.25.3/cmake-3.25.3-linux-x86_64.tar.gz
https://cmake.org/files/v3.25/cmake-3.25.3-linux-x86_64.tar.gz"
    ok=0
    for url in $CM_URLS; do
        echo "   try $url"
        if curl -fL --retry 3 -o /tmp/cmake.tar.gz "$url"; then ok=1; break; fi
        rm -f /tmp/cmake.tar.gz
    done
    [ "$ok" = 1 ] || { echo "ERROR: could not download CMake" >&2; exit 1; }
    tar -xzf /tmp/cmake.tar.gz -C /opt
    ln -sf /opt/cmake-3.25.3-linux-x86_64/bin/cmake /usr/local/bin/cmake
fi
cmake --version | head -n 1
gcc --version | head -n 1
if [ "$ARCH" = arm64 ]; then
    aarch64-linux-gnu-gcc --version | head -n 1
fi

# --- arm64: arm64 SDL2 / SDL2_ttf from the Debian 10 archive ---------------
if [ "$ARCH" = arm64 ]; then
    echo "== extracting arm64 SDL2/SDL2_ttf debs (2.0.9 / 2.0.15)"
    fetch_deb() {   # fetch_deb <pool-subdir> <filename>
        local rel="$1" f="$2"
        echo "   $f"
        curl -fsSL --retry 3 -o "/tmp/$f" "http://archive.debian.org/debian/pool/main/${rel}/${f}"
        dpkg-deb -x "/tmp/$f" /
        rm -f "/tmp/$f"
    }
    fetch_deb libs/libsdl2      "libsdl2-2.0-0_2.0.9+dfsg1-1_arm64.deb"
    fetch_deb libs/libsdl2      "libsdl2-dev_2.0.9+dfsg1-1_arm64.deb"
    fetch_deb libs/libsdl2-ttf  "libsdl2-ttf-2.0-0_2.0.15+dfsg1-1_arm64.deb"
    fetch_deb libs/libsdl2-ttf  "libsdl2-ttf-dev_2.0.15+dfsg1-1_arm64.deb"
    fetch_deb f/freetype        "libfreetype6_2.9.1-3+deb10u3_arm64.deb"
    fetch_deb f/freetype        "libfreetype6-dev_2.9.1-3+deb10u3_arm64.deb"
    ls -l /usr/lib/aarch64-linux-gnu/libSDL2* /usr/lib/aarch64-linux-gnu/cmake/
    # The cross gcc searches its own sysroot (/usr/aarch64-linux-gnu/include and
    # .../lib), not the multiarch dirs where the arm64 debs install. Mirror the
    # SDL headers and libraries into the cross sysroot so both the
    # check_c_source_compiles probe and the real link find them.
    mkdir -p /usr/aarch64-linux-gnu/include /usr/aarch64-linux-gnu/lib
    cp -a /usr/include/SDL2 /usr/aarch64-linux-gnu/include/
    cp -a /usr/lib/aarch64-linux-gnu/libSDL2* /usr/aarch64-linux-gnu/lib/
    cp -a /usr/lib/aarch64-linux-gnu/libSDL2_ttf* /usr/aarch64-linux-gnu/lib/
fi

# --- configure + build ------------------------------------------------------
BUILD="/build-linux-${ARCH}"
rm -rf "$BUILD"
CMAKE_ARGS=(
    -S "$SRC" -B "$BUILD"
    -DCMAKE_BUILD_TYPE=Release
    -DMONTEZUMA_VK=ON
    -DMZ_VK_INCLUDE="$VK_INC"
)
if [ "$ARCH" = arm64 ]; then
    CMAKE_ARGS+=(-DCMAKE_TOOLCHAIN_FILE="$SRC/toolchains/aarch64.cmake")
    # Debian's arm64 libSDL2.so links X11/Wayland/ALSA/Pulse directly; those
    # arm64 libraries are only needed on the target at run time, not while
    # cross-linking, so let ld skip resolving symbols inside shared libraries.
    CMAKE_ARGS+=(-DCMAKE_EXE_LINKER_FLAGS=-Wl,--allow-shlib-undefined)
fi
# Optional optimisation override for test builds (e.g. -O1 to measure startup
# on slow boards). Default stays -O0; see CMakeLists.txt for the risk notes.
if [ -n "${MONTEZUMA_LIFT_OPT:-}" ]; then
    CMAKE_ARGS+=(-DMONTEZUMA_LIFT_OPT="$MONTEZUMA_LIFT_OPT")
fi
if ! cmake "${CMAKE_ARGS[@]}"; then
    echo "== CMakeError.log ==" >&2
    tail -n 120 "$BUILD/CMakeFiles/CMakeError.log" 2>/dev/null >&2 || true
    exit 1
fi
cmake --build "$BUILD" -j"$JOBS"

BIN="$BUILD/montezuma"
[ -x "$BIN" ] || { echo "ERROR: $BIN was not produced" >&2; exit 1; }

# --- verify: ELF machine, glibc symbol ceiling, NEEDED libraries ------------
echo "== $BIN"
readelf -h "$BIN" | grep -E "Class:|Machine:|Type:"
NEEDED=$(readelf -d "$BIN" | grep NEEDED || true)
echo "$NEEDED"
MAXGL=$(readelf -V "$BIN" | grep -o 'GLIBC_[0-9][0-9.]*' | sed 's/GLIBC_//' | sort -uV | tail -n 1)
echo "max required glibc symbol version: ${MAXGL:-none}"
if [ -n "$MAXGL" ] && [ "$(printf '%s\n%s\n' "$MAXGL" 2.28 | sort -V | tail -n 1)" != "2.28" ]; then
    echo "ERROR: binary requires GLIBC_${MAXGL}, newer than the 2.28 baseline" >&2
    exit 1
fi

# --- package: bundle SDL2 (+ its non-glibc deps) and set $ORIGIN rpath -------
# Users should not have to install libsdl2-2.0-0 / libsdl2-ttf-2.0-0 by hand.
# Walk DT_NEEDED recursively, copy every shared library we can find in the
# target sysroot (excluding glibc/libm/libdl/libpthread/librt), and point both
# the binary and the bundled libs at $ORIGIN with DT_RPATH.  System libraries
# that were not unpacked into the sysroot (X11, Wayland, ALSA, Pulse on the
# cross arm64 build) are left to the host, just like libvulkan.so.1.
TMP=$(mktemp -d)
STAGE="$TMP/montezuma-linux-${STAGE_ARCH}"
STAGE_LIB="$STAGE/lib"
mkdir -p "$STAGE_LIB"
cp "$BIN" "$STAGE/montezuma"
cp "$SRC/tools/run-game-linux.sh" "$STAGE/run-game.sh"
chmod +x "$STAGE/run-game.sh" "$STAGE/montezuma"

if [ "$ARCH" = arm64 ]; then
    READELF=aarch64-linux-gnu-readelf
    SEARCH_DIRS=(/usr/lib/aarch64-linux-gnu /usr/lib/aarch64-linux-gnu/pulseaudio
                 /lib/aarch64-linux-gnu /usr/aarch64-linux-gnu/lib)
else
    READELF=readelf
    SEARCH_DIRS=(/usr/lib/x86_64-linux-gnu /usr/lib/x86_64-linux-gnu/pulseaudio
                 /lib/x86_64-linux-gnu /usr/lib /lib)
fi

copy_deps() {
    local elf="$1" depth="$2" soname d
    [ "$depth" -gt 8 ] && return 0
    local needed
    needed=$("$READELF" -d "$elf" 2>/dev/null | sed -n 's/.*(NEEDED).*\[\([^]]*\)\].*/\1/p')
    for soname in $needed; do
        case "$soname" in
            libc.so.*|libm.so.*|libdl.so.*|libpthread.so.*|librt.so.*|ld-linux*|linux-vdso*) continue ;;
        esac
        [ -f "$STAGE_LIB/$soname" ] && continue
        for d in "${SEARCH_DIRS[@]}"; do
            if [ -f "$d/$soname" ]; then
                cp -L "$d/$soname" "$STAGE_LIB/$soname"
                echo "   bundled $soname (from $d)"
                copy_deps "$d/$soname" $((depth + 1))
                break
            fi
        done
    done
}

echo "== collecting runtime dependencies for ${ARCH}"
copy_deps "$STAGE/montezuma" 0

# DT_RPATH (not DT_RUNPATH) so the loader also resolves indirect dependencies
# relative to the bundled lib directory; $ORIGIN is expanded per object.
patchelf --force-rpath --set-rpath '$ORIGIN/lib' "$STAGE/montezuma"
for f in "$STAGE_LIB"/*.so*; do
    [ -f "$f" ] || continue
    patchelf --force-rpath --set-rpath '$ORIGIN' "$f" 2>/dev/null || true
done

echo "== packaged libs: $(ls -1 "$STAGE_LIB" | wc -l)"
readelf -d "$STAGE/montezuma" | grep -E 'NEEDED|RPATH|RUNPATH' || true

mkdir -p "$OUT"
TARBALL="$OUT/montezuma-linux-${STAGE_ARCH}.tar.gz"
tar -czf "$TARBALL" -C "$TMP" "montezuma-linux-${STAGE_ARCH}"
rm -rf "$TMP"
echo "== wrote $TARBALL"
ls -la "$TARBALL"
