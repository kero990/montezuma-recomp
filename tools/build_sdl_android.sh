#!/usr/bin/env bash
# =============================================================================
# build_sdl_android.sh - prebuilt SDL2 + freetype + SDL2_ttf prefix for Android
# =============================================================================
# Builds the SDL stack the Android app links against:
#
#   <prefix>/include/SDL2/..., include/freetype2/...
#   <prefix>/lib/libSDL2.so, libSDL2_ttf.so, libSDL2main.a, libfreetype.a
#
# The same prefix is what MONTEZUMA_SDL2_DIR points at (cmake/PlatformSDL.cmake)
# and what tools/build_android.sh copies into the APK's jniLibs.
#
# Usage:
#   tools/build_sdl_android.sh [--ndk DIR] [--prefix DIR] [--abi arm64-v8a]
#                              [--api 24] [--jobs N] [--force]
#
# Environment:
#   ANDROID_NDK_HOME / ANDROID_NDK_ROOT   NDK r27c (clang 18) unless --ndk
#   MONTEZUMA_ANDROID_DEPS                working dir (default build/android-deps)
#   MONTEZUMA_GH_MIRROR                   GitHub release proxy prefix
#                                         (default https://ghfast.top/, set "" for direct)
# =============================================================================
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)

SDL2_VER=2.30.11
SDL2_TTF_VER=2.22.0
FREETYPE_TAG=VER-2-13-3

NDK="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-/opt/android/android-ndk-r27c}}"
DEPS="${MONTEZUMA_ANDROID_DEPS:-$ROOT/build/android-deps}"
PREFIX="$DEPS/prefix"
ABI=arm64-v8a
API=24
JOBS=2
FORCE=0
MIRROR="${MONTEZUMA_GH_MIRROR-https://ghfast.top/}"

while [ $# -gt 0 ]; do
    case "$1" in
        --ndk)     NDK="$2"; shift 2 ;;
        --prefix)  PREFIX="$2"; shift 2 ;;
        --abi)     ABI="$2"; shift 2 ;;
        --api)     API="$2"; shift 2 ;;
        --jobs|-j) JOBS="$2"; shift 2 ;;
        -j[0-9]*)  JOBS="${1#-j}"; shift ;;
        --force)   FORCE=1; shift ;;
        -h|--help) sed -n '2,25p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

[ -f "$NDK/build/cmake/android.toolchain.cmake" ] || {
    echo "ERROR: Android NDK not found at $NDK" >&2
    echo "  pass --ndk /path/to/android-ndk-r27c or set ANDROID_NDK_HOME" >&2
    exit 1
}
command -v cmake >/dev/null || { echo "ERROR: cmake not in PATH" >&2; exit 1; }

# WSL1 note: NDK r27c's clang-18 is a PIE binary whose last PT_LOAD has
# p_align=0x200000; the WSL1 4.4 kernel refuses it with "Exec format error".
# Rewriting that p_align to 0x1000 fixes it (see docs/BUILD-MOBILE.md).
CLANG="$NDK/toolchains/llvm/prebuilt/linux-x86_64/bin/clang"
if [ -x "$CLANG" ] && ! "$CLANG" --version >/dev/null 2>&1; then
    echo "ERROR: $CLANG does not run on this machine." >&2
    echo "  On WSL1 this is the p_align=0x200000 ELF issue; see docs/BUILD-MOBILE.md" >&2
    exit 1
fi

TOOLCHAIN="$NDK/build/cmake/android.toolchain.cmake"
SRC="$DEPS/src"
mkdir -p "$SRC" "$PREFIX"

fetch() {   # fetch <url-path-on-github> <output-file>
    local rel="$1" out="$2" url
    [ -s "$out" ] && return 0
    if [ -n "$MIRROR" ]; then
        url="${MIRROR}https://github.com/${rel}"
        echo "== download (mirror) $url"
        if curl -fL --retry 2 -o "$out.part" "$url"; then mv "$out.part" "$out"; return 0; fi
        rm -f "$out.part"
        echo "   mirror failed, trying github directly"
    fi
    url="https://github.com/${rel}"
    echo "== download $url"
    curl -fL --retry 2 -o "$out.part" "$url"
    mv "$out.part" "$out"
}

untar() {   # untar <tar.gz> <dest-dir>; python handles symlinks that WSL1 wslfs refuses
    local tgz="$1" dest="$2"
    mkdir -p "$dest"
    if command -v python3 >/dev/null 2>&1; then
        python3 - "$tgz" "$dest" <<'PY'
import sys, tarfile
with tarfile.open(sys.argv[1]) as t:
    for m in t.getmembers():
        # keep symlinks/hardlinks and permissions
        t.extract(m, sys.argv[2], set_attrs=True)
PY
    else
        tar -xzf "$tgz" -C "$dest"
    fi
}

# --- 1. sources --------------------------------------------------------------
fetch "libsdl-org/SDL/releases/download/release-${SDL2_VER}/SDL2-${SDL2_VER}.tar.gz" \
      "$SRC/SDL2-${SDL2_VER}.tar.gz"
fetch "libsdl-org/SDL_ttf/releases/download/release-${SDL2_TTF_VER}/SDL2_ttf-${SDL2_TTF_VER}.tar.gz" \
      "$SRC/SDL2_ttf-${SDL2_TTF_VER}.tar.gz"
fetch "freetype/freetype/archive/refs/tags/${FREETYPE_TAG}.tar.gz" \
      "$SRC/freetype-${FREETYPE_TAG}.tar.gz"

[ -d "$SRC/SDL2-${SDL2_VER}" ]          || untar "$SRC/SDL2-${SDL2_VER}.tar.gz" "$SRC"
[ -d "$SRC/SDL2_ttf-${SDL2_TTF_VER}" ]  || untar "$SRC/SDL2_ttf-${SDL2_TTF_VER}.tar.gz" "$SRC"
[ -d "$SRC/freetype-${FREETYPE_TAG}" ]  || untar "$SRC/freetype-${FREETYPE_TAG}.tar.gz" "$SRC"

if [ "$FORCE" = 1 ]; then rm -rf "$DEPS/build" "$PREFIX"; mkdir -p "$PREFIX"; fi

common=(-G "Unix Makefiles"
        -DCMAKE_TOOLCHAIN_FILE="$TOOLCHAIN"
        -DANDROID_ABI="$ABI" -DANDROID_PLATFORM="android-${API}"
        -DCMAKE_BUILD_TYPE=Release
        -DCMAKE_INSTALL_PREFIX="$PREFIX"
        -DCMAKE_INSTALL_LIBDIR=lib
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON)

# --- 2. freetype (static, minimal) -------------------------------------------
if [ "$FORCE" = 1 ] || [ ! -f "$PREFIX/lib/libfreetype.a" ]; then
    echo "== freetype ${FREETYPE_TAG}"
    rm -rf "$DEPS/build/ft"
    cmake -S "$SRC/freetype-${FREETYPE_TAG}" -B "$DEPS/build/ft" "${common[@]}" \
        -DBUILD_SHARED_LIBS=OFF \
        -DFT_DISABLE_HARFBUZZ=ON -DFT_DISABLE_BZIP2=ON \
        -DFT_DISABLE_PNG=ON -DFT_DISABLE_BROTLI=ON \
        -DFT_DISABLE_ZLIB=ON
    cmake --build "$DEPS/build/ft" -j"$JOBS"
    cmake --install "$DEPS/build/ft"
fi

# --- 3. SDL2 (shared, with SDL2main) -----------------------------------------
if [ "$FORCE" = 1 ] || [ ! -f "$PREFIX/lib/libSDL2.so" ]; then
    echo "== SDL2 ${SDL2_VER}"
    rm -rf "$DEPS/build/sdl2"
    cmake -S "$SRC/SDL2-${SDL2_VER}" -B "$DEPS/build/sdl2" "${common[@]}" \
        -DSDL_SHARED=ON -DSDL_STATIC=OFF \
        -DSDL_TEST=OFF -DSDL_TESTS=OFF \
        -DSDL2_DISABLE_SDL2MAIN=OFF
    cmake --build "$DEPS/build/sdl2" -j"$JOBS"
    cmake --install "$DEPS/build/sdl2"
fi

# --- 4. SDL2_ttf (shared; freetype is linked in statically) ------------------
if [ "$FORCE" = 1 ] || [ ! -f "$PREFIX/lib/libSDL2_ttf.so" ]; then
    echo "== SDL2_ttf ${SDL2_TTF_VER}"
    rm -rf "$DEPS/build/ttf"
    cmake -S "$SRC/SDL2_ttf-${SDL2_TTF_VER}" -B "$DEPS/build/ttf" "${common[@]}" \
        -DSDL2TTF_VENDORED=OFF -DSDL2TTF_SAMPLES=OFF -DSDL2TTF_HARFBUZZ=OFF \
        -DSDL2_LIBRARY="$PREFIX/lib/libSDL2.so" \
        -DSDL2_INCLUDE_DIR="$PREFIX/include/SDL2" \
        -DFREETYPE_LIBRARY="$PREFIX/lib/libfreetype.a" \
        -DFREETYPE_INCLUDE_DIRS="$PREFIX/include/freetype2"
    cmake --build "$DEPS/build/ttf" -j"$JOBS"
    cmake --install "$DEPS/build/ttf"
fi

echo
echo "SDL stack ready in $PREFIX"
ls -l "$PREFIX/lib" | grep -E 'libSDL2|libfreetype' || true
echo
echo "Next: tools/build_android.sh --sdl-dir \"$PREFIX\""
