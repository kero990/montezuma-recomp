#!/usr/bin/env bash
# =============================================================================
# ci_deps.sh - make the generated recompiled tree available for a CI build
# =============================================================================
# The recompiled C tree (src/game/recomp/gen) is NOT distributed with this
# repository (docs/RECOMPILED_CODE.md): it is a derivative of the copyrighted
# game and is produced by the recompiler from the original EXE.
#
# The game files (assets/) are not needed by CI at all: mobile packages and
# the Linux package contain no game data -- the user imports it at first run
# (docs/BUILD-MOBILE.md).
#
# CI gets the generated tree from WebDAV at run time (repository secrets, same
# convention as the other ports):
#
#   WEBDAV_URL    directory holding gen.tar.gz
#                 e.g. https://host/dav/montezuma
#   WEBDAV_USER   optional HTTP basic auth user
#   WEBDAV_PASS   optional HTTP basic auth password
#
#   gen.tar.gz    contains src/game/recomp/gen/...  (paths relative to repo root)
#
# The archive is cached by the workflow in the Actions cache after the first
# successful fetch, so only a cold cache downloads it again.
#
# Build the archive once on the machine that generated the tree:
#   tar -czf gen.tar.gz -C /path/to/repo src/game/recomp/gen
# and upload it into the WebDAV directory WEBDAV_URL points at.
#
# If the files are already in the working tree (a developer machine that has
# them), this script does nothing.
#
# Usage:
#   tools/ci_deps.sh --check   prints "ready=true|false" (tree present or WEBDAV_URL set)
#   tools/ci_deps.sh           downloads + extracts gen.tar.gz
# =============================================================================
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT"

GEN_MARK="src/game/recomp/gen/recomp_funcs.h"

have_gen() { [ -f "$GEN_MARK" ]; }

if [ "${1:-}" = "--check" ]; then
    if have_gen || [ -n "${WEBDAV_URL:-}" ]; then
        echo "ready=true"
    else
        echo "ready=false"
    fi
    exit 0
fi

if have_gen; then
    echo "deps: generated tree already in the working tree"
    exit 0
fi

if [ -z "${WEBDAV_URL:-}" ]; then
    echo "ERROR: $GEN_MARK is missing and WEBDAV_URL is not set." >&2
    echo "  Set repository secrets WEBDAV_URL / WEBDAV_USER / WEBDAV_PASS (see" >&2
    echo "  docs/BUILD-MOBILE.md) or put the generated tree in the working tree." >&2
    exit 1
fi

BASE="${WEBDAV_URL%/}"
AUTH=()
if [ -n "${WEBDAV_USER:-}" ] || [ -n "${WEBDAV_PASS:-}" ]; then
    AUTH=(--user "${WEBDAV_USER:-}:${WEBDAV_PASS:-}")
fi

tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

echo "deps: downloading gen.tar.gz from WebDAV"
curl -fsSL --retry 3 --retry-delay 5 --connect-timeout 20 \
    ${AUTH[@]+"${AUTH[@]}"} "$BASE/gen.tar.gz" -o "$tmp/gen.tar.gz"
tar -xzf "$tmp/gen.tar.gz" -C "$ROOT"

have_gen || { echo "ERROR: $GEN_MARK still missing after extraction (check archive layout)" >&2; exit 1; }
echo "deps: ready"
