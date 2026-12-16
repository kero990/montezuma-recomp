#!/usr/bin/env bash
# =============================================================================
# ci_deps.sh - make the two inputs that are NOT in git available for a build
# =============================================================================
# The recompiled C tree (src/game/recomp/gen) and the game files (assets/) are
# not distributed with this repository (docs/RECOMPILED_CODE.md,
# docs/GAME_DATA.md): both are derivatives of / copies of the copyrighted game.
#
# CI gets them from WebDAV at run time (repository secrets, same convention as
# the other ports):
#
#   WEBDAV_URL    directory holding gen.tar.gz and game.tar.gz
#                 e.g. https://host/dav/montezuma
#   WEBDAV_USER   optional HTTP basic auth user
#   WEBDAV_PASS   optional HTTP basic auth password
#
#   gen.tar.gz    contains src/game/recomp/gen/...   (paths relative to repo root)
#   game.tar.gz   contains assets/...                (EXE + Data/ + Music/ + bass.dll)
#
# The archives are cached by the workflow in the Actions cache after the first
# successful fetch, so only a cold cache downloads them again.
#
# Build the archives once on the machine that generated the tree:
#   tar -czf gen.tar.gz  -C /path/to/repo src/game/recomp/gen
#   tar -czf game.tar.gz -C /path/to/repo assets
# and upload both into the WebDAV directory WEBDAV_URL points at.
#
# If the files are already in the working tree (a developer machine that has
# them), this script does nothing.
#
# Usage:
#   tools/ci_deps.sh --check   prints "ready=true|false" (files present or WEBDAV_URL set)
#   tools/ci_deps.sh           downloads + extracts gen.tar.gz and game.tar.gz
# =============================================================================
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

GEN_MARK="src/game/recomp/gen/recomp_funcs.h"
GAME_MARK="assets/TheTreasuresofMontezuma.exe"

have_gen()  { [ -f "$GEN_MARK" ]; }
have_game() { [ -f "$GAME_MARK" ]; }

if [ "${1:-}" = "--check" ]; then
    if { have_gen && have_game; } || [ -n "${WEBDAV_URL:-}" ]; then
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

if [ -z "${WEBDAV_URL:-}" ]; then
    echo "ERROR: $GEN_MARK or $GAME_MARK is missing and WEBDAV_URL is not set." >&2
    echo "  Set repository secrets WEBDAV_URL / WEBDAV_USER / WEBDAV_PASS (see" >&2
    echo "  docs/BUILD-MOBILE.md) or put the files in the working tree." >&2
    exit 1
fi

BASE="${WEBDAV_URL%/}"
AUTH=()
if [ -n "${WEBDAV_USER:-}" ] || [ -n "${WEBDAV_PASS:-}" ]; then
    AUTH=(--user "${WEBDAV_USER:-}:${WEBDAV_PASS:-}")
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

fetch() {
    echo "deps: downloading $1 from WebDAV"
    curl -fsSL --retry 3 --retry-delay 5 --connect-timeout 20 \
        ${AUTH[@]+"${AUTH[@]}"} "$BASE/$1" -o "$tmp/$1"
}

if ! have_gen; then
    fetch gen.tar.gz
    tar -xzf "$tmp/gen.tar.gz" -C "$ROOT"
fi
if ! have_game; then
    fetch game.tar.gz
    tar -xzf "$tmp/game.tar.gz" -C "$ROOT"
fi

have_gen  || { echo "ERROR: $GEN_MARK still missing after extraction (check archive layout)" >&2; exit 1; }
have_game || { echo "ERROR: $GAME_MARK still missing after extraction (check archive layout)" >&2; exit 1; }
echo "deps: ready"
