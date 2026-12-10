#!/usr/bin/env python3
"""Checks what wir.py's drop_edx pass relies on, over every file that says __fastcall.

On Windows the port writes a stand-in for a C++ member function as
    R __fastcall f(void *self, void *edx, args...)
where `edx` is a dummy. wir.drop_edx removes that second parameter for wasm. This scan
compiles each preprocessed file twice (with __fastcall ignored, and marked the way
wcc.py marks it) and lists every place where removing it would change the meaning:

  USED     a definition that reads its second parameter
  ARG      a call that passes something other than 0 / null as the second argument
  TYPE     a second parameter that x86 would not put in EDX (float, 64-bit)
  LOWER    a signature clang lowers differently for the marker than for C
           (structures passed or returned by value)
  SRET     a __fastcall function returning a structure through a hidden pointer

usage (from the repo root, after a build with PORT_WCC_KEEP_PP=1):
    port/wasm/debug/fastcall_scan.py [build dir] [-v]
"""
import collections
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
import wcc  # noqa: E402
import wir  # noqa: E402

args = [a for a in sys.argv[1:] if not a.startswith("-")]
VERBOSE = "-v" in sys.argv
BUILD = os.path.abspath(args[0] if args else "build-wasm")
MARK = "__attribute__((swiftcall))"
COMMON = ["-fno-strict-aliasing", "-fwrapv", "-fno-delete-null-pointer-checks", "-fms-extensions", "-w",
          "-Wno-error=incompatible-function-pointer-types", "-Wno-error=int-conversion",
          "-Wno-error=implicit-function-declaration", "-Wno-error=implicit-int",
          "-Wno-error=incompatible-pointer-types", "-Wno-error=return-type",
          "-Wno-error=c++11-narrowing", "-Wno-error=register", "-Wno-error=address-of-temporary",
          "-Wno-error=invalid-offsetof", "-Wno-error=undefined-inline",
          "-Wno-error=reserved-user-defined-literal", "-Wno-error=enum-constexpr-conversion",
          "-Wno-error=microsoft-cast", "-Wno-error=microsoft-goto",
          "-Wno-error=int-to-pointer-cast", "-Wno-error=pointer-to-int-cast"]
# the keyword as written, and as wcc.py's -D__fastcall leaves it in preprocessed text
KEYWORD = re.compile(r"\b__fastcall\b|__attribute__\s*\(\(\s*swiftcall\s*\)\)")
ZERO = re.compile(r"^(?:null|0|false|undef|poison|zeroinitializer)$")


def to_ir(pp, text, tmp, tag):
    cxx = pp.endswith(".ii")
    src = os.path.join(tmp, tag + (".ii" if cxx else ".i"))
    with open(src, "w", encoding="latin-1") as f:
        f.write(text)
    extra = []
    side = re.sub(r"\.ii?$", "", pp) + ".wfix"
    if os.path.exists(side) and "GOTO" in open(side).read():
        extra = ["-fms-compatibility", "-fms-compatibility-version=19.40"]
    cmd = [wcc.CLANGXX if cxx else wcc.CLANG] + wcc.TARGET_FLAGS + COMMON + (wcc.CXX_COMPILE if cxx else [])
    cmd += extra + ["-std=gnu++17" if cxx else "-std=gnu11", "-O3", "-S", "-emit-llvm", "-Xclang",
                    "-disable-llvm-passes", "-fno-discard-value-names", "-x",
                    "c++-cpp-output" if cxx else "cpp-output", src, "-o", "-"]
    p = subprocess.run(cmd, capture_output=True)
    return p.stdout.decode("latin-1") if p.returncode == 0 else None, p.stderr.decode("latin-1")


def shape(line):
    """(kind, name or '*', return type, [parameter types]) of a define/declare/call line."""
    if line.startswith(("define ", "declare ")):
        d = wir.parse_fn(line)
        return (line.split(" ", 1)[0], d["name"], d["ret"], tuple(t for t, _ in d["params"])) if d else None
    m = wir.CALL_LINE.match(line)
    if not m:
        return None
    rest = m.group(3)
    k = wir.args_open(rest)
    if k < 0:
        return None
    end = wir.group_end(rest, k)
    head = wir.split_top(rest[:k], None)
    callee = head[-1]
    ret = wir.last_type(head[:-1])
    ps = []
    for a in wir.split_top(rest[k + 1:end - 1], ","):
        toks = wir.split_top(a.strip(), None)
        if toks:
            ps.append(toks[0])
    return ("call", callee if callee.startswith("@") else "*", ret, tuple(ps))


def second_arg(line):
    """The second argument's value if `line` is a marked call, else None."""
    if "swiftcc" not in line:
        return None
    m = wir.CALL_LINE.match(line)
    if not m:
        return None
    k = wir.args_open(m.group(3))
    if k < 0:
        return None
    a = wir.split_top(m.group(3)[k + 1:wir.group_end(m.group(3), k) - 1], ",")
    return wir.split_top(a[1].strip(), None)[-1] if len(a) > 1 else None


def scan(pp):
    out = []
    with open(pp, encoding="latin-1") as f:
        text = f.read()
    with tempfile.TemporaryDirectory() as tmp:
        marked, e1 = to_ir(pp, KEYWORD.sub(MARK, text), tmp, "marked")
        plain, e0 = to_ir(pp, KEYWORD.sub("", text), tmp, "plain")
    if marked is None:
        return [("FAIL", "marked", "\n".join(x for x in e1.splitlines() if "error" in x)[:1500])], 0, 0, 0
    if plain is None:
        return [("FAIL", "plain", "\n".join(x for x in e0.splitlines() if "error" in x)[:1500])], 0, 0, 0
    ml, pl = marked.split("\n"), plain.split("\n")
    n_def = n_call = n_fwd = 0
    # LOWER: same functions, different shapes
    pdefs = {}
    for ln in pl:
        if ln.startswith(("define ", "declare ")):
            s = shape(ln)
            if s:
                pdefs[s[1]] = s
    for i, ln in enumerate(ml):
        if "swiftcc" not in ln:
            continue
        s = shape(ln)
        if s is None:
            out.append(("PARSE", "?", ln.strip()[:200]))
            continue
        kind, name, ret, ps = s
        if kind != "call":
            p = pdefs.get(name)
            if p is not None and (p[2], p[3]) != (ret, ps):
                out.append(("LOWER", name, "C: %s(%s)  marked: %s(%s)" % (p[2], ",".join(p[3]), ret, ",".join(ps))))
            elif p is None:
                out.append(("NOTWIN", name, "no function of that name in the plain compile"))
        if ret[:1] in "{[<%" or any(t[:1] in "{[<%" for t in ps):
            out.append(("LOWER", name, "%s with aggregates: %s(%s)" % (kind, ret, ",".join(ps))))
        if " sret(" in ln:
            out.append(("SRET", name, ln.strip()[:200]))
        if len(ps) < 2:
            continue
        if ps[1] in ("float", "double", "i64"):
            out.append(("TYPE", name, "%s: second parameter is %s" % (kind, ps[1])))
        if kind == "define":
            n_def += 1
            d = wir.parse_fn(ln)
            cm = wir.CALLEE_RE.search(ln)
            end = wir.group_end(ln, cm.end() - 1)
            p2 = wir.split_top(wir.split_top(ln[cm.end():end - 1], ",")[1].strip(), None)[-1]
            body = []
            for k in range(i + 1, len(ml)):
                if ml[k] == "}":
                    break
                body.append(ml[k])
            # unoptimised code stores the parameter to its slot; a use loads the slot back
            uses = [b for b in body if re.search(re.escape(p2) + r"(?![\w.$-])", b)]
            slot = None
            for b in uses:
                m = re.match(r"\s*store \S+ " + re.escape(p2) + r", ptr (\S+),", b)
                if m:
                    slot = m.group(1)
            direct = [b for b in uses if not re.match(r"\s*store \S+ " + re.escape(p2) + r", ptr ", b)]
            reads = [b for b in body if slot and re.search(re.escape(slot) + r"(?![\w.$-])", b)
                     and not re.match(r"\s*%s = alloca " % re.escape(slot), b)
                     and not re.match(r"\s*store \S+ " + re.escape(p2) + r", ptr ", b)
                     and "llvm.lifetime" not in b]
            # `(void)edx;` loads the slot and drops the value; `g(self, edx)` hands the
            # dummy on as another stand-in's dummy. Neither reads it.
            real = []
            for b in reads:
                m = re.match(r"\s*(%\S+) = load ", b)
                if m:
                    v = re.compile(re.escape(m.group(1)) + r"(?![\w.$-])")
                    others = [c for c in body if c is not b and v.search(c)]
                    if all(second_arg(c) == m.group(1) and len(v.findall(c)) == 1 for c in others):
                        n_fwd += len(others)
                        continue
                real.append(b)
            if direct or real:
                out.append(("USED", d["name"], (direct + real)[0].strip()[:160]))
        elif kind == "call":
            n_call += 1
            m = wir.CALL_LINE.match(ln)
            rest = m.group(3)
            k = wir.args_open(rest)
            a2 = wir.split_top(wir.split_top(rest[k + 1:wir.group_end(rest, k) - 1], ",")[1].strip(), None)[-1]
            if not ZERO.match(a2):
                # which function the call sits in
                fn, j = "?", i
                while j >= 0 and not ml[j].startswith("define "):
                    j -= 1
                if j >= 0:
                    fn = wir.parse_fn(ml[j])["name"]
                    # the enclosing stand-in's own dummy, handed on
                    if "swiftcc" in ml[j]:
                        cm = wir.CALLEE_RE.search(ml[j])
                        ps2 = wir.split_top(ml[j][cm.end():wir.group_end(ml[j], cm.end() - 1) - 1], ",")
                        if len(ps2) > 1:
                            p2 = wir.split_top(ps2[1].strip(), None)[-1]
                            if any(re.match(r"\s*%s = load \S+ ptr %s\.addr," % (re.escape(a2), re.escape(p2)), b)
                                   for b in ml[j:i]):
                                continue
                out.append(("ARG", name, "passes %s, in %s" % (a2, fn)))
    return out, n_def, n_call, n_fwd


def main():
    files = []
    for root, _d, names in os.walk(os.path.join(BUILD, "CMakeFiles")):
        for n in names:
            if n.endswith((".ii", ".i")) and not n.endswith((".fix.ii", ".fix.i")):
                p = os.path.join(root, n)
                with open(p, encoding="latin-1") as f:
                    if KEYWORD.search(f.read()):
                        files.append(p)
    if not files:
        sys.exit("no preprocessed files with __fastcall under %s (build with PORT_WCC_KEEP_PP=1)" % BUILD)
    tot = collections.Counter()
    found = collections.defaultdict(list)
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count()) as ex:
        for pp, (res, nd, nc, nf) in zip(files, ex.map(scan, files)):
            tot["definitions with 2+ parameters"] += nd
            tot["calls with 2+ arguments"] += nc
            tot["calls handing a dummy on"] += nf
            short = re.sub(r"\.obj\.ii?$", "", pp.split("CMakeFiles/")[-1])
            for kind, name, what in res:
                found[kind].append((short, name, what))
    print("%d files; %s" % (len(files), ", ".join("%d %s" % (v, k) for k, v in tot.items())))
    for kind in ("FAIL", "PARSE", "USED", "ARG", "TYPE", "LOWER", "SRET", "NOTWIN"):
        rows = sorted(set(found.get(kind, [])))
        print("\n== %s: %d" % (kind, len(rows)))
        for r in rows if VERBOSE else rows[:60]:
            print("  %s\t%s\t%s" % r)
        if not VERBOSE and len(rows) > 60:
            print("  ... %d more (-v)" % (len(rows) - 60))


if __name__ == "__main__":
    main()
