#!/usr/bin/env python3
"""port/wasm/host_linux/build.py -- wasm module -> C (wasm2c) -> native Linux executable
with the SDL2 host.

usage: build.py [--wasm PATH] [--out DIR] [-j N] [-O LEVEL]
  --wasm  the linked module (default: build-wasm/walk_window)
  --out   where everything goes (default: build-wasm/linux); binary: OUT/sm64ds-linux

Everything written is under --out, inside the gitignored build directory: the C is
generated from a module that can embed data from the player's ROM, so none of it is
ever committed or shipped.

wasm2c's call_indirect type check is relaxed (see relax() and w2c_host_relaxed_call in
main.c): the port calls through mismatched function-pointer types the way x86 tolerated.
Division by zero answers as the cartridge does (arm_division()) instead of trapping.
"""
import argparse
import concurrent.futures
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
TOOLS = os.environ.get("PORT_TOOLS") or os.path.abspath(os.path.join(REPO, "..", "tools"))
WABT = os.path.join(TOOLS, "wabt")
RT = os.path.join(WABT, "share", "wabt", "wasm2c")
PARTS = 24

CHECK_OLD = """  if (!expected_type || !func_ref->func || !func_ref->func_type ||
      memcmp(expected_type, func_ref->func_type, sha256size) != 0) {
    // Type check failed. Raise Wasm trap.
    TRAP(CALL_INDIRECT);
    return false;
  }
  return true;"""
CHECK_NEW = """  if (!func_ref->func) {
    TRAP(CALL_INDIRECT);
    return false;
  }
  if (!expected_type || !func_ref->func_type ||
      memcmp(expected_type, func_ref->func_type, sha256size) != 0) {
    /* relaxed by port/wasm/host_linux/build.py: call through anyway */
    w2c_host_relaxed_call(index, expected_type, func_ref->func_type);
  }
  return true;"""
SLOWPATH = "W2C_COLD_FUNC static bool func_types_eq_slowpath("
HOOK = "void w2c_host_relaxed_call(uint32_t index, const void *expected, const void *actual);\n"


def relax(impl_h):
    s = open(impl_h).read()
    if CHECK_NEW in s:
        return
    if s.count(CHECK_OLD) != 1 or s.count(SLOWPATH) != 1:
        sys.exit("build.py: wasm2c's call_indirect check is not the expected text; update relax()")
    s = s.replace(CHECK_OLD, CHECK_NEW).replace(SLOWPATH, HOOK + SLOWPATH)
    open(impl_h, "w").write(s)


# The cartridge's division helper never faults: x / 0 is x, x % 0 is 0 and INT_MIN / -1 is
# INT_MIN (port/hal/div_fault.h, hal/cstd_div.c). Game code relies on it: 181 of the 321
# particle definitions divide by a zero emission interval. The Windows build repairs the
# CPU fault in game code; here the trap wasm2c generates is replaced with the same answers.
DIV_EDITS = [
    ("""#define DIV_S(ut, min, x, y)                                  \\
  ((UNLIKELY((y) == 0))                  ? TRAP(DIV_BY_ZERO)  \\
   : (UNLIKELY((x) == min && (y) == -1)) ? TRAP(INT_OVERFLOW) \\
""", """#define DIV_S(ut, min, x, y)                                  \\
  ((UNLIKELY((y) == 0))                  ? (w2c_host_div0(), (ut)(x)) \\
   : (UNLIKELY((x) == min && (y) == -1)) ? (ut)(x)            \\
"""),
    ("""  ((UNLIKELY((y) == 0))                  ? TRAP(DIV_BY_ZERO) \\
   : (UNLIKELY((x) == min && (y) == -1)) ? 0                 \\
""", """  ((UNLIKELY((y) == 0))                  ? (w2c_host_div0(), (ut)0) \\
   : (UNLIKELY((x) == min && (y) == -1)) ? 0                 \\
"""),
    ("""#define DIVREM_U(op, x, y) \\
  ((UNLIKELY((y) == 0)) ? TRAP(DIV_BY_ZERO) : ((x)op(y)))

#define DIV_U(x, y) DIVREM_U(/, x, y)
#define REM_U(x, y) DIVREM_U(%, x, y)
""", """#define DIV_U(x, y) ((UNLIKELY((y) == 0)) ? (w2c_host_div0(), (x)) : ((x) / (y)))
#define REM_U(x, y) ((UNLIKELY((y) == 0)) ? (w2c_host_div0(), (x) & 0) : ((x) % (y)))
"""),
]
DIV_HOOK = "void w2c_host_div0(void);   /* logs each place once */\n"


def arm_division(impl_h):
    s = open(impl_h).read()
    if DIV_HOOK in s:
        return
    for old, new in DIV_EDITS:
        if s.count(old) != 1:
            sys.exit("build.py: wasm2c's division macros are not the expected text; update arm_division()")
        s = s.replace(old, new)
    at = s.index("#define DIV_S(")
    open(impl_h, "w").write(s[:at] + DIV_HOOK + s[at:])


CALL_OLD = """#define CALL_INDIRECT(table, t, ft, x, ...) \\
  (CHECK_CALL_INDIRECT(table, ft, x),       \\
   DO_CALL_INDIRECT(table, t, x, __VA_ARGS__))"""
CALL_NEW = """#include "sm64-bias.h"
/* function pointers are biased (port/wasm/host_linux/build.py: bias_table) */
#define W2C_TABLE_INDEX(x) ((uint32_t)(x) - SM64_TABLE_BIAS)
#define CALL_INDIRECT(table, t, ft, x, ...)                \\
  (CHECK_CALL_INDIRECT(table, ft, W2C_TABLE_INDEX(x)),     \\
   DO_CALL_INDIRECT(table, t, W2C_TABLE_INDEX(x), __VA_ARGS__))"""
TABLE = "instance->w2c_0x5F_indirect_function_table"
ALLOC = re.compile(r"wasm_rt_allocate_funcref_table\(&" + re.escape(TABLE) + r", (\d+), (\d+)\);")
INIT = re.compile(r"funcref_table_init\(&" + re.escape(TABLE) + r", (\w+), (\d+), (\d+)u, 0, (\d+), instance\);")
INSTANCE_OF = re.compile(re.escape(TABLE) + r"\.data\[(var_\w+)\]\.module_instance")
KNOWN_USES = re.compile("|".join([
    r"CALL_INDIRECT\(" + re.escape(TABLE) + ",",
    r"wasm_rt_allocate_funcref_table\(&" + re.escape(TABLE) + ",",
    r"funcref_table_init\(&" + re.escape(TABLE) + ",",
    r"wasm_rt_free_funcref_table\(&" + re.escape(TABLE) + r"\)",
    r"return &" + re.escape(TABLE) + ";",
]))


def bias_table(w2c, parts):
    """The module is linked with --table-base=0x10000000 (wlink.py), so every function
    pointer value is a table index plus that. wasm2c would allocate a table that big;
    instead the table starts at slot 1 as usual and the index CALL_INDIRECT takes from a
    value loses the bias. The callee instance each call site reads
    (`table.data[x].module_instance`) becomes the caller's `instance`. Any other use of
    the table stops the build. Writes sm64-bias.h (SM64_TABLE_BIAS) for the code and the
    host."""
    impl = os.path.join(w2c, "sm64-impl.h")
    s = open(impl).read()
    if CALL_NEW not in s:
        if s.count(CALL_OLD) != 1:
            sys.exit("build.py: wasm2c's CALL_INDIRECT is not the expected text; update bias_table()")
        s = s.replace(CALL_OLD, CALL_NEW)
        open(impl, "w").write(s)
    found = False
    for i in range(parts):
        p = os.path.join(w2c, "sm64_%d.c" % i)
        c0 = c = open(p).read()
        # the caller's own state, not the one stored in the table: they are the same module, and a
        # worker thread (main.c run_parallel) has to stay on its own stack pointer
        c = INSTANCE_OF.sub("instance", c)
        m_init = INIT.search(c)
        if m_init:
            rows = re.search(r"elem_segment_expr_t " + m_init.group(1) + r"\[\] = \{\n(.*?)\n\};", c, re.S).group(1).split("\n")
            for r in rows:
                if not re.search(r"\)(wrap_)?w2c_sm64_\w+, \{NULL\}, 0\},$", r):
                    sys.exit("build.py: a table entry that is not one of the module's own functions (%s); update bias_table()" % r.strip())
            m_alloc = ALLOC.search(c)
            if not m_alloc:
                sys.exit("build.py: %s: table init without its allocation; update bias_table()" % p)
            linked, n = int(m_init.group(3)), int(m_init.group(4))
            if linked != 1:
                size = int(m_alloc.group(1)) - linked + 1
                c = c.replace(m_alloc.group(0), "wasm_rt_allocate_funcref_table(&%s, %d, %d);" % (TABLE, size, size))
                c = c.replace(m_init.group(0), "funcref_table_init(&%s, %s, %s, 1u, 0, %d, instance);"
                              % (TABLE, m_init.group(1), m_init.group(2), n))
                with open(os.path.join(w2c, "sm64-bias.h"), "w") as f:
                    f.write("/* written by port/wasm/host_linux/build.py: the module's function pointers are\n"
                            "   table slot + SM64_TABLE_BIAS (it was linked with --table-base=%d) */\n"
                            "#define SM64_TABLE_BIAS 0x%08xu\n" % (linked, linked - 1))
            found = True
        rest = KNOWN_USES.sub("", c)
        if TABLE.split("->")[1] in rest:
            k = rest.index(TABLE.split("->")[1])
            sys.exit("build.py: %s uses the function table in an unknown way (%r); update bias_table()"
                     % (p, rest[max(0, k - 60):k + 80]))
        if c != c0:
            open(p, "w").write(c)
    if not found or not os.path.exists(os.path.join(w2c, "sm64-bias.h")):
        sys.exit("build.py: no function table setup found in the wasm2c output")


def write_types(w2c, wasm):
    """sm64-types.h: the module's function types by name ("iii_i": three ints in, one out),
    in the order of wasm2c's w2c_sm64_tN, so the host can say what disagreed."""
    sys.path.insert(0, os.path.join(HERE, "..", "tools"))
    import wpost
    from wobj import sig_code
    with open(wasm, "rb") as f:
        types = [sig_code(t) for t in wpost.Module(f.read()).types]
    n = open(os.path.join(w2c, "sm64-impl.h")).read().count("FUNC_TYPE_DECL_EXTERN_T(w2c_sm64_t")
    if n != len(types):
        sys.exit("build.py: the module has %d function types, the wasm2c output %d" % (len(types), n))
    text = "/* written by port/wasm/host_linux/build.py (write_types) */\n#define SM64_FUNC_TYPES(X) \\\n"
    text += " \\\n".join('    X(%d, "%s")' % (i, t) for i, t in enumerate(types)) + "\n"
    path = os.path.join(w2c, "sm64-types.h")
    if not os.path.exists(path) or open(path).read() != text:
        with open(path, "w") as f:
            f.write(text)


def run(cmd):
    p = subprocess.run(cmd, capture_output=True, text=True)
    if p.returncode:
        sys.stderr.write(" ".join(cmd) + "\n" + p.stdout + p.stderr)
        raise SystemExit(1)
    return p


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--wasm", default=os.path.join(REPO, "build-wasm", "walk_window"))
    ap.add_argument("--out", default=os.path.join(REPO, "build-wasm", "linux"))
    ap.add_argument("-j", type=int, default=os.cpu_count() or 4)
    ap.add_argument("-O", dest="opt", default="2")
    a = ap.parse_args()
    w2c = os.path.join(a.out, "w2c")
    objd = os.path.join(a.out, "obj")
    os.makedirs(w2c, exist_ok=True)
    os.makedirs(objd, exist_ok=True)

    header = os.path.join(w2c, "sm64.h")
    if not os.path.exists(header) or os.path.getmtime(a.wasm) > os.path.getmtime(header):
        for f in os.listdir(w2c):
            os.remove(os.path.join(w2c, f))
        print("wasm2c %s (%d parts)" % (a.wasm, PARTS), flush=True)
        run([os.path.join(WABT, "bin", "wasm2c"), a.wasm, "-n", "sm64", "--num-outputs=%d" % PARTS,
             "-o", os.path.join(w2c, "sm64.c")])
    relax(os.path.join(w2c, "sm64-impl.h"))
    arm_division(os.path.join(w2c, "sm64-impl.h"))
    bias_table(w2c, PARTS)
    write_types(w2c, a.wasm)

    inc = ["-I" + w2c, "-I" + os.path.join(WABT, "include"), "-I" + RT, "-I" + HERE]
    sdl = subprocess.run(["pkg-config", "--cflags", "sdl2"], capture_output=True, text=True).stdout.split()
    sdl_libs = subprocess.run(["pkg-config", "--libs", "sdl2"], capture_output=True, text=True).stdout.split()
    gen_flags = ["-O" + a.opt, "-fno-strict-aliasing", "-w"]
    host_flags = ["-O2", "-g", "-Wall", "-Wno-unused-parameter"]
    units = []   # (source, object, flags)
    for i in range(PARTS):
        units.append((os.path.join(w2c, "sm64_%d.c" % i), os.path.join(objd, "sm64_%d.o" % i), gen_flags))
    for src in ("wasm-rt-impl.c", "wasm-rt-mem-impl.c"):
        units.append((os.path.join(RT, src), os.path.join(objd, src[:-2] + ".o"),
                      ["-O2", "-g", "-DWASM_RT_TRAP_HANDLER=host_trap"]))
    inc.append("-I" + os.path.join(REPO, "port", "third_party", "stb"))
    for src in ("main.c", "wasi.c", "port_sdl.c", "testaid.c"):
        units.append((os.path.join(HERE, src), os.path.join(objd, src[:-2] + ".o"), host_flags + sdl))
    deps_common = [header, os.path.join(w2c, "sm64-impl.h"), os.path.join(HERE, "host.h"),
                   os.path.join(HERE, "testaid.h"), __file__, os.path.join(w2c, "sm64-types.h")]

    def stale(src, obj):
        if not os.path.exists(obj):
            return True
        t = os.path.getmtime(obj)
        return any(os.path.getmtime(d) > t for d in [src] + deps_common if os.path.exists(d))

    todo = [(s, o, f) for s, o, f in units if stale(s, o)]
    # biggest first, so the long ones start early
    todo.sort(key=lambda u: -os.path.getsize(u[0]))
    print("compiling %d of %d units (-j%d)" % (len(todo), len(units), a.j), flush=True)

    def cc(u):
        src, obj, flags = u
        run(["gcc", "-std=gnu11", "-c", src, "-o", obj] + flags + inc)
        return os.path.basename(src)

    with concurrent.futures.ThreadPoolExecutor(max_workers=a.j) as ex:
        for done in ex.map(cc, todo):
            print("  cc " + done, flush=True)
    exe = os.path.join(a.out, "sm64ds-linux")
    run(["gcc", "-o", exe] + [o for _, o, _ in units] + ["-rdynamic", "-lm", "-lpthread", "-ldl"] + sdl_libs)
    print("built " + exe)


if __name__ == "__main__":
    main()
