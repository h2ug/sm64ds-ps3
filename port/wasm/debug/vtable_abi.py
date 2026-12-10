#!/usr/bin/env python3
"""Virtual functions whose vtable slot on wasm is not the slot MSVC gives them.

The port's hand-built tables and shadow classes were made to agree with MSVC's layout.
clang's differs in three ways:
  * a virtual destructor takes two slots, not one;
  * overloads of one name stay in declaration order (MSVC groups and reverses them);
  * overriding a function of a SECOND base class also adds a slot to the first table.
This has clang lay out every class of every preprocessed C++ file both ways (its own
MSVC target and ours) and prints each virtual function whose slot differs.

usage (from the repo root, after a build with PORT_WCC_KEEP_PP=1):
    port/wasm/debug/vtable_abi.py [build dir]
Exit status 1 if anything differs."""
import collections
import concurrent.futures
import os
import re
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
sys.path.insert(0, HERE)
argv, sys.argv = sys.argv, [sys.argv[0]]
import fastcall_scan as fs  # noqa: E402
import wcc  # noqa: E402

pos = [a for a in argv[1:] if not a.startswith("-")]
BUILD = os.path.abspath(pos[0] if pos else "build-wasm")
HEAD = re.compile(r"^(VTable indices|VFTable indices|Vtable|VFTable|Construction vtable) for (.*) \((\d+) entr")
ENTRY = re.compile(r"^\s*(\d+) \| (.*)$")
VFPTR = re.compile(r"accessible via vfptr at offset (\d+)")


def flags(pp):
    extra = []
    side = re.sub(r"\.ii$", "", pp) + ".wfix"
    if os.path.exists(side) and "GOTO" in open(side).read():
        extra = ["-fms-compatibility", "-fms-compatibility-version=19.40"]
    return fs.COMMON + extra + ["-std=gnu++17", "-fno-exceptions", "-fno-rtti", "-ferror-limit=0",
                                "-Xclang", "-fdump-vtable-layouts", "-S", "-emit-llvm", "-Xclang",
                                "-disable-llvm-passes", "-x", "c++-cpp-output"]


def method(e):
    """'int C::f(A &) [pure]' -> ('C', 'f(A &)'); destructors -> None"""
    e = re.sub(r"\s*\[[^\]]*\]$", "", e.strip())
    if "::~" in e or not e.endswith((")", ") const")):
        return None
    k = e.index("(")
    head = e[:k].split(" ")[-1]
    if "::" not in head:
        return None
    cls, name = head.rsplit("::", 1)
    return cls.lstrip("*&"), name + e[k:]


def parse(text, ms):
    """({(class, method): slot}, {class: number of slots before the first secondary table})"""
    slots = {}
    cur = None
    for ln in text.split("\n"):
        m = HEAD.match(ln)
        if m:
            kind, what = m.group(1), m.group(2)
            names = re.findall(r"'([^']*)'", what)
            cur = None
            if kind.endswith("indices"):
                cur = ["idx", names[0], 0, 0]
            elif kind == "Vtable":
                cur = ["itv", names[0], 0, 0]
            elif kind == "VFTable":
                # "VFTable for 'Base' in 'X'" is X's table for that base; the one at offset 0
                # comes first
                cur = ["msv", names[-1], 0, 0]
            continue
        if cur is None:
            continue
        if not ln.strip():
            cur = None
            continue
        v = VFPTR.search(ln)
        if v:
            cur[2] = int(v.group(1))
            continue
        e = ENTRY.match(ln)
        if not e:
            continue
        i, t = int(e.group(1)), e.group(2)
        if cur[0] == "itv":
            if t.startswith("offset_to_top"):
                cur[2] += 1           # 1 = primary table
                cur[3] = i + 2
                continue
            if t.endswith(" RTTI") or cur[2] != 1:
                continue
            i -= cur[3]
        if cur[0] == "idx" and cur[2] != 0:
            continue
        k = method(t)
        if k:
            if cur[0] == "msv" and (cur[1], k[1]) in slots:
                continue
            # by the class the table is for: inherited entries count for it as well
            slots.setdefault((cur[1], k[1]), i)
            if cur[0] == "idx":
                slots[(cur[1], k[1])] = i
            slots.setdefault(k, i) if cur[0] != "msv" else None
    return slots


def scan(pp):
    with open(pp, encoding="latin-1") as f:
        text = f.read()
    if "virtual" not in text:
        return "none", {}, {}
    p = subprocess.run([wcc.CLANGXX] + wcc.TARGET_FLAGS + ["-fforce-emit-vtables"] + flags(pp) + [pp, "-o", os.devnull],
                       capture_output=True)
    if p.returncode:
        return "wasm compile failed", {}, {}
    ours = parse(p.stdout.decode("latin-1"), False)
    # the same text for MSVC's ABI. In the way: size_t's spelling, the 128-bit integers
    # libc++ mentions, and the intrinsics our SSE shim defines itself
    t = re.sub(r"\btypedef (?:unsigned long|long unsigned int) size_t;", "typedef unsigned int size_t;", text)
    t = re.sub(r"\b(_mm_\w+|__cpuid\w*)", r"port\1", t)
    t = re.sub(r"\bunsigned __int128\b|\b__uint128_t\b", "port_u128", t)
    t = re.sub(r"\b__int128(_t)?\b", "port_i128", t)
    # libc++ asserts its own class sizes, which MSVC's packing changes; only layouts matter here
    t = re.sub(r"\bstatic_assert\(", "static_assert(1 || ", t)
    t = "typedef _BitInt(128) port_i128; typedef unsigned _BitInt(128) port_u128;\n" + t
    with tempfile.TemporaryDirectory() as tmp:
        src = os.path.join(tmp, "ms.ii")
        with open(src, "w", encoding="latin-1") as f:
            f.write(t)
        # -fms-memptr-rep=multiple: the port's /vmg /vmm (8-byte member pointers)
        p = subprocess.run([wcc.CLANGXX, "--target=i686-pc-windows-msvc", "-Xclang", "-fms-memptr-rep=multiple"]
                           + flags(pp) + [src, "-o", os.devnull],
                           capture_output=True)
    if p.returncode:
        err = [x for x in p.stderr.decode("latin-1").split("\n") if "error:" in x]
        return "msvc compile failed: " + (err[0].split("error:")[-1].strip()[:110] if err else "?"), ours, {}
    return "ok", ours, parse(p.stdout.decode("latin-1"), True)


def main():
    files = []
    for root, _d, names in os.walk(os.path.join(BUILD, "CMakeFiles")):
        files += [os.path.join(root, n) for n in names if n.endswith(".ii") and not n.endswith(".fix.ii")]
    status = collections.Counter()
    fails = collections.defaultdict(list)
    diff = collections.defaultdict(lambda: collections.defaultdict(set))
    both = set()
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count()) as ex:
        for pp, (st, ours, ms) in zip(files, ex.map(scan, files)):
            short = re.sub(r"\.obj\.ii$", "", pp.split("CMakeFiles/")[-1])
            status[st.split(":")[0]] += 1
            if st.split(":")[0] not in ("ok", "none"):
                fails[st].append(short)
            for k, s in ours.items():
                if k in ms:
                    both.add(k)
                    if ms[k] != s:
                        diff[k[0]][(ms[k], s, k[1])].add(short)
    print("%d files: %s" % (len(files), ", ".join("%d %s" % (v, k) for k, v in status.most_common())))
    print("%d virtual functions laid out both ways; %d classes with a difference" % (len(both), len(diff)))
    for st, w in sorted(fails.items(), key=lambda kv: -len(kv[1])):
        print("  [%d] %s   e.g. %s" % (len(w), st, w[0][-80:]))
    for c in sorted(diff):
        where = sorted(set().union(*diff[c].values()))
        print("\n%s   (%d files, e.g. %s)" % (c, len(where), where[0][-90:]))
        for a, b, name in sorted(diff[c]):
            print("   MSVC %3d  wasm %3d  %s" % (a, b, name))
    return 1 if diff else 0


if __name__ == "__main__":
    sys.exit(main())
