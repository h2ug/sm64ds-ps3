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
c = collections.Counter(); calign = collections.Counter()
for p in sorted(glob.glob(ROOT + "/**/*.obj", recursive=True)):
    o = wobj.WasmObject(open(p, "rb").read())
    segs = o.segments()
    g = collections.defaultdict(list)
    for s in o.defined():
        if s["kind"] != wobj.SYM_DATA or "seg" not in s or s["name"] not in msvc: continue
        seg, off, size = s["seg"]
        if re.match(r"\.dsstate\$o\d{3}\$m_", segs[seg][0]) or segs[seg][0] == ".dsstate$mmm":
            g[seg].append(msvc[s["name"]])
    for seg, addrs in g.items():
        if len(addrs) < 3: continue
        st = min(addrs)
        c[st % 16] += 1
        calign[1 << segs[seg][1]] += 1
print("MSVC section start mod 16:", dict(sorted(c.items())))
print("wasm segment alignment:", dict(sorted(calign.items())))
