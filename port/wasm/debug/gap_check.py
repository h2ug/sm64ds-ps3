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
gaps = collections.defaultdict(collections.Counter); ex = {}
for p in sorted(glob.glob(ROOT + "/**/*.obj", recursive=True)):
    o = wobj.WasmObject(open(p, "rb").read())
    segs = o.segments()
    g = collections.defaultdict(list)
    for s in o.defined():
        if s["kind"] != wobj.SYM_DATA or "seg" not in s or s["name"] not in msvc: continue
        seg, off, size = s["seg"]
        if "$m" in segs[seg][0] and segs[seg][0].startswith(".dsstate$"):
            g[seg].append((msvc[s["name"]], size, s["name"]))
    for seg, lst in g.items():
        lst.sort()
        for (a, sz, n), (b, _sz2, n2) in zip(lst, lst[1:]):
            if b - a > 64: continue
            k = min(sz, 9)
            gaps[k][b - a - sz] += 1
            if (b - a - sz) == 0 and sz < 4: ex.setdefault(sz, []).append((n, n2, p.split("/")[-1]))
for k in sorted(gaps):
    print("size %s: padding after ->" % (k if k < 9 else "9+"), dict(sorted(gaps[k].items())[:8]))
for k, v in ex.items(): print(k, v[:4])
