#!/usr/bin/env bash
# Build picox86: the PC tools (host/: pcemu, sst_runner) and the Pico firmware
# (picox86/). Tools on the PATH are used first, else the newest copies the
# Raspberry Pi Pico VS Code extension installed in ~/.pico-sdk.
#
#   ./build.sh                 PC tools + Pico 2 firmware
#   ./build.sh pico            firmware for the original Pico (RP2040)
#   ./build.sh all             firmware for both boards
#   ./build.sh pico2 host      just the PC tools ("firmware" for just firmware)
set -euo pipefail
cd "$(dirname "$0")"
board=${1:-pico2}
only=${2:-all}

find_tool() { # name, glob under ~/.pico-sdk
    command -v "$1" 2>/dev/null && return
    ls -d "$HOME"/.pico-sdk/$2 2>/dev/null | sort -V | tail -n 1 | grep . ||
        { echo "$1 not found: install it, or the Raspberry Pi Pico VS Code extension" >&2; exit 1; }
}

cmake=$(find_tool cmake 'cmake/v*/bin/cmake')
echo "cmake: $cmake"

if [ "$only" != firmware ]; then
    "$cmake" -S host -B host/build -DCMAKE_BUILD_TYPE=Release
    "$cmake" --build host/build
    echo "PC tools: host/build/pcemu, host/build/sst_runner"
fi

if [ "$only" != host ]; then
    ninja=$(find_tool ninja 'ninja/v*/ninja')
    if [ "$board" = all ]; then boards="pico pico2"; else boards=$board; fi
    for b in $boards; do
        "$cmake" -G Ninja -DCMAKE_MAKE_PROGRAM="$ninja" -DPICO_BOARD="$b" \
            -S picox86 -B "picox86/build-$b"
        "$cmake" --build "picox86/build-$b"
        echo "firmware ($b): picox86/build-$b/picox86.uf2"
    done
fi
