#!/usr/bin/env bash
# =============================================================================
# build_sdl_ios.sh - prebuilt SDL2 + freetype + SDL2_ttf static prefix for iOS
# =============================================================================
# Run on macOS with Xcode installed (CI: the macos-14 runner). Produces a
# prefix with static libraries for iphoneos/arm64:
#
#   <prefix>/include/SDL2/..., include/freetype2/...
#   <prefix>/lib/libSDL2.a, libSDL2main.a, libSDL2_ttf.a, libfreetype.a
#
# which is what -DMONTEZUMA_SDL2_DIR=<prefix> expects on iOS
# (cmake/PlatformSDL.cmake looks only for .a there).
#
# Usage:
#   tools/build_sdl_ios.sh [--prefix DIR] [--jobs N] [--force]
#
# Environment:
#   MONTEZUMA_ANDROID_DEPS   working dir (default build/ios-deps)
#   MONTEZUMA_GH_MIRROR      GitHub proxy prefix (default "" on CI/macOS)
#   IOS_MIN                  deployment target (default 13.0)
# =============================================================================
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)

SDL2_VER=2.30.11
SDL2_TTF_VER=2.22.0
FREETYPE_TAG=VER-2-13-3

DEPS="${MONTEZUMA_ANDROID_DEPS:-$ROOT/build/ios-deps}"
PREFIX="$DEPS/prefix"
JOBS=2
FORCE=0
IOS_MIN="${IOS_MIN:-13.0}"
MIRROR="${MONTEZUMA_GH_MIRROR-}"

while [ $# -gt 0 ]; do
    case "$1" in
        --prefix)  PREFIX="$2"; shift 2 ;;
        --jobs|-j) JOBS="$2"; shift 2 ;;
        -j[0-9]*)  JOBS="${1#-j}"; shift ;;
        --force)   FORCE=1; shift ;;
        -h|--help) sed -n '2,21p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

[ "$(uname -s)" = Darwin ] || { echo "ERROR: iOS builds need macOS + Xcode" >&2; exit 1; }
command -v xcrun >/dev/null || { echo "ERROR: xcrun not found (Xcode)" >&2; exit 1; }
xcrun --sdk iphoneos --show-sdk-path >/dev/null || {
    echo "ERROR: the iphoneos SDK is not installed (Xcode preferences -> Components)" >&2; exit 1; }
command -v cmake >/dev/null || { echo "ERROR: cmake not in PATH" >&2; exit 1; }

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

fetch "libsdl-org/SDL/releases/download/release-${SDL2_VER}/SDL2-${SDL2_VER}.tar.gz" \
      "$SRC/SDL2-${SDL2_VER}.tar.gz"
fetch "libsdl-org/SDL_ttf/releases/download/release-${SDL2_TTF_VER}/SDL2_ttf-${SDL2_TTF_VER}.tar.gz" \
      "$SRC/SDL2_ttf-${SDL2_TTF_VER}.tar.gz"
fetch "freetype/freetype/archive/refs/tags/${FREETYPE_TAG}.tar.gz" \
      "$SRC/freetype-${FREETYPE_TAG}.tar.gz"

[ -d "$SRC/SDL2-${SDL2_VER}" ]         || tar -xzf "$SRC/SDL2-${SDL2_VER}.tar.gz" -C "$SRC"
[ -d "$SRC/SDL2_ttf-${SDL2_TTF_VER}" ] || tar -xzf "$SRC/SDL2_ttf-${SDL2_TTF_VER}.tar.gz" -C "$SRC"
[ -d "$SRC/freetype-${FREETYPE_TAG}" ] || tar -xzf "$SRC/freetype-${FREETYPE_TAG}.tar.gz" -C "$SRC"

# iOS 26 (SDK 26) requires the UIScene lifecycle (Apple TN3187); SDL2 2.30.11
# only has the legacy UIApplicationDelegate lifecycle.  Add SDLUIKitSceneDelegate
# + scene-attached windows to the SDL2 source before building it.
echo "== patching SDL2 ${SDL2_VER}: iOS 13+ UIScene lifecycle"
python3 "$ROOT/tools/patch_sdl2_ios.py" "$SRC/SDL2-${SDL2_VER}"

if [ "$FORCE" = 1 ]; then rm -rf "$DEPS/build" "$PREFIX"; mkdir -p "$PREFIX"; fi

common=(-G "Unix Makefiles"
        -DCMAKE_SYSTEM_NAME=iOS
        -DCMAKE_OSX_ARCHITECTURES=arm64
        -DCMAKE_OSX_SYSROOT=iphoneos
        -DCMAKE_OSX_DEPLOYMENT_TARGET="$IOS_MIN"
        -DCMAKE_BUILD_TYPE=Release
        -DCMAKE_INSTALL_PREFIX="$PREFIX"
        -DCMAKE_INSTALL_LIBDIR=lib
        -DCMAKE_POSITION_INDEPENDENT_CODE=ON)

if [ "$FORCE" = 1 ] || [ ! -f "$PREFIX/lib/libfreetype.a" ]; then
    echo "== freetype ${FREETYPE_TAG} (iOS)"
    rm -rf "$DEPS/build/ft"
    cmake -S "$SRC/freetype-${FREETYPE_TAG}" -B "$DEPS/build/ft" "${common[@]}" \
        -DBUILD_SHARED_LIBS=OFF \
        -DFT_DISABLE_HARFBUZZ=ON -DFT_DISABLE_BZIP2=ON \
        -DFT_DISABLE_PNG=ON -DFT_DISABLE_BROTLI=ON \
        -DFT_DISABLE_ZLIB=ON
    cmake --build "$DEPS/build/ft" -j"$JOBS"
    cmake --install "$DEPS/build/ft"
fi

SDL2_STAMP="$PREFIX/lib/.mz_sdl2_uiscene"
if [ "$FORCE" = 1 ] || [ ! -f "$PREFIX/lib/libSDL2.a" ] || [ ! -f "$SDL2_STAMP" ]; then
    echo "== SDL2 ${SDL2_VER} (iOS)"
    rm -rf "$DEPS/build/sdl2"
    cmake -S "$SRC/SDL2-${SDL2_VER}" -B "$DEPS/build/sdl2" "${common[@]}" \
        -DSDL_SHARED=OFF -DSDL_STATIC=ON \
        -DSDL_TEST=OFF -DSDL_TESTS=OFF \
        -DSDL2_DISABLE_SDL2MAIN=OFF
    cmake --build "$DEPS/build/sdl2" -j"$JOBS"
    cmake --install "$DEPS/build/sdl2"
    touch "$SDL2_STAMP"
fi

if [ "$FORCE" = 1 ] || [ ! -f "$PREFIX/lib/libSDL2_ttf.a" ]; then
    echo "== SDL2_ttf ${SDL2_TTF_VER} (iOS)"
    rm -rf "$DEPS/build/ttf"
    cmake -S "$SRC/SDL2_ttf-${SDL2_TTF_VER}" -B "$DEPS/build/ttf" "${common[@]}" \
        -DBUILD_SHARED_LIBS=OFF \
        -DSDL2TTF_VENDORED=OFF -DSDL2TTF_SAMPLES=OFF -DSDL2TTF_HARFBUZZ=OFF \
        -DSDL2_LIBRARY="$PREFIX/lib/libSDL2.a" \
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
echo "Next: cmake -S . -B build-ios -G Xcode -DCMAKE_SYSTEM_NAME=iOS \\"
echo "        -DMONTEZUMA_SDL2_DIR=\"$PREFIX\" -DMONTEZUMA_VK=ON \\"
echo "        -DMZ_VK_INCLUDE=<MoltenVK>/include -DMONTEZUMA_VK_LIB=<MoltenVK>/libMoltenVK.a"
