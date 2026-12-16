#!/usr/bin/env bash
# =============================================================================
# One-shot dependency check / configure / build / smoke test.
# Works the same on x86_64 and arm64 Linux: no toolchain file.
#
#   bash build_and_run.sh                       # guess the game dir from ./assets
#   bash build_and_run.sh --game-dir /path/game
#   bash build_and_run.sh --gen-dir /path/gen   # recompiled sources elsewhere
#   bash build_and_run.sh --build-only          # skip apt, keep the build
#   bash build_and_run.sh --rebuild             # wipe build/ first
#   bash build_and_run.sh -j2                   # cap parallelism (memory)
# =============================================================================
set -euo pipefail

PROJ="$(cd "$(dirname "$0")" && pwd)"
cd "$PROJ"

BUILD_ONLY=0
REBUILD=0
GAME_DIR="${MONTEZUMA_GAME_DIR:-}"
GEN_DIR="${MONTEZUMA_GEN_DIR:-}"
JOBS=""

while [ $# -gt 0 ]; do
    case "$1" in
        --build-only) BUILD_ONLY=1 ;;
        --rebuild)    REBUILD=1 ;;
        --game-dir)   GAME_DIR="${2:?--game-dir needs a path}"; shift ;;
        --gen-dir)    GEN_DIR="${2:?--gen-dir needs a path}"; shift ;;
        -j)           JOBS="${2:?-j needs a number}"; shift ;;
        -h|--help)    sed -n '2,12p' "$0"; exit 0 ;;
        *) echo "unknown argument: $1" >&2; exit 2 ;;
    esac
    shift
done

say()  { printf '\n\033[1;36m==> %s\033[0m\n' "$*"; }
warn() { printf '\033[1;33mWARN: %s\033[0m\n' "$*"; }
die()  { printf '\033[1;31mERROR: %s\033[0m\n' "$*" >&2; exit 1; }

say "Host"
printf '  %s\n' "$(uname -sr)"
printf '  arch: %s   cpus: %s\n' "$(uname -m)" "$(nproc 2>/dev/null || echo '?')"

# --- 1. dependencies ---------------------------------------------------------
if [ "$BUILD_ONLY" -eq 0 ] && command -v apt-get >/dev/null; then
    say "Installing build dependencies (apt)"
    export DEBIAN_FRONTEND=noninteractive
    SUDO=""; [ "$(id -u)" -ne 0 ] && SUDO="sudo"
    $SUDO apt-get update -qq
    $SUDO apt-get install -y -qq cmake build-essential pkg-config \
        libsdl2-dev libsdl2-ttf-dev
fi

for t in cc cmake pkg-config; do
    command -v "$t" >/dev/null || die "$t not found (see README, install the dev packages)"
done
pkg-config --exists sdl2 || warn "sdl2.pc missing: install libsdl2-dev / SDL2-devel before building"

# --- 2. the two inputs that are not in this repository -----------------------
say "Checking the recompiled sources"
if [ -n "$GEN_DIR" ]; then
    [ -f "$GEN_DIR/recomp_funcs.h" ] || die "$GEN_DIR has no recomp_funcs.h (docs/RECOMPILED_CODE.md)"
else
    GEN_DIR="$PROJ/src/game/recomp/gen"
    if [ ! -f "$GEN_DIR/recomp_funcs.h" ]; then
        die "the recompiled C sources are missing: $GEN_DIR/recomp_funcs.h
  They are generated from your own copy of the game and are not distributed.
  Generate them (needs the EXE and pcrecomp, ~5 minutes):
      tools/recompile.sh --exe /path/to/game/TheTreasuresofMontezuma.exe
  or pass --gen-dir /path/to/gen if you already have a tree.
  See docs/RECOMPILED_CODE.md."
    fi
fi
if command -v python3 >/dev/null; then
    python3 tools/verify_gen.py --gen "$GEN_DIR" --quiet || warn "the tree does not match MANIFEST.sha256 (see above)"
fi

say "Checking the game files"
if [ -z "$GAME_DIR" ] && [ -d "$PROJ/assets" ]; then GAME_DIR="$PROJ/assets"; fi
if [ -n "$GAME_DIR" ]; then
    sh tools/check_game_data.sh "$GAME_DIR" || warn "game files incomplete; the smoke test will be skipped"
else
    warn "no game directory: pass --game-dir /path/to/game (docs/GAME_DATA.md)"
fi

# --- 3. configure ------------------------------------------------------------
if [ "$REBUILD" -eq 1 ]; then
    say "Wiping build/"
    rm -rf build
fi

CMAKE_ARGS=(-S . -B build -DCMAKE_BUILD_TYPE=Release -DMONTEZUMA_GEN_DIR="$GEN_DIR")
[ -n "$GAME_DIR" ] && CMAKE_ARGS+=(-DMONTEZUMA_GAME_DIR="$GAME_DIR")

say "CMake configure"
cmake "${CMAKE_ARGS[@]}"

# --- 4. build ----------------------------------------------------------------
if [ -z "$JOBS" ]; then
    JOBS=$(nproc 2>/dev/null || echo 2)
    [ "$JOBS" -gt 4 ] && JOBS=4        # generated code is -O0 but each TU is big
fi
say "Building with -j$JOBS (411 generated units at -O0; this takes a while)"
cmake --build build -j"$JOBS"

BIN="$PROJ/build/montezuma"
[ -x "$BIN" ] || die "build finished but $BIN is missing"
ls -lh "$BIN"

# --- 5. smoke test -----------------------------------------------------------
if [ -n "$GAME_DIR" ] && [ -f "$GAME_DIR/TheTreasuresofMontezuma.exe" ]; then
    say "Smoke test: 5 seconds, headless"
    LOG="$PROJ/build/smoke.log"
    ( cd build && SDL_VIDEODRIVER=dummy SDL_AUDIODRIVER=dummy HLE_BOOT_PERMISSIVE=1 \
        timeout 5s ./montezuma "$GAME_DIR/TheTreasuresofMontezuma.exe" ) > "$LOG" 2>&1 || true
    if grep -qi "CRASH TRACE\|Segmentation" "$LOG"; then
        warn "the smoke test crashed; see $LOG"
    elif grep -q "cwd=" "$LOG"; then
        printf '  started fine: %s\n' "$(grep -m1 'cwd=' "$LOG")"
    else
        warn "no startup line in $LOG"
    fi
    grep -oE '^\[D3D8\] [A-Za-z0-9_]+' "$LOG" 2>/dev/null | sort | uniq -c | sort -rn | head -10 \
        | sed 's/^/  /' || true
else
    say "Smoke test skipped (no game files)"
fi

say "Done"
echo "  binary:  $BIN"
if [ -f "$PROJ/build/run-game.sh" ]; then
    echo "  launch:  $PROJ/build/run-game.sh"
elif [ -n "$GAME_DIR" ]; then
    echo "  launch:  $BIN $GAME_DIR/TheTreasuresofMontezuma.exe"
fi
