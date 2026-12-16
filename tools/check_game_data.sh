#!/bin/sh
# Check that a directory really is a usable copy of the game's install dir.
#
#   tools/check_game_data.sh [/path/to/game]
#
# Default: $MONTEZUMA_GAME_DIR, then ./assets, then ../game-data.
# Exit status: 0 required files present (warnings allowed), 1 something missing.
set -u

dir="${1:-${MONTEZUMA_GAME_DIR:-}}"
if [ -z "$dir" ]; then
    for c in ./assets ./game-data ../game-data; do
        if [ -d "$c" ]; then dir="$c"; break; fi
    done
fi
if [ -z "$dir" ]; then
    echo "usage: $0 /path/to/game" >&2
    echo "  (or set MONTEZUMA_GAME_DIR, or put the files in ./assets)" >&2
    exit 1
fi

# The install dir may be from a case-insensitive filesystem: Data/data, Music/music.
find_ci() {                   # find_ci <dir> <name> -> path or empty
    [ -e "$1/$2" ] && { echo "$1/$2"; return; }
    p=$(find "$1" -maxdepth 1 -iname "$2" 2>/dev/null | head -1)
    [ -n "$p" ] && echo "$p"
}
# find_dir_ci <dir> <name>
find_dir_ci() {
    [ -d "$1/$2" ] && { echo "$1/$2"; return; }
    for p in "$1"/*; do
        [ -d "$p" ] || continue
        n=$(basename "$p")
        [ "$(echo "$n" | tr 'A-Z' 'a-z')" = "$2" ] && { echo "$p"; return; }
    done
}

[ -d "$dir" ] || { echo "not a directory: $dir" >&2; exit 1; }
echo "checking: $dir"

fail=0
req() {                        # req <path> <what>
    if [ -e "$1" ]; then
        printf '  ok       %s\n' "$2"
    else
        printf '  MISSING  %s\n' "$2"; fail=1
    fi
}
opt() {
    if [ -e "$1" ]; then printf '  ok       %s\n' "$2"; else printf '  absent   %s\n' "$2"; fi
}

EXE=$(find_ci "$dir" "TheTreasuresofMontezuma.exe")
req "${EXE:-/nonexistent}" "TheTreasuresofMontezuma.exe"
BASS=$(find_ci "$dir" "bass.dll")
req "${BASS:-/nonexistent}" "bass.dll"
DATA=$(find_dir_ci "$dir" "data")
req "${DATA:-/nonexistent}/" "Data/"
if [ -n "${DATA:-}" ]; then
    opt "$(find_ci "$DATA/Config" "Options.ini")" "Data/Config/Options.ini"
    gfx=$(find_dir_ci "$DATA" "gfx")
    opt "${gfx:-/nonexistent}/Cursor.tga" "Data/Gfx/Cursor.tga"
    sfx=$(find_dir_ci "$DATA" "sfx")
    if [ -d "${sfx:-/nonexistent}" ]; then
        n=$(find "$sfx" -maxdepth 1 -iname '*.wav' | wc -l)
        printf '  ok       Data/Sfx/ (%s wav)\n' "$n"
    else
        printf '  absent   Data/Sfx/\n'
    fi
fi
MUSIC=$(find_dir_ci "$dir" "music")
if [ -n "${MUSIC:-}" ]; then
    n=$(find "$MUSIC" -maxdepth 1 -iname '*.ogg' | wc -l)
    if [ "$n" -eq 0 ]; then
        printf '  WARN     Music/ present but no .ogg (no music)\n'
    else
        printf '  ok       Music/ (%s ogg)\n' "$n"
    fi
else
    printf '  WARN     Music/ absent (the game runs, silently)\n'
fi

if [ "$fail" -ne 0 ]; then
    echo
    echo "This does not look like the game's install directory." >&2
    echo "See docs/GAME_DATA.md for what is needed and where to put it." >&2
    exit 1
fi
echo
echo "looks usable. Build with -DMONTEZUMA_GAME_DIR=$dir"
