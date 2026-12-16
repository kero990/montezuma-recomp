#!/usr/bin/env bash
# =============================================================================
# build_android.sh - build the Android port (arm64-v8a)
# =============================================================================
# Two modes:
#
#   --native-only   only build libmain.so with the NDK's CMake toolchain
#                   (no Android SDK / JDK / Gradle needed; this is the path
#                   that can be run anywhere, including in WSL)
#   (default)       native build + stage jniLibs/assets + ./gradlew assembleDebug
#                   -> app/build/outputs/apk/debug/app-debug.apk
#                   needs JDK 17 and an Android SDK (platform 34, build-tools 34)
#
# Usage:
#   tools/build_android.sh [--game-dir DIR] [--sdl-dir DIR] [--ndk DIR]
#                          [--jobs N] [--native-only] [--clean] [--release]
#
# Environment:
#   ANDROID_NDK_HOME / ANDROID_NDK_ROOT    NDK r27c
#   MONTEZUMA_SDL2_DIR                     prebuilt SDL prefix (tools/build_sdl_android.sh)
#   MONTEZUMA_GAME_DIR                     game dir (default: <repo>/assets)
#   ANDROID_HOME / ANDROID_SDK_ROOT        Android SDK (Gradle path only)
#   MONTEZUMA_ANDROID_BUILD                native build dir (default build/android-game)
# =============================================================================
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)

NDK="${ANDROID_NDK_HOME:-${ANDROID_NDK_ROOT:-/opt/android/android-ndk-r27c}}"
SDL_DIR="${MONTEZUMA_SDL2_DIR:-$ROOT/build/android-deps/prefix}"
GAME_DIR="${MONTEZUMA_GAME_DIR:-$ROOT/assets}"
BUILD="${MONTEZUMA_ANDROID_BUILD:-$ROOT/build/android-game}"
API=24
JOBS=2
NATIVE_ONLY=0
CLEAN=0
GRADLE_TASK=assembleDebug

while [ $# -gt 0 ]; do
    case "$1" in
        --ndk)         NDK="$2"; shift 2 ;;
        --sdl-dir)     SDL_DIR="$2"; shift 2 ;;
        --game-dir)    GAME_DIR="$2"; shift 2 ;;
        --jobs|-j)     JOBS="$2"; shift 2 ;;
        -j[0-9]*)      JOBS="${1#-j}"; shift ;;
        --native-only) NATIVE_ONLY=1; shift ;;
        --clean)       CLEAN=1; shift ;;
        --release)     GRADLE_TASK=assembleRelease; shift ;;
        -h|--help)     sed -n '2,25p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
done

[ -f "$NDK/build/cmake/android.toolchain.cmake" ] || {
    echo "ERROR: Android NDK not found at $NDK (pass --ndk)" >&2; exit 1; }
[ -f "$SDL_DIR/lib/libSDL2.so" ] || {
    echo "ERROR: no prebuilt SDL2 in $SDL_DIR (pass --sdl-dir, or run tools/build_sdl_android.sh)" >&2
    exit 1; }
[ -f "$GAME_DIR/TheTreasuresofMontezuma.exe" ] || {
    echo "ERROR: game files not found in $GAME_DIR (pass --game-dir; see docs/GAME_DATA.md)" >&2
    exit 1; }
for f in bass.dll Data Music; do
    [ -e "$GAME_DIR/$f" ] || echo "WARNING: $GAME_DIR/$f is missing (docs/GAME_DATA.md)" >&2
done
command -v cmake >/dev/null || { echo "ERROR: cmake not in PATH" >&2; exit 1; }

if [ "$CLEAN" = 1 ]; then rm -rf "$BUILD"; fi

# --- 1. libmain.so -----------------------------------------------------------
echo "== libmain.so ($(basename "$NDK"), arm64-v8a, android-$API)"
cmake -S "$ROOT" -B "$BUILD" -G "Unix Makefiles" \
    -DCMAKE_TOOLCHAIN_FILE="$NDK/build/cmake/android.toolchain.cmake" \
    -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM="android-$API" \
    -DCMAKE_BUILD_TYPE=Release \
    -DMONTEZUMA_SDL2_DIR="$SDL_DIR" \
    -DMONTEZUMA_VK=ON \
    -DMONTEZUMA_GEN_DIR="$ROOT/src/game/recomp/gen"
cmake --build "$BUILD" -j"$JOBS"

[ -f "$BUILD/libmain.so" ] || { echo "ERROR: $BUILD/libmain.so was not produced" >&2; exit 1; }
echo "   -> $BUILD/libmain.so"
if command -v file >/dev/null; then file "$BUILD/libmain.so" || true; fi

if [ "$NATIVE_ONLY" = 1 ]; then
    echo "native-only build done."
    exit 0
fi

# --- 2. stage jniLibs + assets ----------------------------------------------
APP="$ROOT/platform/android/app/src/main"
echo "== staging jniLibs and assets"
mkdir -p "$APP/jniLibs/arm64-v8a"
cp -f "$BUILD/libmain.so" "$APP/jniLibs/arm64-v8a/"
cp -f "$SDL_DIR/lib/libSDL2.so" "$APP/jniLibs/arm64-v8a/"
[ -f "$SDL_DIR/lib/libSDL2_ttf.so" ] && cp -f "$SDL_DIR/lib/libSDL2_ttf.so" "$APP/jniLibs/arm64-v8a/"

rm -rf "$APP/assets/game"
mkdir -p "$APP/assets/game"
# copy the installed game layout; skip junk that has no business in an APK
for f in TheTreasuresofMontezuma.exe bass.dll; do
    [ -e "$GAME_DIR/$f" ] && cp -f "$GAME_DIR/$f" "$APP/assets/game/"
done
for d in Data Music; do
    [ -d "$GAME_DIR/$d" ] && cp -R "$GAME_DIR/$d" "$APP/assets/game/"
done
echo "   assets/game: $(du -sh "$APP/assets/game" | cut -f1)"

# --- 3. APK ------------------------------------------------------------------
if ! command -v java >/dev/null 2>&1; then
    echo
    echo "ERROR: no java in PATH. Building the APK needs JDK 17 (Gradle/AGP 8.1.1)."
    echo "  libmain.so is built and staged; install a JDK and re-run without --native-only."
    exit 1
fi
SDK="${ANDROID_HOME:-${ANDROID_SDK_ROOT:-}}"
if [ -z "$SDK" ] || [ ! -d "$SDK" ]; then
    echo
    echo "ERROR: ANDROID_HOME / ANDROID_SDK_ROOT is not set or not a directory."
    echo "  Install the Android SDK command-line tools (platforms;android-34,"
    echo "  build-tools;34.0.0, platform-tools) and set ANDROID_HOME."
    exit 1
fi

# local.properties: sdk.dir is gitignored. (The NDK is not needed by Gradle
# because the native build happens above, outside AGP.)
esc() { printf '%s' "$1" | sed 's#\\#/#g'; }
printf 'sdk.dir=%s\n' "$(esc "$SDK")" \
    > "$ROOT/platform/android/local.properties"

echo "== gradle $GRADLE_TASK"
(
    cd "$ROOT/platform/android"
    # gradlew is a bash script (arrays, function keyword): run it with bash,
    # not the /bin/sh that may be dash.
    bash ./gradlew --no-daemon "$GRADLE_TASK"
)

APK=$(find "$ROOT/platform/android/app/build/outputs/apk" -name '*.apk' -newer "$BUILD/libmain.so" 2>/dev/null | head -n 1)
[ -n "$APK" ] && echo "APK: $APK"
echo "Install with: adb install -r \"$APK\""
echo "Logs:         adb logcat -s SDL montezuma DEBUG"
