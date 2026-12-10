import os, sys, glob, re, collections
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
import wobj
ROOT = os.path.join(HERE, "..", "..", "..", "build-wasm", "CMakeFiles")
SYMTAB = os.environ["SM64DS_SYMTAB"]    # walk_window.symtab, which lies beside the PC port's program: MSVC's address of every symbol
DSN = re.compile(r"(?<![A-Za-z_])data_(?:ov\d{3}_)?([0-9a-f]{8})(?![0-9A-Za-z_])")
msvc = {}
for ln in open(SYMTAB, encoding="latin-1"):
    if ln.startswith("#"): continue
    name, _, addr = ln.rstrip("\n").partition("\t")
    m = DSN.search(name)
    if m:
        msvc.setdefault(m.group(0), int(addr, 16))
def rom(n):
    m = DSN.search(n)
    return (m.group(0), int(m.group(1), 16)) if m else (None, None)
viol = []; kept = 0; secs_bad = set()
for p in sorted(glob.glob(ROOT + "/**/*.obj", recursive=True)):
    o = wobj.WasmObject(open(p, "rb").read())
    segs = o.segments()
    groups = collections.defaultdict(list)
    for s in o.defined():
        if s["kind"] != wobj.SYM_DATA or "seg" not in s: continue
        seg, off, size = s["seg"]
        key, ra = rom(s["name"])
        if key and key in msvc:
            groups[(seg, segs[seg][0])].append((msvc[key], ra, off, size, key))
    for (seg, sname), lst in groups.items():
        lst.sort()
        for (ma, ra, oa, sa, ka), (mb, rb, ob, sb, kb) in zip(lst, lst[1:]):
            if mb - ma == rb - ra and rb > ra:
                if ob - oa == rb - ra:
                    kept += 1
                else:
                    viol.append((p.split("CMakeFiles/")[-1], sname, ka, kb, rb - ra, ob - oa))
                    secs_bad.add((p, sname))
print("ROM-and-MSVC-adjacent pairs: kept by clang %d, broken %d, in %d sections" % (kept, len(viol), len(secs_bad)))
for v in viol[:int(sys.argv[1]) if len(sys.argv) > 1 else 15]:
    print("  %s %s: %s -> %s  rom/msvc +%d, wasm %+d" % v)
