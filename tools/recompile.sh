#!/bin/sh
# tools/recompile.sh -- original EXE -> the recompiled C tree the build compiles.
#
# The recompiled sources are not distributed (they are a derivative of a
# copyrighted game), and neither is the recompiler. Both come from your side:
#
#   1. an original TheTreasuresofMontezuma.exe, and
#   2. the pcrecomp toolchain that lifts it:  https://github.com/sp00nznet/pcrecomp
#
# This script runs the whole chain, in the order the build expects:
#
#   EXE --[pcrecomp lift]--> gen/recomp_NNNN.c
#       --[split_gen.py]----> gen/split/recomp_NNNN_MM.c   (gcc ICEs on the raw files)
#       --[patch_jmp.py]----> setjmp/longjmp landing pads
#       --[patch_eh.py]-----> C++ EH landing pad
#       --[patch_dispatch.py]-> hand-lifted functions into the tables
#       --[verify_gen.py]---> compare against the fingerprint we tested
#
# Then: cmake -B build && cmake --build build
#
# Usage:
#   tools/recompile.sh                       # ./assets/...exe, pcrecomp from nearby
#   tools/recompile.sh --exe /path/game.exe
#   tools/recompile.sh --pcrecomp /path/to/pcrecomp
#   PCRECOMP=/path/to/pcrecomp tools/recompile.sh
set -eu

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

EXE="$ROOT/assets/TheTreasuresofMontezuma.exe"
GEN="$ROOT/src/game/recomp/gen"
PC="${PCRECOMP:-}"
FORCE=0
SKIP_VERIFY=0

# SHA-256 of the executable this port was lifted from. A different build of the
# game has different addresses, and every patch below is addressed by VA, so
# the chain would fail halfway with a confusing message. Check up front.
KNOWN_SHA=99c4a6eab6eb67abf46cdfead8a4b23a83c2c58ab8db25b3f6b08d9cd7a0160f

say() { printf '%s\n' "$*"; }
die() { printf 'recompile: %s\n' "$*" >&2; exit 1; }

while [ $# -gt 0 ]; do
    case "$1" in
        --exe)        EXE=$2; shift 2 ;;
        --gen)        GEN=$2; shift 2 ;;
        --pcrecomp)   PC=$2; shift 2 ;;
        --force)      FORCE=1; shift ;;
        --skip-verify) SKIP_VERIFY=1; shift ;;
        -h|--help)    sed -n '2,/^set -eu/p' "$0" | sed 's/^# \{0,1\}//; $d'; exit 0 ;;
        *)            die "unknown option: $1 (try --help)" ;;
    esac
done

# ---- 1. the game executable -------------------------------------------------
[ -f "$EXE" ] || die "no executable at $EXE
  Put your own copy of TheTreasuresofMontezuma.exe in ./assets, or pass --exe.
  See docs/GAME_DATA.md."

if command -v sha256sum >/dev/null 2>&1; then
    have=$(sha256sum "$EXE" | cut -d' ' -f1)
    if [ "$have" != "$KNOWN_SHA" ]; then
        say "warning: this executable is not the build this port was tested on."
        say "  expected sha256 $KNOWN_SHA"
        say "  found    sha256 $have"
        if [ "$FORCE" != 1 ]; then
            die "refusing to continue (addresses will not match). Re-run with --force
  if you want to try anyway -- the patch steps will report which VAs moved."
        fi
    fi
fi

# ---- 2. the recompiler ------------------------------------------------------
find_pcrecomp() {
    for d in "$PC" "$(dirname "$ROOT")/pcrecomp" "$(dirname "$ROOT")/pcrecomp-main" \
             "$HOME/pcrecomp" "$HOME/src/pcrecomp" "$HOME/pcrecomp-main"; do
        [ -n "$d" ] || continue
        [ -f "$d/tools/lift/translator.py" ] && { printf '%s\n' "$d"; return 0; }
    done
    return 1
}
PC=$(find_pcrecomp) || die "pcrecomp not found.
  It is the lifter that turns the EXE into C; it is a separate project:
      git clone https://github.com/sp00nznet/pcrecomp
  Then point this script at it:
      tools/recompile.sh --pcrecomp /path/to/pcrecomp
  or export PCRECOMP=/path/to/pcrecomp.
  See docs/RECOMPILED_CODE.md for why the tree is not in this repository."
say "pcrecomp: $PC"

# ---- 3. python and its one dependency ---------------------------------------
PY=""
for c in python3 python; do
    command -v "$c" >/dev/null 2>&1 && { PY=$c; break; }
done
[ -n "$PY" ] || die "python not found (pcrecomp is a Python tool)"
"$PY" -c 'import capstone' 2>/dev/null || die \
    "the Python package 'capstone' is missing:  $PY -m pip install capstone"

# ---- 4. lift ----------------------------------------------------------------
# The raw tree is ~42 translations units totalling ~340 MB and takes about five
# minutes. Clear only the files this step owns: MANIFEST.sha256 stays.
mkdir -p "$GEN"
rm -rf "$GEN/split"
rm -f "$GEN"/recomp_*.c "$GEN/recomp_funcs.h"

say ""
say "== lift =="
( cd "$PC" && "$PY" -m tools "$EXE" --all --split 400 -o "$GEN" )

# pcrecomp writes with the host's line endings. MANIFEST.sha256 is computed on
# LF, and the whole point of the manifest is that a tree built on Windows and
# one built on Linux compare equal, so normalise here.
"$PY" - "$GEN/recomp_funcs.h" "$GEN/recomp_dispatch.c" <<'PY_EOF'
import sys
for p in sys.argv[1:]:
    with open(p, 'rb') as f:
        d = f.read()
    n = d.replace(b'\r\n', b'\n')
    if n != d:
        with open(p, 'wb') as f:
            f.write(n)
PY_EOF

# ---- 5. split, then the three patch passes ----------------------------------
say ""
say "== split =="
"$PY" "$ROOT/tools/split_gen.py" --gen "$GEN" --per-chunk 40

say ""
say "== patch: setjmp/longjmp =="
"$PY" "$ROOT/tools/patch_jmp.py" --gen "$GEN/split"

say ""
say "== patch: C++ exception handling =="
"$PY" "$ROOT/tools/patch_eh.py" --gen "$GEN/split"

say ""
say "== patch: hand-lifted functions =="
"$PY" "$ROOT/tools/patch_dispatch.py" --gen "$GEN"

# ---- 6. check against the tree this port was tested on ----------------------
if [ "$SKIP_VERIFY" != 1 ]; then
    say ""
    say "== verify against MANIFEST.sha256 =="
    if "$PY" "$ROOT/tools/verify_gen.py" --gen "$GEN"; then
        say "the generated tree is bit-identical to the tested one."
    else
        # Not fatal: a newer pcrecomp may emit different (better) code, and the
        # build may well work. But nothing here was tested on that tree, so say
        # so instead of pretending.
        say ""
        say "warning: the tree differs from the one this port was tested on."
        say "  That is expected with a different pcrecomp version; the build may"
        say "  still work, but a failure is not a bug in this repository. If the"
        say "  diff is large, check out the pcrecomp revision listed in"
        say "  docs/RECOMPILED_CODE.md."
    fi
fi

say ""
say "done. next:"
say "  cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build -j\$(nproc)"
say "  ./build_and_run.sh --game-dir \"$(dirname "$EXE")\""
