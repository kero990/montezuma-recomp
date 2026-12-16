#!/bin/sh
# Run the recompiled Treasures of Montezuma (Linux x86_64 desktop build).
# Copied next to the binary as run-game.sh by CI.
# Runtime deps: SDL2 (libsdl2-2.0-0) and a Vulkan 1.0 loader (libvulkan1) with
# a working driver; without Vulkan it falls back to the CPU rasteriser.
# Expects the game files at assets/ next to the binary (Data/, Music/, bass.dll).
d=$(cd "$(dirname "$0")" && pwd)
: "${MONTEZUMA_RENDER_BACKEND:=vk}"
export MONTEZUMA_RENDER_BACKEND
exec "$d/montezuma" "$d/assets/TheTreasuresofMontezuma.exe" "$@"
