import os, sys, glob, re, collections
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
import wobj
ROOT = os.path.join(HERE, "..", "..", "..", "build-wasm", "CMakeFiles")
msvc = {}
for ln in open(os.environ["SM64DS_SYMTAB"], encoding="latin-1"):
    if ln.startswith("#"): continue
    n, _, a = ln.rstrip("\n").partition("\t")
    if n.startswith("_") and not n.startswith("__"):
        msvc.setdefault(n[1:], int(a, 16))
c = collections.Counter(); ex = collections.defaultdict(list)
for p in sorted(glob.glob(ROOT + "/**/*.obj", recursive=True)):
    o = wobj.WasmObject(open(p, "rb").read())
    segs = o.segments()
    for s in o.defined():
        if s["kind"] != wobj.SYM_DATA or "seg" not in s or s["name"] not in msvc: continue
        seg, off, size = s["seg"]
        sname, al, fl = segs[seg]
        if not sname.startswith(".dsstate$"): continue
        cls = "pack" if re.match(r"\.dsstate\$pk", sname) else ("per-file" if "$m" in sname else "other:" + sname.split("$")[1][:6])
        m4 = msvc[s["name"]] % 4
        c[(cls, m4 == 0, size >= 4)] += 1
        if m4 and len(ex[cls]) < 3: ex[cls].append((s["name"], size, 1 << al, hex(msvc[s["name"]])))
for k in sorted(c): print(k, c[k])
for k, v in ex.items(): print(k, v)
