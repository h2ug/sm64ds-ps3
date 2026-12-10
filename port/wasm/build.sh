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
B=${PORT_WASM_BUILD:-$REPO/build-wasm}
if [ ! -f "$B/build.ninja" ]; then
    cmake -S "$REPO/port" -B "$B" -G Ninja \
        -DCMAKE_TOOLCHAIN_FILE="$HERE/toolchain.cmake" -DWASI_SDK_PREFIX="$TOOLS/wasi-sdk" \
        -DCMAKE_BUILD_TYPE=Release
fi
exec ninja -C "$B" "$@"
