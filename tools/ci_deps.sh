#!/usr/bin/env bash
# =============================================================================
# ci_deps.sh - CI helper: make the two inputs that are NOT in git available
# =============================================================================
# The recompiled C tree (src/game/recomp/gen) and the game files (assets/) are
# not distributed with the repository (docs/RECOMPILED_CODE.md, docs/GAME_DATA.md).
# CI gets them from a GitHub release tagged "deps" of the same repository:
#
#   gen.tar.gz    contains src/game/recomp/gen/...    (paths relative to repo root)
#   game.tar.gz   contains assets/...                 (EXE + Data/ + Music/ + bass.dll)
#
# Build them once on the machine that generated the tree:
#   tar -czf gen.tar.gz  -C /path/to/repo src/game/recomp/gen
#   tar -czf game.tar.gz -C /path/to/repo assets
#   gh release create deps gen.tar.gz game.tar.gz -R <owner>/<repo> --title "CI inputs"
#
# If the files are already in the working tree (e.g. committed in a private
# repo), this script does nothing.
#
# Usage:
#   tools/ci_deps.sh --check   prints "ready=true|false" for GitHub Actions
#   tools/ci_deps.sh           downloads + extracts gen.tar.gz and game.tar.gz
#
# Environment: GH_TOKEN / GITHUB_TOKEN (gh CLI), MONTEZUMA_DEPS_TAG (default "deps")
# =============================================================================
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

TAG="${MONTEZUMA_DEPS_TAG:-deps}"
GEN_MARK="src/game/recomp/gen/recomp_funcs.h"
GAME_MARK="assets/TheTreasuresofMontezuma.exe"

have_gen()  { [ -f "$GEN_MARK" ]; }
have_game() { [ -f "$GAME_MARK" ]; }

release_has() {
    command -v gh >/dev/null 2>&1 || return 1
    [ -n "${GITHUB_REPOSITORY:-}" ] || return 1
    local names
    names=$(gh release view "$TAG" -R "$GITHUB_REPOSITORY" --json assets -q '.assets[].name' 2>/dev/null) || return 1
    printf '%s\n' "$names" | grep -qx gen.tar.gz && printf '%s\n' "$names" | grep -qx game.tar.gz
}

if [ "${1:-}" = "--check" ]; then
    if { have_gen && have_game; } || release_has; then
        echo "ready=true"
    else
        echo "ready=false"
    fi
    exit 0
fi

if have_gen && have_game; then
    echo "deps: generated tree and game data already in the working tree"
    exit 0
fi
command -v gh >/dev/null 2>&1 || { echo "ERROR: gh CLI not found (needed to download the '$TAG' release)" >&2; exit 1; }
[ -n "${GITHUB_REPOSITORY:-}" ] || { echo "ERROR: GITHUB_REPOSITORY is not set" >&2; exit 1; }

dl="$ROOT/.ci-deps"
mkdir -p "$dl"
if ! have_gen; then
    echo "deps: downloading gen.tar.gz from release '$TAG'"
    gh release download "$TAG" -R "$GITHUB_REPOSITORY" -p gen.tar.gz -D "$dl" --clobber
    tar -xzf "$dl/gen.tar.gz" -C "$ROOT"
fi
if ! have_game; then
    echo "deps: downloading game.tar.gz from release '$TAG'"
    gh release download "$TAG" -R "$GITHUB_REPOSITORY" -p game.tar.gz -D "$dl" --clobber
    tar -xzf "$dl/game.tar.gz" -C "$ROOT"
fi

have_gen  || { echo "ERROR: $GEN_MARK still missing after extraction (check archive layout)" >&2; exit 1; }
have_game || { echo "ERROR: $GAME_MARK still missing after extraction (check archive layout)" >&2; exit 1; }
echo "deps: ready"
