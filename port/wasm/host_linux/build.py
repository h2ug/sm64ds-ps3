#!/usr/bin/env python3
"""port/wasm/host_linux/build.py -- wasm module -> C (wasm2c) -> native Linux executable
with the SDL2 host.

usage: build.py [--wasm PATH] [--out DIR] [-j N] [-O LEVEL]
  --wasm  the linked module (default: build-wasm/walk_window)
  --out   where everything goes (default: build-wasm/linux); binary: OUT/sm64ds-linux

Everything written is under --out, inside the gitignored build directory: the C is
generated from a module that can embed data from the player's ROM, so none of it is
ever committed or shipped. What is changed in that C: host_common/w2cgen.py.
"""
import argparse
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
COMMON = os.path.join(HERE, "..", "host_common")
sys.path.insert(0, COMMON)
import w2cgen as gen


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--wasm", default=gen.MODULE)
    ap.add_argument("--out", default=os.path.join(gen.REPO, "build-wasm", "linux"))
    ap.add_argument("-j", type=int, default=os.cpu_count() or 4)
    ap.add_argument("-O", dest="opt", default="2")
    a = ap.parse_args()
    w2c = os.path.join(a.out, "w2c")
    objd = os.path.join(a.out, "obj")
    os.makedirs(objd, exist_ok=True)
    gen.generate(a.wasm, w2c)

    inc = ["-I" + w2c, "-I" + os.path.join(gen.WABT, "include"), "-I" + gen.RT, "-I" + COMMON, "-I" + HERE,
           "-I" + os.path.join(gen.REPO, "port", "third_party", "stb")]
    sdl = subprocess.run(["pkg-config", "--cflags", "sdl2"], capture_output=True, text=True).stdout.split()
    sdl_libs = subprocess.run(["pkg-config", "--libs", "sdl2"], capture_output=True, text=True).stdout.split()
    gen_flags = ["-O" + a.opt, "-fno-strict-aliasing", "-w"] + inc
    rt_flags = ["-O2", "-g", "-DWASM_RT_TRAP_HANDLER=host_trap"] + inc
    host_flags = ["-O2", "-g", "-Wall", "-Wno-unused-parameter"] + inc + sdl
    host_h = [os.path.join(COMMON, f) for f in ("host.h", "hostmem.h", "pack.h", "cart.h", "testaid.h")] + [os.path.join(HERE, f) for f in ("port_sdl.h", "coop.h")]

    def obj(src):
        return os.path.join(objd, os.path.splitext(os.path.basename(src))[0] + ".o")

    units = [(src, obj(src), gen_flags, []) for src in gen.parts(w2c)]
    units += [(src, obj(src), rt_flags, []) for src in (os.path.join(gen.RT, "wasm-rt-impl.c"),
                                                        os.path.join(gen.RT, "wasm-rt-mem-impl.c"))]
    units += [(src, obj(src), host_flags, host_h) for src in
              [os.path.join(HERE, f) for f in ("main.c", "port_sdl.c", "coop.c")] +
              [os.path.join(COMMON, f) for f in ("wasi.c", "pack.c", "cart.c", "reports.c", "testaid.c")]]
    gen.compile_units(["gcc", "-std=gnu11"], units, gen.generated_headers(w2c), a.j)
    exe = os.path.join(a.out, "sm64ds-linux")
    gen.run(["gcc", "-o", exe] + [u[1] for u in units] + ["-rdynamic", "-lm", "-lpthread", "-ldl"] + sdl_libs)
    print("built " + exe)


if __name__ == "__main__":
    main()
