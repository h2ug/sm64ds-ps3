#!/usr/bin/env python3
"""port/wasm/host_ps3/build.py -- wasm module -> C (wasm2c) -> PS3 program, and its package.

usage: build.py [--wasm PATH] [--out DIR] [-j N] [--pkg] [--checked]
  --wasm  the linked module (default: build-wasm-ps3/walk_window, from PORT_WASM_PS3=1 port/wasm/build.sh)
  --out   where everything goes (default: build-wasm/ps3)
  --pkg   also make OUT/sm64ds.pkg, to install on the console or in RPCS3
  --checked  compare every memory access and function pointer, as the Linux build does. Slow.

OUT/game/ is laid out like the installed game: boot OUT/game/USRDIR/EBOOT.BIN in RPCS3, or
put the folder into a console's /dev_hdd0/game/ under the name TITLE_ID.

PRIVATE: the program embeds data from the player's ROM and game/ holds the assets extracted
from it. Both stay in the gitignored build directory and are never published or passed on.

Needs the PSL1GHT SDK: $PS3DEV, or ~/ps3dev. What is changed in the generated C:
host_common/w2cgen.py."""
import argparse
import glob
import os
import re
import shutil
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
COMMON = os.path.join(HERE, "..", "host_common")
sys.path.insert(0, COMMON)
import w2cgen as gen

TITLE = "SM64DS PC port (private test)"
TITLE_ID = "SMDS00001"
CONTENT_ID = "UP0001-%s_00-0000000000000000" % TITLE_ID
PS3DEV = os.environ.get("PS3DEV") or os.path.expanduser("~/ps3dev")
os.environ.setdefault("PSL1GHT", PS3DEV)   # the linker looks for its start-up files there
PPU = os.path.join(PS3DEV, "ppu", "bin", "ppu-")
TOOL = os.path.join(PS3DEV, "bin", "")

CPU = ["-std=gnu99", "-mcpu=cell", "-mhard-float", "-fno-strict-aliasing", "-fno-math-errno",
       # the end of the module's memory and its stack pointer live there (w2c_ps3.h)
       "-ffixed-r14", "-ffixed-r15",
       # a*b+c in one step rounds once instead of twice: other results than the other builds
       "-ffp-contract=off"]
WASM_RT = ["-DWABT_BIG_ENDIAN=1",
           # memory comes from mem.c and is checked by hand: no mmap, no signals, no guard pages
           "-DWASM_RT_USE_MMAP=0", "-DWASM_RT_MEMCHECK_BOUNDS_CHECK=1", "-DWASM_RT_MEMCHECK_GUARD_PAGES=0",
           "-DWASM_RT_NONCONFORMING_UNCHECKED_STACK_EXHAUSTION=1"]
LIBS = ["-lgcm_sys", "-lrsx", "-lsysutil", "-lio", "-laudio", "-lrt", "-llv2", "-lm"]

# of build-wasm/root (the folder the module runs in): what is the player's or a run's own stays out
NOT_SHIPPED = ("save", "cache", "playlog", "sm64ds-crashes", "settings.json", "settings.json.lastgood")
EMPTY_DIRS = ("save", "cache", "playlog", "sm64ds-crashes")


MODULE_SP = "instance->w2c_0x5F_stack_pointer"
SP_SETUP = re.compile(r"  " + re.escape(MODULE_SP) + r" = \d+u;\n")


def fast(w2c):
    """Puts w2c_ps3.h to work in the generated C."""
    path = os.path.join(w2c, "sm64-impl.h")
    with open(path, "a") as f:
        f.write('\n#include "w2c_ps3.h"   /* port/wasm/host_ps3 */\n')
    set_up = 0
    for p in gen.parts(w2c):
        s = open(p).read()
        # the instance keeps the value the module starts with, and main.c takes it from there
        first = SP_SETUP.findall(s)
        address = s.count("return &" + MODULE_SP + ";")
        set_up += len(first)
        s = s.replace(MODULE_SP, "g_module_sp")
        for line in first:
            s = s.replace(line.replace(MODULE_SP, "g_module_sp"), line)
        s = s.replace("return &g_module_sp;", "return &" + MODULE_SP + ";")
        if s.count(MODULE_SP) != len(first) + address:
            sys.exit("build.py: the module's stack pointer is used in an unknown way; update fast()")
        # every int fits a double: one rounding, and no long way round to avoid a second one
        s = s.replace("(f32)(s32)(", "(f32)(f64)(s32)(")
        s = re.sub(r"= \(f32\)\((var_i\d+)\);", r"= (f32)(f64)(\1);", s)
        open(p, "w").write(s)
    if set_up != 1:
        sys.exit("build.py: the module's stack pointer is set up %d times, not once; update fast()" % set_up)


def gates(objd, module_objs):
    """What the module's code calls outside itself, it calls through a row of jumps at the start of
    the program (gates.S, made here). So as long as the module stays the same, its code does too, to
    the last byte, whatever becomes of the host's: RPCS3 keeps the code it has translated by its
    content, and a change to the host costs it seconds instead of minutes. Returns the object and
    the linker's options for it."""
    used = set(gen.run([PPU + "nm", "-u"] + module_objs).stdout.split()) - {"U"}
    used = {n for n in used if not n.endswith(":")}
    own = {l.split()[-1] for l in gen.run([PPU + "nm", "--defined-only"] + module_objs).stdout.splitlines() if len(l.split()) == 3}
    names = sorted(n for n in used - own if not n.startswith("."))
    text = "/* made by port/wasm/host_ps3/build.py: gates() */\n"
    text += "".join('\t.section ".opd","aw"\n\t.align 3\n\t.globl __wrap_%s\n__wrap_%s:\n\t.quad .L%d, .TOC.@tocbase, 0\n'
                    '\t.section ".text"\n.L%d:\tb __real_%s\n' % (n, n, i, i, n) for i, n in enumerate(names))
    src = os.path.join(objd, "gates.S")
    if not os.path.exists(src) or open(src).read() != text:
        with open(src, "w") as f:
            f.write(text)
    o = os.path.join(objd, "gates.o")
    gen.compile_units([PPU + "gcc"], [(src, o, ["-mcpu=cell"], [])], [], 1)
    return o, ["-Wl,--wrap=" + n for n in names]


def linear_colour(obj):
    """A fragment program with the perspective correction off for what reads TEXCOORD1 (gx.vcg)
    and on for the rest. cgcomp has a rule of its own for that bit, which is wrong for both."""
    obj = bytearray(obj)
    count, = struct.unpack_from(">H", obj, 10)
    at, = struct.unpack_from(">I", obj, 20)
    i = 0
    while i < count:
        w = [(x & 0xFFFF) << 16 | x >> 16 for x in struct.unpack_from(">4I", obj, at + 16 * i)]   # halfwords lie swapped
        kinds = [x & 3 for x in w[1:]]
        if 1 in kinds:
            w[3] = w[3] & 0x7FFFFFFF | (0x80000000 if w[0] >> 13 & 15 == 5 else 0)
        struct.pack_into(">4I", obj, at + 16 * i, *[(x & 0xFFFF) << 16 | x >> 16 for x in w])
        i += 2 if 2 in kinds else 1                       # a constant sits behind the instruction
    return bytes(obj)


def shaders(objd):
    """rsx_shaders.h: gx.vcg, and gx.fcg once for every way to draw (rsx_gx.c, Prog). cgcomp needs
    NVIDIA's libCg.so: $CGLIB (a folder), or the one that comes with Steam's runtime."""
    out = os.path.join(objd, "rsx_shaders.h")
    src = [os.path.join(HERE, f) for f in ("gx.vcg", "gx.fcg", "comp.fcg")]
    if os.path.exists(out) and all(os.path.getmtime(out) > os.path.getmtime(f) for f in src + [__file__]):
        return
    lib = os.environ.get("CGLIB")
    if not lib:
        found = sorted(glob.glob(os.path.expanduser("~/.local/share/Steam/steamapps/common/SteamLinuxRuntime*/*/files/lib/x86_64-linux-gnu/libCg.so")))
        if not found:
            sys.exit("build.py: the shader compiler needs libCg.so (NVIDIA Cg toolkit); set CGLIB to its folder")
        lib = os.path.dirname(found[-1])
    env = dict(os.environ, LD_LIBRARY_PATH=lib)

    def make(kind, text, name):
        a, b = os.path.join(objd, "shader.cg"), os.path.join(objd, "shader.o")
        open(a, "w").write(text)
        if os.path.exists(b):
            os.remove(b)
        p = subprocess.run([TOOL + "cgcomp", kind, "-Wcg,-nofastprecision", a, b], env=env, capture_output=True, text=True)
        if not os.path.exists(b) or not os.path.getsize(b):
            sys.exit("build.py: %s does not compile:\n%s%s" % (name, p.stdout, p.stderr))
        data = open(b, "rb").read()
        if kind == "-f":
            data = linear_colour(data)
        return "static const unsigned char %s[] __attribute__((aligned(16))) = {%s};\n" % (name, ",".join(map(str, data)))

    text = "/* made by build.py: shaders() */\n" + make("-v", open(src[0]).read(), "gx_vpo")
    fcg = open(src[1]).read()
    rows = []
    for p in range(4):
        for t, (toon, smooth) in enumerate(((0, 0), (1, 0), (1, 1), (2, 0), (2, 1))):
            for f in range(2):
                name = "gx_fpo_%d%d%d" % (p, t, f)
                text += make("-f", "#define PASS %d\n#define TOON %d\n#define SMOOTH %d\n#define FOG %d\n" % (p, toon, smooth, f) + fcg, name)
                rows.append(name)
    text += "static const unsigned char *const gx_fpo[4][5][2] = {%s};\n" % ", ".join(rows)
    comp = open(src[2]).read()
    crows = []
    for m in range(3):
        name = "gx_cfpo_%d" % m
        text += make("-f", "#define MODE %d\n" % m + comp, name)
        crows.append(name)
    text += "static const unsigned char *const gx_cfpo[3] = {%s};\n" % ", ".join(crows)
    open(out, "w").write(text)


def stage(game):
    """game/: the files of the installed game, except the program."""
    root = os.path.join(gen.REPO, "build-wasm", "root")
    usr = os.path.join(game, "USRDIR")
    os.makedirs(usr, exist_ok=True)
    copied = 0
    for top in sorted(os.listdir(root)):
        if top in NOT_SHIPPED:
            continue
        src = os.path.join(root, top)
        if os.path.isfile(src):
            files = [(src, os.path.join(usr, top))]
        else:
            files = [(os.path.join(d, f), os.path.join(usr, top, os.path.relpath(os.path.join(d, f), src)))
                     for d, _, fs in os.walk(src, followlinks=True) for f in fs]
        for a, b in files:
            if os.path.exists(b) and os.path.getsize(a) == os.path.getsize(b) and os.path.getmtime(a) <= os.path.getmtime(b):
                continue
            os.makedirs(os.path.dirname(b), exist_ok=True)
            shutil.copyfile(a, b)
            copied += 1
    for d in EMPTY_DIRS:
        os.makedirs(os.path.join(usr, d), exist_ok=True)
    settings = os.path.join(usr, "settings.json")
    if not os.path.exists(settings):
        shutil.copyfile(os.path.join(HERE, "settings.json"), settings)
    shutil.copyfile(os.path.join(HERE, "ICON0.PNG"), os.path.join(game, "ICON0.PNG"))
    gen.run([TOOL + "sfo", "--title", TITLE, "--appid", TITLE_ID, "-f", os.path.join(PS3DEV, "bin", "sfo.xml"),
             os.path.join(game, "PARAM.SFO")])
    print("game folder: %d files copied" % copied, flush=True)


def package(out, elf):
    """sm64ds.pkg: the game folder with the program signed the way an installed one is."""
    tmp = os.path.join(out, "pkg")
    shutil.rmtree(tmp, ignore_errors=True)
    keep = ("sm64ds.log", "sm64ds.log.old", "options.txt", "shots")
    shutil.copytree(os.path.join(out, "game"), tmp, copy_function=os.link,
                    ignore=lambda d, names: [n for n in names if n in keep or
                                             os.path.basename(d) in EMPTY_DIRS])
    usr = os.path.join(tmp, "USRDIR")
    for f in ("EBOOT.BIN", "settings.json"):
        os.remove(os.path.join(usr, f))
    shutil.copyfile(os.path.join(HERE, "settings.json"), os.path.join(usr, "settings.json"))
    gen.run([TOOL + "make_self_npdrm", elf, os.path.join(usr, "EBOOT.BIN"), CONTENT_ID])
    pkg = os.path.join(out, "sm64ds.pkg")
    gen.run([TOOL + "pkg", "--contentid", CONTENT_ID, tmp + "/", pkg])
    shutil.rmtree(tmp)
    print("built %s (%.1f MB)" % (pkg, os.path.getsize(pkg) / 1e6))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--wasm", default=os.path.join(gen.REPO, "build-wasm-ps3", "walk_window"))
    ap.add_argument("--out", default=os.path.join(gen.REPO, "build-wasm", "ps3"))
    ap.add_argument("-j", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--pkg", action="store_true")
    ap.add_argument("--checked", action="store_true")
    a = ap.parse_args()
    if not os.path.exists(PPU + "gcc"):
        sys.exit("build.py: no PS3 compiler at %sgcc; set PS3DEV" % PPU)
    w2c = os.path.join(a.out, "w2c")
    objd = os.path.join(a.out, "obj")
    os.makedirs(objd, exist_ok=True)
    kind = os.path.join(w2c, ".checked")
    if os.path.exists(kind) != a.checked:    # the other kind is there: make it again
        shutil.rmtree(w2c, ignore_errors=True)
    gen.generate(a.wasm, w2c, None if a.checked else fast)
    if a.checked:
        open(kind, "w").close()

    shaders(objd)
    inc = ["-I" + w2c, "-I" + objd, "-I" + os.path.join(gen.WABT, "include"), "-I" + gen.RT, "-I" + COMMON, "-I" + HERE,
           "-I" + os.path.join(HERE, "include"), "-I" + os.path.join(gen.REPO, "port", "third_party", "stb"),
           "-I" + os.path.join(PS3DEV, "ppu", "include")]
    common = CPU + WASM_RT + ["-DHOST_PS3=1", '-DPS3_HOME="/dev_hdd0/game/%s/USRDIR"' % TITLE_ID] + inc
    # nothing unwinds through it, and the tables for that would take 2.6 MB of the console's memory
    gen_flags = ["-O2", "-w", "-ffunction-sections", "-fno-asynchronous-unwind-tables"] + common
    # in the order they are written, and so all of it after the module's (gates())
    host_order = ["-fno-reorder-functions"]
    rt_flags = ["-O2", "-g", "-w", "-DWASM_RT_TRAP_HANDLER=host_trap"] + host_order + common
    host_flags = ["-O2", "-g", "-Wall", "-Wno-unused-parameter", "-Wno-deprecated"] + host_order + common
    host_h = [os.path.join(COMMON, f) for f in ("host.h", "hostmem.h", "testaid.h")] + [os.path.join(HERE, "ps3.h"), os.path.join(objd, "rsx_shaders.h")]

    def obj(src):
        return os.path.join(objd, os.path.splitext(os.path.basename(src))[0] + ".o")

    units = [(src, obj(src), gen_flags, []) for src in gen.parts(w2c)]
    units += [(os.path.join(gen.RT, "wasm-rt-impl.c"), obj("wasm-rt-impl.c"), rt_flags, [])]
    units += [(src, obj(src), host_flags, host_h) for src in
              [os.path.join(HERE, f) for f in ("main.c", "mem.c", "port_ps3.c", "rsx_gx.c", "fiber.S")] +
              [os.path.join(COMMON, f) for f in ("wasi.c", "reports.c", "testaid.c")]]
    gen.compile_units([PPU + "gcc"], units, gen.generated_headers(w2c) + [os.path.join(HERE, "w2c_ps3.h")], a.j)

    gate, wraps = gates(objd, [obj(src) for src in gen.parts(w2c)])
    elf = os.path.join(objd, "sm64ds.elf")   # with all names: port/wasm/debug/ps3_names.py. It does not start.
    gen.run([PPU + "gcc", "-mcpu=cell", "-mhard-float", "-o", elf, gate] + [u[1] for u in units] + wraps +
            ["-Wl,--gc-sections", "-Wl,-Map," + elf + ".map", "-L" + os.path.join(PS3DEV, "ppu", "lib")] + LIBS)
    print(gen.run([PPU + "size", elf]).stdout, end="")
    ready = os.path.join(objd, "sm64ds.ready.elf")   # no symbols, imports the way the console wants them
    gen.run([PPU + "strip", elf, "-o", ready])
    gen.run([TOOL + "sprxlinker", ready])
    game = os.path.join(a.out, "game")
    stage(game)
    gen.run([TOOL + "make_self", ready, os.path.join(game, "USRDIR", "EBOOT.BIN")])
    print("built " + os.path.join(game, "USRDIR", "EBOOT.BIN"))
    if a.pkg:
        package(a.out, ready)


if __name__ == "__main__":
    main()
