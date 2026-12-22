#!/bin/sh
# Build the PC port for wasm32 (first stage of the PS3 route; see port/wasm/README.md).
#   port/wasm/build.sh [ninja args...]      e.g.  port/wasm/build.sh -k 0 walk_window
# Expects the toolchains under ../tools (wasi-sdk, wabt, venv) beside the repo, or
# PORT_TOOLS pointing at that directory.
set -e
HERE=$(cd "$(dirname "$0")" && pwd)
REPO=$(cd "$HERE/../.." && pwd)
TOOLS=${PORT_TOOLS:-$(cd "$REPO/.." && pwd)/tools}
export PATH="$TOOLS/venv/bin:$HERE/tools/bin:$PATH"
export SM64DS_UNDNAME="$HERE/tools/bin/undname"
export PORT_WASI_SDK="$TOOLS/wasi-sdk"
# PORT_WASM_PS3=1: the PS3's module, with smaller picture buffers, in build-wasm-ps3
if [ "${PORT_WASM_PS3:-0}" = 1 ]; then
    B=${PORT_WASM_BUILD:-$REPO/build-wasm-ps3}; TIER=ON
else
    B=${PORT_WASM_BUILD:-$REPO/build-wasm}; TIER=OFF
fi
# PORT_WASM_PUBLIC=1: the module of a package for everybody. It holds none of the cartridge's data: its tables stay empty until
# build/assets/romdata.bin fills them, which the player's console makes (host_common/cart.c). In build-wasm-ps3-public.
CLEAN=OFF
if [ "${PORT_WASM_PUBLIC:-0}" = 1 ]; then
    [ "$TIER" = ON ] || { echo "build.sh: PORT_WASM_PUBLIC goes with PORT_WASM_PS3=1"; exit 2; }
    B=${PORT_WASM_BUILD:-$REPO/build-wasm-ps3-public}; CLEAN=ON
fi
if [ ! -f "$B/build.ninja" ]; then
    cmake -S "$REPO/port" -B "$B" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$HERE/toolchain.cmake" -DWASI_SDK_PREFIX="$TOOLS/wasi-sdk" \
        -DCMAKE_BUILD_TYPE=Release -DPORT_WASM_SMALL_TIER=$TIER -DPORT_ROM_CLEAN=$CLEAN
fi
exec ninja -C "$B" "$@"
