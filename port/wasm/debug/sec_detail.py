import os, sys, re, subprocess
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
import wobj
obj, want = sys.argv[1], sys.argv[2]
SYMTAB = os.environ["SM64DS_SYMTAB"]    # walk_window.symtab, which lies beside the PC port's program: MSVC's address of every symbol
msvc = {}
for ln in open(SYMTAB, encoding="latin-1"):
    if ln.startswith("#"): continue
    name, _, addr = ln.rstrip("\n").partition("\t")
    a = int(addr, 16)
    if name.startswith("?"):
        m = re.match(r"\?([A-Za-z_][A-Za-z0-9_]*)@((?:[A-Za-z_][A-Za-z0-9_]*@)*)@[0-4]", name)
        if not m: continue
        scope = [x for x in m.group(2).split("@") if x]
        msvc.setdefault("::".join(list(reversed(scope)) + [m.group(1)]), a)
    elif name.startswith("_"):
        msvc.setdefault(name[1:], a)
o = wobj.WasmObject(open(obj, "rb").read())
segs = o.segments()
rows = []
for s in o.defined():
    if s["kind"] != wobj.SYM_DATA or "seg" not in s: continue
    seg, off, size = s["seg"]
    if segs[seg][0] != want: continue
    rows.append([off, size, s["name"]])
names = [r[2] for r in rows]
dm = dict(zip(names, subprocess.run([os.path.join(os.environ.get("PORT_TOOLS") or os.path.join(HERE, "..", "..", "..", "..", "tools"), "wasi-sdk", "bin", "llvm-cxxfilt")], input="\n".join(names), capture_output=True, text=True).stdout.splitlines()))
ii = open(obj + ".ii", encoding="latin-1").read().splitlines()
def lines_of(short):
    pat = re.compile(r"(?<![A-Za-z0-9_])" + re.escape(short) + r"(?![A-Za-z0-9_])")
    return [i + 1 for i, l in enumerate(ii) if pat.search(l)]
out = []
for off, size, n in rows:
    q = dm.get(n, n)
    short = q.split("::")[-1]
    ls = lines_of(short)
    out.append((msvc.get(q), off, size, q, ls[0] if ls else None, ls[:4]))
out.sort(key=lambda r: (r[0] is None, r[0] or 0))
for a, off, size, q, first, ls in out:
    print("%s  wasm+%-5d sz%-4d first@%-6s %s  %s" % ("%08x" % a if a else "--------", off, size, first, q, ls))
