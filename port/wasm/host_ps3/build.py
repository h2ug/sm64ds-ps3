#!/usr/bin/env python3
"""port/wasm/host_ps3/build.py -- wasm module -> C (wasm2c) -> PS3 program, and its package.

usage: build.py [--wasm PATH] [--out DIR] [-j N] [--pkg] [--checked]
  --wasm  the linked module (default: build-wasm-ps3/walk_window, from PORT_WASM_PS3=1 port/wasm/build.sh)
  --out   where everything goes (default: build-wasm/ps3)
  --pkg   also make the packages in OUT/packages, to install on the console or in RPCS3 (PACKAGES below:
          the game, and the speed tests, each a game of its own), and the same in the other package
          format in OUT/packages/debug, for a console whose installer refuses the first
  --checked  compare every memory access and function pointer, as the Linux build does. Slow.

OUT/game/ is laid out like the installed game: boot OUT/game/USRDIR/EBOOT.BIN in RPCS3, or
put the folder into a console's /dev_hdd0/game/ under the name TITLE_ID.

PRIVATE: the program embeds data from the player's ROM and game/ holds the assets extracted
from it. Both stay in the gitignored build directory and are never published or passed on.

Needs the PSL1GHT SDK: $PS3DEV, or ~/ps3dev. What is changed in the generated C:
host_common/w2cgen.py."""
import argparse
import getpass
import glob
import json
import os
import re
import shutil
import socket
import struct
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
COMMON = os.path.join(HERE, "..", "host_common")
sys.path.insert(0, COMMON)
import mkpack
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
LIBS = ["-lgcm_sys", "-lrsx", "-lsysutil", "-lio", "-laudio", "-lsysfs", "-lsysmodule", "-lrt", "-llv2", "-lm"]

# What --pkg makes, each a game of its own on the console. The speed tests (speedtest.c) play by themselves,
# the same way every time: the title, the file select, a jump into the first level, where the camera turns
# round and round; there the old way of getting the picture to the screen and 60 a second follow. At the
# end they show a page of numbers to photograph, and put it with the log on a USB stick. The new way comes
# before and after the old one, so that what changes in the level over time does not decide the comparison.
# Picture numbers are the test aid's (testaid.c); FRAME_RATE_SCRIPT counts the game's own steps, of which the
# menus have few: the switch to 60 comes between the last part at 30 and the one at 60 (checked in a run's
# log: "[fl-script] f2890" falls between "[speed] part 4 ... ends" and "part 5 ... begins").
SPEED_RUN = ["SM64_HOST_SCRIPT=120:pad=A 760:pad=A 940:pad=A 1400-6600:pad=RB", "SM64DS_LIVE_WARP=1@1200",
             "SM64DS_FRAME_RATE_SCRIPT=1:30,2890:60", "SM64_HOST_FRAMES=6600",
             "SM64_HOST_SETTINGS_FROM=speedtest.json", "SM64_HOST_FRESH=1"]
SPEED_PARTS = ("Menus,60,200,1150;Level,30,1500,2300;Level old way,30,2300,3100,old;Level again,30,3100,3900;"
               "Level 60,60,4100,6500")
# The measuring run (2026-12-12): plays by itself like the speed tests, through the places that were slowest on the real
# console: the title and file select, the whole opening, the castle grounds after it and Bob-omb Battlefield, with a
# "[tpsect]" line every 60 steps that says where a step's time goes (tests/perf_trace.inc). No page at the end: it goes back
# to the home menu and the log is fetched over FTP (port/wasm/debug/ps3_console.sh). LIVE_WARP counts the game's own
# steps (the opening ends at about step 2400); the script counts pictures (level step 0 is about picture 1050). The A
# presses from 4050 take the star select, wherever it lands; later ones only make Yoshi jump.
MEASURE_RUN = ["SM64_HOST_SCRIPT=120:pad=A 760:pad=A 940:pad=A " +
               " ".join("%d:pad=A" % p for p in range(4050, 5000, 30)) +
               " 5000-5600:stick=0,1 5600-5900:stick=1,0.3 5900-6500:stick=0,1 6500-7100:pad=RB",
               "SM64DS_LIVE_WARP=6@3000", "SM64_HOST_FRAMES=7200",
               "SM64_HOST_SETTINGS_FROM=speedtest.json", "SM64_HOST_FRESH=1", "SM64DS_TP_SECT=60", "SM64DS_AUDIO_STATS=1",
               "SM64DS_COMPA_ZONES=1", "SM64DS_SUB_ZONES=1"]

# The measuring run at 60: the menus and the opening take more pictures there (Bob-omb Battlefield comes up at about picture
# 7150, measured 2026-12-20), so it runs longer and walks about in that level too.
MEASURE60_RUN = [o if not o.startswith(("SM64_HOST_SCRIPT=", "SM64_HOST_FRAMES=")) else
                 (o + "".join(" %d:pad=A" % f for f in range(7150, 7450, 30)) + " 7500-8400:stick=0,1 8400-8800:stick=1,0.3 8800-9800:stick=0,1" if o.startswith("SM64_HOST_SCRIPT=")
                  else "SM64_HOST_FRAMES=10000") for o in MEASURE_RUN]

def play60_run():
    """The measuring run that plays (2026-12-21): the menus, the opening, Bob-omb Battlefield, Cool Cool Mountain and the castle
    grounds, walking, jumping and turning the camera. The presses and sticks count the game's own steps in the courses, so every
    build plays the same run, however many pictures it manages; the menus go by picture, one a step there. The sticks also reach
    the menus, whose steps count from 0 too and end at about 1050: none before 1100. The presses at 90..190 are for the course
    select, which counts its own steps from 0. The walk ends at step 3430 (SM64_HOST_FRAMES is where that falls at a full 60)."""
    presses, stick, camera = [], [], []

    def press(first, end, every, hold=3):
        presses.extend("%d-%d:A" % (f, f + hold) for f in range(first, end, every))

    def walk(step, legs):
        for steps, x, y, turn in legs:
            if x or y:
                stick.append("%d-%d:%d:%d" % (step, step + steps - 1, x, y))
            if turn:
                camera.append("%d-%d:%d:0" % (step, step + steps - 1, turn))
            step += steps
        return step
    on, right, left, back, still = (0, 32767), (16000, 28000), (-16000, 28000), (0, -32767), (0, 0)
    tour = [(60, *on, 0), (90, *still, 24000), (70, *on, 0), (60, *right, 0), (90, *right, 24000), (60, *on, 0), (60, *left, -20000),
            (90, *still, -24000), (70, *on, 0), (60, *left, 0), (90, *right, 24000), (80, *back, 0), (60, *still, 24000), (60, *on, 0)]
    press(90, 200, 20)
    press(700, 1060, 24)
    second = walk(1100, tour) + 10
    press(1130, second - 10, 130, 8)
    press(second + 60, second + 300, 24)
    end = walk(second + 320, tour)
    press(second + 350, end, 130, 8)
    assert len(presses) <= 64         # all hal/input_probe.cpp takes
    return ["SM64_HOST_SCRIPT=120:pad=A 760:pad=A 940:pad=A", "SM64DS_LIVE_WARP=6@640,10@%d" % second,
            "SM64DS_PROBE_INPUT=" + ",".join(presses), "SM64DS_STICK_SCRIPT=" + ",".join(stick), "SM64DS_RSTICK_SCRIPT=" + ",".join(camera),
            "SM64_HOST_FRAMES=8600", "SM64_HOST_SETTINGS_FROM=speedtest.json", "SM64_HOST_FRESH=1", "SM64DS_TP_SECT=60",
            "SM64DS_AUDIO_STATS=1", "SM64DS_COMPA_ZONES=1", "SM64DS_SUB_ZONES=1", "SM64DS_INTERP_TRACE=1", "SM64DS_SLOT_TRACE=1"]


TOUR = (7, 8, 2, 12, 13, 14, 16, 18, 19, 21, 22, 24, 27, 28, 35)


def tour60_run():
    """Through 15 more courses at 60 (2026-12-22), about 9 seconds in each: does every one keep its pictures, and does nothing
    stop. Whomp's Fortress, Jolly Roger Bay, the castle, Big Boo's Haunt, Hazy Maze Cave, Lethal Lava Land, Shifting Sand Land,
    Dire Dire Docks, Snowman's Land, Wet-Dry World, Tall Tall Mountain, Tiny-Huge Island, Tick Tock Clock, Rainbow Ride, Bowser
    in the Dark World. Counted like play60_run: the first warp leaves the castle grounds at step 640, a course has 270 steps."""
    presses = ["%d-%d:A" % (f, f + 3) for f in list(range(90, 200, 20)) + list(range(700, 1060, 24))]
    warps, stick, camera = [], [], []
    for i, level in enumerate(TOUR):
        at = 640 + 270 * i
        warps.append("%d@%d" % (level, at))
        if at < 1060:
            continue                  # the sticks would reach the menus, whose steps count from 0 too
        stick += ["%d-%d:0:32767" % (at + 40, at + 129), "%d-%d:16000:28000" % (at + 130, at + 199), "%d-%d:0:32767" % (at + 200, at + 259)]
        camera += ["%d-%d:24000:0" % (at + 90, at + 199)]
        presses += ["%d-%d:A" % (at + n, at + n + 8) for n in (100, 215)]
    assert len(presses) <= 64         # all hal/input_probe.cpp takes
    off = ("SM64DS_LIVE_WARP=", "SM64DS_PROBE_INPUT=", "SM64DS_STICK_SCRIPT=", "SM64DS_RSTICK_SCRIPT=", "SM64_HOST_FRAMES=")
    return [o for o in play60_run() if not o.startswith(off)] + [
        "SM64DS_LIVE_WARP=" + ",".join(warps), "SM64DS_PROBE_INPUT=" + ",".join(presses), "SM64DS_STICK_SCRIPT=" + ",".join(stick),
        "SM64DS_RSTICK_SCRIPT=" + ",".join(camera), "SM64_HOST_FRAMES=12600", "SM64_HOST_SWAPS=1"]


def play60_with(frames, *more):
    """The same route for another purpose: how many pictures, and what else goes into options.txt."""
    off = ("SM64_HOST_FRAMES=", "SM64DS_SLOT_TRACE=", "SM64DS_INTERP_TRACE=")
    return [o for o in play60_run() if not o.startswith(off)] + ["SM64_HOST_FRAMES=%d" % frames] + list(more)


PACKAGES = [
    # file, title id, title on the console, settings over settings.json, lines of options.txt
    ("SM64DS-PS3", TITLE_ID, TITLE, {}, []),
    # the game at 60 pictures a second (a level's in-between pictures drawn by SmoothMotion), beside the player's own
    ("SM64DS-60fps", "SMDS00005", "SM64DS 60 fps (prueba)", {"FrameRate": 60, "SmoothMotion": 1, "ShowCoreMeter": True}, []),
    ("SM64DS-speedtest-1", "SMDS00002", "SM64DS speed test 1", {"RenderScale": 1, "SmoothMotion": 1},
     SPEED_RUN + ["SM64_HOST_SPEEDTEST=SM64DS speed test 1;" + SPEED_PARTS]),
    ("SM64DS-speedtest-2", "SMDS00003", "SM64DS speed test 2 (sharp)", {"RenderScale": 2, "SmoothMotion": 1},
     SPEED_RUN + ["SM64_HOST_SPEEDTEST=SM64DS speed test 2 (sharp);" + SPEED_PARTS]),
    ("SM64DS-measure", "SMDS00004", "SM64DS measuring run", {"ShowFps": False}, MEASURE_RUN),
    # the same at 60 pictures a second with SmoothMotion (2026-12-20: where a tick's extra 9 ms at 60 goes)
    ("SM64DS-measure60", "SMDS00004", "SM64DS measuring run 60", {"ShowFps": False, "FrameRate": 60, "SmoothMotion": 1}, MEASURE60_RUN),
    # the same with every picture the chip composes compared against the processor's rule (its timings mean nothing)
    ("SM64DS-check60", "SMDS00004", "SM64DS check run 60", {"ShowFps": False, "FrameRate": 60, "SmoothMotion": 1}, MEASURE60_RUN + ["SM64_HOST_CARD_VERIFY=1"]),
    # the measuring run at 60 with the geometry engine's time by kind of command, tick and replay apart (SM64DS_GX_ZONES)
    ("SM64DS-zones60", "SMDS00004", "SM64DS zones run 60", {"ShowFps": False, "FrameRate": 60, "SmoothMotion": 1}, MEASURE60_RUN + ["SM64DS_GX_ZONES=1", "SM64DS_INTERP_TRACE=1"]),
    # the measuring run that plays, at 60, the same steps every time (play60_run)
    ("SM64DS-play60", "SMDS00004", "SM64DS play run 60", {"ShowFps": False, "FrameRate": 60, "SmoothMotion": 1}, play60_run()),
    ("SM64DS-tour60", "SMDS00004", "SM64DS tour 60", {"ShowFps": False, "FrameRate": 60, "SmoothMotion": 1}, tour60_run()),
    # the same route with what the SPUs and the late copies make compared against the processor's (its timings mean nothing)
    ("SM64DS-checkplay60", "SMDS00004", "SM64DS check play 60", {"ShowFps": False, "FrameRate": 60, "SmoothMotion": 1},
     play60_with(5200, "SM64DS_SPU_VERIFY=1", "SM64DS_SPU_BLIT=2", "SM64DS_SNAP_LATE=2")),
    # and with each function timed (--profile, like SM64DS-profile): the main menu, the castle grounds, levels 6 and 10. An in-between
    # picture is drawn whenever the step has any time left, so the picture numbers stay two a step
    ("SM64DS-profile60", "SMDS00004", "SM64DS profile play 60", {"ShowFps": False, "FrameRate": 60, "SmoothMotion": 1},
     play60_with(7300, "SM64DS_FIT_RULE=0,0", "SM64DS_PS3_PROF=menu:620-820,castle:1400-2000,six:3600-4600,ten:6200-7200")),
    # the measuring run with every SPU result compared against the processor's (its timings mean nothing)
    ("SM64DS-check", "SMDS00004", "SM64DS check run", {"ShowFps": False}, MEASURE_RUN + ["SM64DS_SPU_VERIFY=1", "SM64DS_SPU_BLIT=2"]),
    # build it with --profile and its own --out: the title, then the file select, each function timed (prof.c)
    ("SM64DS-profile", "SMDS00004", "SM64DS profile run", {"ShowFps": False},
     ["SM64_HOST_SCRIPT=120:pad=A 760:pad=A", "SM64_HOST_FRAMES=1800", "SM64DS_PS3_PROF=title:450-750,file:950-1750",
      "SM64_HOST_SETTINGS_FROM=speedtest.json", "SM64_HOST_FRESH=1", "SM64DS_TP_SECT=60"]),
]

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


def number_functions(out, w2c):
    """--profile: gives every function of the module a number at the marks wasm2c leaves at its start and end
    (prof.c counts by the number), and writes the names to prof_names.txt for port/wasm/debug/prof_report.py."""
    names = []
    head = re.compile(r"^(?:static )?[\w ]+?\*? (w2c_\w+)\(.*\{$")
    for p in gen.parts(w2c):
        lines = open(p).read().split("\n")
        last = None
        for n, line in enumerate(lines):
            m = head.match(line)
            if m:
                last = m.group(1)
            elif line == "  FUNC_PROLOGUE;":
                lines[n] = "  FUNC_PROLOGUE; const unsigned prof_up = ps3_prof_in(%du);" % len(names)
                names.append(last)
            elif line == "  FUNC_EPILOGUE;":
                lines[n] = "  FUNC_EPILOGUE; ps3_prof_out(prof_up);"
        with open(p, "w") as f:
            f.write("unsigned ps3_prof_in(unsigned fn); void ps3_prof_out(unsigned up);\n" + "\n".join(lines))
    with open(os.path.join(out, "prof_names.txt"), "w") as f:
        f.write("\n".join(map(str, names)) + "\n")


def spu_program(objd):
    """The SPUs' program (spu/*.c) built with their own compiler and laid into an assembly file the PS3 program
    links as data (spu_kernels_elf, spu_pool.c). Made again only when a source is newer."""
    spu, tool = os.path.join(HERE, "spu"), os.path.join(PS3DEV, "spu", "bin", "spu-")
    srcs = [os.path.join(spu, f) for f in sorted(os.listdir(spu)) if f.endswith(".c") and f != "geo.c"]
    deps = [os.path.join(spu, f) for f in os.listdir(spu)]
    elf, out = os.path.join(objd, "spu_kernels.elf"), os.path.join(objd, "spu_kernels.s")
    if not os.path.exists(out) or os.path.getmtime(out) < max(map(os.path.getmtime, deps)):
        # the linker writes the file's name into it: without the folder. What debuggers want has this machine's folders in it too.
        flags = ["-O3", "-Wall", "-ffp-contract=off", "-ffunction-sections", "-I" + spu, "-I" + os.path.join(PS3DEV, "spu", "include"), "-Wl,--gc-sections"]
        gen.run([tool + "gcc", *flags, "-o", os.path.basename(elf), *srcs], cwd=objd)
        # geo.c does not fit beside the others: linked by itself for the arena, where spu_main.c fetches it; what it calls is theirs
        names = dict((w[2], int(w[0], 16)) for w in map(str.split, gen.run([tool + "nm", elf]).stdout.splitlines()) if len(w) == 3)
        size = int(re.search(r"#define ARENA_SIZE (\w+?)u?\n", open(os.path.join(spu, "kernel.h")).read()).group(1), 0)
        with open(os.path.join(objd, "spu_geo.ld"), "w") as f:
            f.write("SECTIONS { . = %#x; .code : { *(.text.geo_run) *(.text*) *(.rodata*) *(.data*) } .bss : { *(.bss*) *(COMMON) } }\n"
                    "ASSERT(. <= %#x, \"geo.c does not fit into the arena\")\n" % (names["arena"], names["arena"] + size))
        gen.run([tool + "gcc", *flags, "-nostdlib", "-fno-tree-loop-distribute-patterns", "-Wl,-e,geo_run,-R,spu_kernels.elf,-T,spu_geo.ld", "-o", "spu_geo.elf", os.path.join(spu, "geo.c"), "-lgcc"], cwd=objd)
        gen.run([tool + "objcopy", "-O", "binary", "-j", ".code", "spu_geo.elf", "spu_geo.bin"], cwd=objd)
        gen.run([tool + "strip", elf])
        # an SPU has 256 KB for the program, its tables and its stack; an overflow hangs it without a word
        used = int(gen.run([tool + "size", elf]).stdout.split("\n")[1].split()[3])
        if used > 256 * 1024 - 32 * 1024:
            raise SystemExit("spu_kernels.elf takes %d bytes of an SPU's 262144: less than 32 KB left for its stack" % used)
        with open(out, "w") as f:
            f.write(gen.run([TOOL + "bin2s", "-a", "128", elf, os.path.join(objd, "spu_geo.bin")]).stdout)
    return out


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


def colour_whole(obj):
    """Whether red, green and blue of what a fragment program puts out (register 0) come from the same instruction. cgcomp keeps
    the finished colour and what it still works out in the same registers without looking: until 2026-12-24 the alpha of a
    translucent pixel in fog was made in its red, and dust was light blue."""
    count, = struct.unpack_from(">H", obj, 10)
    at, = struct.unpack_from(">I", obj, 20)
    i, last = 0, {}
    while i < count:
        w = [(x & 0xFFFF) << 16 | x >> 16 for x in struct.unpack_from(">4I", obj, at + 16 * i)]
        if not w[0] >> 30 & 1 and not w[0] >> 1 & 127:          # it has a destination, and that is the whole register 0
            last.update((part, i) for part in range(3) if w[0] >> 9 + part & 1)
        i += 2 if 2 in [x & 3 for x in w[1:]] else 1
    return len(last) == 3 and len(set(last.values())) == 1


def shaders(objd):
    """rsx_shaders.h: gx.vcg, gx.fcg once for every way to draw (rsx_gx.c, Prog) and comp.fcg. cgcomp needs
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
            if not colour_whole(data):
                sys.exit("build.py: %s: the compiler wrote over a part of the finished colour" % name)
        return "static const unsigned char %s[] __attribute__((aligned(16))) = {%s};\n" % (name, ",".join(map(str, data)))

    text = "/* made by build.py: shaders() */\n" + make("-v", open(src[0]).read(), "gx_vpo")
    fcg = open(src[1]).read()
    rows = []
    for p in range(5):
        for t, (toon, smooth) in enumerate(((0, 0), (1, 0), (1, 1), (2, 0), (2, 1))):
            for f in range(2):
                name = "gx_fpo_%d%d%d" % (p, t, f)
                text += make("-f", "#define PASS %d\n#define TOON %d\n#define SMOOTH %d\n#define FOG %d\n" % (p, toon, smooth, f) + fcg, name)
                rows.append(name)
    text += "static const unsigned char *const gx_fpo[5][5][2] = {%s};\n" % ", ".join(rows)
    for h in range(3):
        text += make("-f", "#define HOW %d\n" % h + open(src[2]).read(), "gx_cfpo%d" % h)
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
    pack = os.path.join(usr, "files.pack")      # extracted/ in one file, which the game keeps in memory (host_common/pack.h)
    if not mkpack.fresh(root, pack):
        print("files.pack: %d files, %d bytes" % mkpack.make(root, pack), flush=True)
    for d in EMPTY_DIRS:
        os.makedirs(os.path.join(usr, d), exist_ok=True)
    settings = os.path.join(usr, "settings.json")
    if not os.path.exists(settings):
        shutil.copyfile(os.path.join(HERE, "settings.json"), settings)
    shutil.copyfile(os.path.join(HERE, "ICON0.PNG"), os.path.join(game, "ICON0.PNG"))
    gen.run([TOOL + "sfo", "--title", TITLE, "--appid", TITLE_ID, "-f", os.path.join(PS3DEV, "bin", "sfo.xml"),
             os.path.join(game, "PARAM.SFO")])
    print("game folder: %d files copied" % copied, flush=True)


# PSL1GHT's pkg tool (tools/sfo_pkg/pkg.c, version 0.6) takes at most 1024 files, and keeps two lists of
# 1024 names on the stack for every folder it walks into: with the game's 2500 files it overflowed and
# crashed. A copy built from its source with room for more, in OUT/tools; the source is $PSL1GHT_SRC or
# the checkout in ~/ps3dev-src/psl1ght-ref. Only how it gathers the files changes, not what it writes.
PKG_EDITS = [
    ("#define MAX_FILES 1024", "#define MAX_FILES 32768"),
    ("    char files_list[MAX_FILES][512];\n    char dirs_list[MAX_FILES][512];\n",
     "    char (*files_list)[512] = malloc((size_t)MAX_FILES * 512);\n"
     "    char (*dirs_list)[512] = malloc((size_t)MAX_FILES * 512);\n"
     "    if (!files_list || !dirs_list) { fprintf(stderr, \"pkg: no memory\\n\"); exit(1); }\n"),
    ("        if (S_ISDIR(st.st_mode))\n            snprintf(dirs_list[ndirs++], 512",
     "        if (ndirs >= MAX_FILES || nfiles >= MAX_FILES) { fprintf(stderr, \"pkg: too many files\\n\"); exit(1); }\n"
     "        if (S_ISDIR(st.st_mode))\n            snprintf(dirs_list[ndirs++], 512"),
    ("        collect_dir(dirs_list[i], original);\n    }\n}\n",
     "        collect_dir(dirs_list[i], original);\n    }\n    free(files_list);\n    free(dirs_list);\n}\n"),
    ("    get_files(folder, folder);\n\n    int item_count = g_file_count;",
     "    get_files(folder, folder);\n    if (g_file_count >= MAX_FILES) { fprintf(stderr, \"pkg: too many files\\n\"); exit(1); }\n\n"
     "    int item_count = g_file_count;"),
]


def pkg_tool(out):
    tool = os.path.join(out, "tools", "pkg")
    src = os.path.join(os.environ.get("PSL1GHT_SRC") or os.path.expanduser("~/ps3dev-src/psl1ght-ref"), "tools", "sfo_pkg")
    if not os.path.exists(os.path.join(src, "pkg.c")):
        sys.exit("build.py: the pkg tool's source is not in %s (set PSL1GHT_SRC to a PSL1GHT checkout)" % src)
    with open(os.path.join(src, "pkg.c")) as f:
        text = f.read()
    for old, new in PKG_EDITS:
        if text.count(old) != 1:
            sys.exit("build.py: %s is not the pkg.c this was made for: %r" % (src, old[:50]))
        text = text.replace(old, new)
    os.makedirs(os.path.dirname(tool), exist_ok=True)
    fixed = tool + ".c"
    if os.path.exists(tool) and os.path.exists(fixed) and open(fixed).read() == text:
        return tool
    with open(fixed, "w") as f:
        f.write(text)
    gen.run(["gcc", "-O2", "-o", tool, fixed, os.path.join(src, "sha1.c"), "-I" + src])
    return tool


def package(out, elf, name, title_id, title, settings, options):
    """OUT/packages/NAME.pkg and OUT/packages/debug/NAME.pkg: the game folder under its own title, with the
    program signed the way an installed one is. The second is the same before package_finalize, which is
    the format some installers want instead."""
    tmp = os.path.join(out, "pkg")
    shutil.rmtree(tmp, ignore_errors=True)
    keep = ("sm64ds.log", "sm64ds.log.old", "options.txt", "shots", "EBOOT.BIN", "PARAM.SFO", "settings.json")
    shutil.copytree(os.path.join(out, "game"), tmp, copy_function=os.link,
                    ignore=lambda d, names: [n for n in names if n in keep or
                                             os.path.basename(d) in EMPTY_DIRS])
    usr = os.path.join(tmp, "USRDIR")
    with open(os.path.join(HERE, "settings.json")) as f:
        s = json.load(f)
    s.update(settings)
    text = json.dumps(s, indent=2) + "\n"
    with open(os.path.join(usr, "settings.json"), "w") as f:
        f.write(text)
    if options:
        with open(os.path.join(usr, "speedtest.json"), "w") as f:
            f.write(text)
        with open(os.path.join(usr, "options.txt"), "w") as f:
            f.write("# %s: plays by itself (port/wasm/host_ps3/build.py, PACKAGES)\n" % title +
                    "\n".join(options) + "\n")
    # the folder the program falls back to when it is not told where it was started from (main.c): its own
    home = ("/dev_hdd0/game/%s/USRDIR" % TITLE_ID).encode()
    with open(elf, "rb") as f:
        data = f.read()
    if data.count(home) != 1:
        sys.exit("build.py: %s is in the program %d times, not once" % (home.decode(), data.count(home)))
    mine = os.path.join(out, "pkg.elf")
    with open(mine, "wb") as f:
        f.write(data.replace(home, ("/dev_hdd0/game/%s/USRDIR" % title_id).encode()))
    content = "UP0001-%s_00-0000000000000000" % title_id
    gen.run([TOOL + "make_self_npdrm", mine, os.path.join(usr, "EBOOT.BIN"), content])
    gen.run([TOOL + "sfo", "--title", title, "--appid", title_id, "-f", os.path.join(PS3DEV, "bin", "sfo.xml"),
             os.path.join(tmp, "PARAM.SFO")])
    pkgs = os.path.join(out, "packages")
    os.makedirs(os.path.join(pkgs, "debug"), exist_ok=True)
    plain = os.path.join(pkgs, "debug", name + ".pkg")
    gen.run([pkg_tool(out), "--contentid", content, tmp + "/", plain])
    final = os.path.join(pkgs, name + ".pkg")
    shutil.copyfile(plain, final)
    gen.run([TOOL + "package_finalize", final])
    shutil.rmtree(tmp)
    os.remove(mine)
    print("built %s (%.1f MB): %s, %s" % (final, os.path.getsize(final) / 1e6, title_id, title))


# ---- the package for everybody (--public)
# its own title ID: beside the private one on a console, never over it (nor over its save)
PUBLIC_NAME, PUBLIC_TITLE, PUBLIC_ID = "SM64DS-PS3-1.1", "SM64DS PS3", "SMDS64000"
RECIPE = "romdata.recipe.tsv"       # from build/assets


def public_stage(game):
    """game/: what a package for everybody holds besides the program. Only what is named here goes in; the player's console makes
    the rest out of their own cartridge (first.c)."""
    shutil.rmtree(game, ignore_errors=True)
    usr = os.path.join(game, "USRDIR")
    for d in EMPTY_DIRS:
        os.makedirs(os.path.join(usr, d))
    mkpack.public_recipe(os.path.join(gen.REPO, "build", "assets", RECIPE), os.path.join(usr, RECIPE))
    shutil.copyfile(os.path.join(HERE, "LICENCIAS.txt"), os.path.join(usr, "LICENCIAS.txt"))
    shutil.copyfile(os.path.join(HERE, "ICON0.PNG"), os.path.join(game, "ICON0.PNG"))
    gen.run([TOOL + "sfo", "--title", PUBLIC_TITLE, "--appid", PUBLIC_ID, "-f", os.path.join(PS3DEV, "bin", "sfo.xml"), os.path.join(game, "PARAM.SFO")])


def public_check(rom, wasm, elf, game):
    """It does not get to be a package with a piece of the cartridge in it, or with anything that says whose machine this is."""
    with open(os.path.join(game, "USRDIR", RECIPE)) as f:
        want = f.readline().split()[3]
    files = [os.path.join(d, f) for d, _, fs in os.walk(game) for f in fs]
    texts = {p: open(p, "rb").read() for p in files + [elf]}
    if want.encode() not in texts[elf]:
        sys.exit("build.py: the recipe in build/assets is not this program's (it was not built with PORT_WASM_PUBLIC=1, or another build came after it)")
    mine = {os.path.expanduser("~"), getpass.getuser(), socket.gethostname(), "192.168."}
    bad = ["%s: %r at 0x%x" % (p, m, t.lower().find(m.lower().encode())) for p, t in texts.items() for m in sorted(mine) if m.lower().encode() in t.lower()]
    if bad:
        sys.exit("build.py: names of this machine:\n  " + "\n  ".join(bad))
    debug = os.path.join(HERE, "..", "debug")
    r = subprocess.run([sys.executable, os.path.join(debug, "romscan.py"), "--known", os.path.join(debug, "romscan_known.tsv"), rom, wasm, elf] + files,
                       capture_output=True, text=True)
    print(r.stderr, end="", flush=True)
    if r.returncode:
        sys.exit("build.py: pieces of the cartridge (length, file, where, part of the cartridge, where):\n" + "".join(l + "\n" for l in r.stdout.splitlines()[:40]))


def public_package(out, elf):
    """OUT/packages/PUBLIC_NAME.pkg"""
    tmp = os.path.join(out, "pkg")
    shutil.rmtree(tmp, ignore_errors=True)
    shutil.copytree(os.path.join(out, "game"), tmp, ignore=lambda d, names: [n for n in names if n == "EBOOT.BIN"])
    content = "UP0001-%s_00-0000000000000000" % PUBLIC_ID
    gen.run([TOOL + "make_self_npdrm", elf, os.path.join(tmp, "USRDIR", "EBOOT.BIN"), content])
    final = os.path.join(out, "packages", PUBLIC_NAME + ".pkg")
    os.makedirs(os.path.dirname(final), exist_ok=True)
    gen.run([pkg_tool(out), "--contentid", content, tmp + "/", final])
    gen.run([TOOL + "package_finalize", final])
    shutil.rmtree(tmp)
    print("built %s (%.1f MB): %s, %s" % (final, os.path.getsize(final) / 1e6, PUBLIC_ID, PUBLIC_TITLE))


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--wasm")
    ap.add_argument("--out")
    ap.add_argument("--public", metavar="ROM", help="the program for everybody, from build-wasm-ps3-public into build-wasm/ps3-public; "
                    "ROM: a dump of the cartridge, to check that nothing of it is in there")
    ap.add_argument("-j", type=int, default=os.cpu_count() or 4)
    ap.add_argument("--pkg", action="store_true")
    ap.add_argument("--only", action="append", default=[], help="with --pkg: only this package (its file name); repeatable")
    ap.add_argument("--checked", action="store_true")
    ap.add_argument("--profile", action="store_true", help="time every function of the module (prof.c); use its own --out")
    a = ap.parse_args()
    a.wasm = a.wasm or os.path.join(gen.REPO, "build-wasm-ps3-public" if a.public else "build-wasm-ps3", "walk_window")
    a.out = a.out or os.path.join(gen.REPO, "build-wasm", "ps3-public" if a.public else "ps3")
    if not os.path.exists(PPU + "gcc"):
        sys.exit("build.py: no PS3 compiler at %sgcc; set PS3DEV" % PPU)
    w2c = os.path.join(a.out, "w2c")
    objd = os.path.join(a.out, "obj")
    os.makedirs(objd, exist_ok=True)
    kind = os.path.join(w2c, ".checked")
    if a.profile:                            # numbered below: always from fresh C
        shutil.rmtree(w2c, ignore_errors=True)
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
    gen_flags = [os.environ.get("PS3_GEN_OPT", "-O2"), "-w",   # PS3_GEN_OPT: an experiment with the module C's optimisation (2026-12-20: -Os for the 32 KB instruction cache)
                  "-ffunction-sections", "-fno-asynchronous-unwind-tables"] + common
    # in the order they are written, and so all of it after the module's (gates())
    host_order = ["-fno-reorder-functions"]
    rt_flags = ["-O2", "-g", "-w", "-DWASM_RT_TRAP_HANDLER=host_trap"] + host_order + common
    host_flags = ["-O2", "-g", "-Wall", "-Wno-unused-parameter", "-Wno-deprecated"] + host_order + common
    if a.public:
        # an assert names its source file: not with this machine's folders, so that every clone makes the same program. The last map that fits counts.
        near = ["-fmacro-prefix-map=%s/=" % d for d in dict.fromkeys(
            f(p) for p in (os.path.join(gen.TOOLS, ".."), gen.REPO) for f in (os.path.abspath, os.path.realpath))]
        gen_flags, rt_flags, host_flags = gen_flags + near, rt_flags + near, host_flags + near + [
            "-DPS3_PUBLIC=1", "-UPS3_HOME", '-DPS3_HOME="/dev_hdd0/game/%s/USRDIR"' % PUBLIC_ID]
    host_h = ([os.path.join(COMMON, f) for f in ("host.h", "hostmem.h", "pack.h", "cart.h", "testaid.h")] +
              [os.path.join(HERE, f) for f in ("ps3.h", "first.h", "first_pages.h", "first_font.h", "spu/job.h")] + [os.path.join(objd, "rsx_shaders.h")])

    def obj(src):
        return os.path.join(objd, os.path.splitext(os.path.basename(src))[0] + ".o")

    extra = []
    if a.profile:
        host_flags = host_flags + ["-DPS3_PROFILE=1"]
        extra = [os.path.join(HERE, "prof.c")]
        number_functions(a.out, w2c)
    units = [(src, obj(src), gen_flags, []) for src in gen.parts(w2c)]
    units += [(os.path.join(gen.RT, "wasm-rt-impl.c"), obj("wasm-rt-impl.c"), rt_flags, [])]
    units += [(src, obj(src), host_flags, host_h) for src in
              [os.path.join(HERE, f) for f in ("main.c", "mem.c", "port_ps3.c", "rsx_gx.c", "speedtest.c", "spu_pool.c", "meter.c", "first.c", "first_pages.c", "fiber.S")] + extra +
              [os.path.join(COMMON, f) for f in ("wasi.c", "pack.c", "cart.c", "reports.c", "testaid.c")]]
    units += [(os.path.join(HERE, "first_data.S"), obj("first_data.S"), host_flags + ["-Wa,-I," + HERE],
               [os.path.join(HERE, f) for f in ("first_font.png", "ICON0.PNG", "first_settings.json")])]
    units += [(spu_program(objd), obj("spu_kernels.s"), ["-mcpu=cell"], [])]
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
    if a.public:
        public_stage(game)
        public_check(a.public, a.wasm, ready, game)
    else:
        stage(game)
    gen.run([TOOL + "make_self", ready, os.path.join(game, "USRDIR", "EBOOT.BIN")])
    print("built " + os.path.join(game, "USRDIR", "EBOOT.BIN"))
    if a.pkg and a.public:
        public_package(a.out, ready)
    elif a.pkg:
        for p in PACKAGES:
            if not a.only or p[0] in a.only:
                package(a.out, ready, *p)


if __name__ == "__main__":
    main()
