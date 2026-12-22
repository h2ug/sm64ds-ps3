"""port/wasm/host_common/w2cgen.py -- the module as C, ready for a native compiler.

Both hosts' build scripts use it (host_linux/build.py, host_ps3/build.py): generate()
runs wasm2c and makes the changes the port needs to its output, compile_units() compiles
what is out of date.

The C is generated from a module that can embed data from the player's ROM, so it belongs
in the gitignored build directory and is never committed or shipped.

wasm2c's call_indirect type check is relaxed (see relax() and reports.c): the port calls
through mismatched function-pointer types the way x86 tolerated. Division by zero answers
as the cartridge does (arm_division()) instead of trapping.
"""
import concurrent.futures
import filecmp
import os
import re
import shutil
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
TOOLS = os.environ.get("PORT_TOOLS") or os.path.abspath(os.path.join(REPO, "..", "tools"))
WABT = os.path.join(TOOLS, "wabt")
RT = os.path.join(WABT, "share", "wabt", "wasm2c")
MODULE = os.path.join(REPO, "build-wasm", "walk_window")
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
    /* relaxed by port/wasm/host_common/w2cgen.py: call through anyway */
    w2c_host_relaxed_call(index, expected_type, func_ref->func_type);
  }
  return true;"""
SLOWPATH = "W2C_COLD_FUNC static bool func_types_eq_slowpath("
HOOK = "void w2c_host_relaxed_call(uint32_t index, const void *expected, const void *actual);\n"


def relax(impl_h):
    s = open(impl_h).read()
    if s.count(CHECK_OLD) != 1 or s.count(SLOWPATH) != 1:
        sys.exit("w2cgen.py: wasm2c's call_indirect check is not the expected text; update relax()")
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
    for old, new in DIV_EDITS:
        if s.count(old) != 1:
            sys.exit("w2cgen.py: wasm2c's division macros are not the expected text; update arm_division()")
        s = s.replace(old, new)
    at = s.index("#define DIV_S(")
    open(impl_h, "w").write(s[:at] + DIV_HOOK + s[at:])


CALL_OLD = """#define CALL_INDIRECT(table, t, ft, x, ...) \\
  (CHECK_CALL_INDIRECT(table, ft, x),       \\
   DO_CALL_INDIRECT(table, t, x, __VA_ARGS__))"""
CALL_NEW = """#include "sm64-bias.h"
/* function pointers are biased (port/wasm/host_common/w2cgen.py: bias_table) */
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
    if s.count(CALL_OLD) != 1:
        sys.exit("w2cgen.py: wasm2c's CALL_INDIRECT is not the expected text; update bias_table()")
    open(impl, "w").write(s.replace(CALL_OLD, CALL_NEW))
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
                    sys.exit("w2cgen.py: a table entry that is not one of the module's own functions (%s); update bias_table()" % r.strip())
            m_alloc = ALLOC.search(c)
            if not m_alloc:
                sys.exit("w2cgen.py: %s: table init without its allocation; update bias_table()" % p)
            linked, n = int(m_init.group(3)), int(m_init.group(4))
            if linked != 1:
                size = int(m_alloc.group(1)) - linked + 1
                c = c.replace(m_alloc.group(0), "wasm_rt_allocate_funcref_table(&%s, %d, %d);" % (TABLE, size, size))
                c = c.replace(m_init.group(0), "funcref_table_init(&%s, %s, %s, 1u, 0, %d, instance);"
                              % (TABLE, m_init.group(1), m_init.group(2), n))
                with open(os.path.join(w2c, "sm64-bias.h"), "w") as f:
                    f.write("/* written by port/wasm/host_common/w2cgen.py: the module's function pointers are\n"
                            "   table slot + SM64_TABLE_BIAS (it was linked with --table-base=%d) */\n"
                            "#define SM64_TABLE_BIAS 0x%08xu\n" % (linked, linked - 1))
            found = True
        rest = KNOWN_USES.sub("", c)
        if TABLE.split("->")[1] in rest:
            k = rest.index(TABLE.split("->")[1])
            sys.exit("w2cgen.py: %s uses the function table in an unknown way (%r); update bias_table()"
                     % (p, rest[max(0, k - 60):k + 80]))
        if c != c0:
            open(p, "w").write(c)
    if not found or not os.path.exists(os.path.join(w2c, "sm64-bias.h")):
        sys.exit("w2cgen.py: no function table setup found in the wasm2c output")


LOAD = re.compile(r"  LOAD_DATA\(instance->w2c_memory, (\d+)u, (\w+), (\d+)\);\n")
INIT_MEM = "static void init_memories(w2c_sm64* instance) {\n"


def table_data(w2c):
    """The module has some ten thousand data segments and wasm2c loads each with a statement of its
    own: more addresses in one function than a PS3 object file can name (its table of contents holds
    8,192). Here they become a table and a loop over it."""
    path = os.path.join(w2c, "sm64_0.c")
    s = open(path).read()
    rows = LOAD.findall(s)
    run = "".join("  LOAD_DATA(instance->w2c_memory, %su, %s, %s);\n" % r for r in rows)
    if not rows or s.count(run) != 1 or s.count(INIT_MEM) != 1 or s.count("LOAD_DATA(") != len(rows):
        sys.exit("w2cgen.py: wasm2c's data loading is not the expected text; update table_data()")
    s = s.replace(run, "  for (size_t k = 0; k < sizeof data_segments / sizeof *data_segments; k++)\n"
                       "    LOAD_DATA(instance->w2c_memory, data_segments[k].at, data_segments[k].bytes, data_segments[k].size);\n")
    table = "static const struct { u32 at, size; const u8 *bytes; } data_segments[] = {\n"
    table += "".join("  {%su, %su, %s},\n" % (at, size, name) for at, name, size in rows) + "};\n\n"
    open(path, "w").write(s.replace(INIT_MEM, table + INIT_MEM))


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
        sys.exit("w2cgen.py: the module has %d function types, the wasm2c output %d" % (len(types), n))
    text = "/* written by port/wasm/host_common/w2cgen.py (write_types) */\n#define SM64_FUNC_TYPES(X) \\\n"
    text += " \\\n".join('    X(%d, "%s")' % (i, t) for i, t in enumerate(types)) + "\n"
    path = os.path.join(w2c, "sm64-types.h")
    if not os.path.exists(path) or open(path).read() != text:
        with open(path, "w") as f:
            f.write(text)


def run(cmd, cwd=None):
    p = subprocess.run(cmd, capture_output=True, text=True, cwd=cwd)
    if p.returncode:
        sys.stderr.write(" ".join(cmd) + "\n" + p.stdout + p.stderr)
        raise SystemExit(1)
    return p


def generate(wasm, w2c, more=None):
    """The C of the module `wasm` in the directory w2c, with every change above made, and then
    those of more(directory) if given. Made beside it first: only files that come out different
    are replaced, so that a small change to the module recompiles few of them."""
    stamp = os.path.join(w2c, ".made")
    newest = max(os.path.getmtime(f) for f in (wasm, __file__, sys.argv[0]))
    if os.path.exists(stamp) and os.path.getmtime(stamp) >= newest:
        return
    new = w2c + ".new"
    shutil.rmtree(new, ignore_errors=True)
    os.makedirs(new)
    os.makedirs(w2c, exist_ok=True)
    print("wasm2c %s (%d parts)" % (wasm, PARTS), flush=True)
    run([os.path.join(WABT, "bin", "wasm2c"), wasm, "-n", "sm64", "--num-outputs=%d" % PARTS,
         "-o", os.path.join(new, "sm64.c")])
    relax(os.path.join(new, "sm64-impl.h"))
    arm_division(os.path.join(new, "sm64-impl.h"))
    bias_table(new, PARTS)
    table_data(new)
    write_types(new, wasm)
    if more:
        more(new)
    names = sorted(os.listdir(new))
    for f in os.listdir(w2c):
        if f not in names:
            os.remove(os.path.join(w2c, f))
    changed = 0
    for f in names:
        a, b = os.path.join(new, f), os.path.join(w2c, f)
        if not os.path.exists(b) or not filecmp.cmp(a, b, shallow=False):
            os.replace(a, b)
            changed += 1
    shutil.rmtree(new)
    with open(stamp, "w"):
        pass
    print("  %d of %d files changed" % (changed, len(names)), flush=True)


def parts(w2c):
    return [os.path.join(w2c, "sm64_%d.c" % i) for i in range(PARTS)]


def generated_headers(w2c):
    return [os.path.join(w2c, f) for f in ("sm64.h", "sm64-impl.h", "sm64-types.h", "sm64-bias.h")]


def compile_units(cc, units, deps, jobs):
    """units: (source, object, flags, extra dependencies). Compiles those whose object is older than
    the source, a dependency or the flags it was made with."""
    def stale(u):
        src, obj, flags, more = u
        if not os.path.exists(obj) or not os.path.exists(obj + ".cmd"):
            return True
        if open(obj + ".cmd").read() != " ".join(cc + flags):
            return True
        t = os.path.getmtime(obj)
        return any(os.path.getmtime(d) > t for d in [src] + deps + more)

    todo = [u for u in units if stale(u)]
    # biggest first, so the long ones start early
    todo.sort(key=lambda u: -os.path.getsize(u[0]))
    print("compiling %d of %d units (-j%d)" % (len(todo), len(units), jobs), flush=True)

    def one(u):
        src, obj, flags, _ = u
        p = run(cc + ["-c", src, "-o", obj] + flags)
        with open(obj + ".cmd", "w") as f:
            f.write(" ".join(cc + flags))
        return os.path.basename(src), p.stderr

    with concurrent.futures.ThreadPoolExecutor(max_workers=jobs) as ex:
        for name, said in ex.map(one, todo):
            print("  cc " + name, flush=True)
            if said:
                print(said, end="", flush=True)
