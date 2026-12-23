#!/bin/sh
# Run the recompiled Treasures of Montezuma (Linux x86_64 / arm64 desktop build).
# Copied next to the binary as run-game.sh by CI.
# Runtime deps: SDL2/SDL2_ttf are bundled in ./lib with $ORIGIN/lib rpath, so
# no system SDL2 install is needed. A Vulkan 1.0 loader (libvulkan1) with a
# working driver is optional; without Vulkan it falls back to the CPU rasteriser.
#
# The package carries NO game data (copyrighted, and the game is large).  The
# game files are imported by the user: point this script at the folder that
# holds TheTreasuresofMontezuma.exe (with Data/, Music/, bass.dll next to it):
#
#   ./run-game.sh /path/to/game [game args...]
#   MONTEZUMA_GAME_DIR=/path/to/game ./run-game.sh [game args...]
#
# With no argument it looks in ./assets and ./game next to the binary.
d=$(cd "$(dirname "$0")" && pwd)
g=${MONTEZUMA_GAME_DIR:-}
if [ -n "$g" ]; then
    :
elif [ $# -gt 0 ] && [ -f "$1/TheTreasuresofMontezuma.exe" ]; then
    g=$1
    shift
elif [ -f "$d/assets/TheTreasuresofMontezuma.exe" ]; then
    g=$d/assets
elif [ -f "$d/game/TheTreasuresofMontezuma.exe" ]; then
    g=$d/game
else
    echo "usage: $0 <game-dir> [game args...]" >&2
    echo "  <game-dir> must contain TheTreasuresofMontezuma.exe, Data/, Music/, bass.dll" >&2
    exit 2
fi
case "$g" in
    /*) ;;
    *)  g="$PWD/$g" ;;
esac
: "${MONTEZUMA_RENDER_BACKEND:=vk}"
export MONTEZUMA_RENDER_BACKEND
exec "$d/montezuma" "$g/TheTreasuresofMontezuma.exe" "$@"
