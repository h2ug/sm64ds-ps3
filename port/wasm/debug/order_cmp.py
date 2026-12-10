import os, sys, glob, re, subprocess, collections
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
import wobj
ROOT = os.path.join(HERE, "..", "..", "..", "build-wasm", "CMakeFiles")
SYMTAB = os.environ["SM64DS_SYMTAB"]    # walk_window.symtab, which lies beside the PC port's program: MSVC's address of every symbol

# MSVC side: key -> address
msvc = {}
for ln in open(SYMTAB, encoding="latin-1"):
    if ln.startswith("#"):
        continue
    name, _, addr = ln.rstrip("\n").partition("\t")
    a = int(addr, 16)
    if name.startswith("?"):
        m = re.match(r"\?([A-Za-z_][A-Za-z0-9_]*)@((?:[A-Za-z_][A-Za-z0-9_]*@)*)@[0-4]", name)
        if not m:
            continue
        scope = [x for x in m.group(2).split("@") if x]
        key = "::".join(list(reversed(scope)) + [m.group(1)])
    elif name.startswith("_"):
        key = name[1:]
    else:
        continue
    msvc.setdefault(key, a)

# wasm side
objs = sorted(glob.glob(ROOT + "/**/*.obj", recursive=True))
zs = set()
per = []
for p in objs:
    o = wobj.WasmObject(open(p, "rb").read())
    segs = o.segments()
    groups = collections.defaultdict(list)
    for s in o.defined():
        if s["kind"] != wobj.SYM_DATA or "seg" not in s:
            continue
        seg, off, size = s["seg"]
        sname = segs[seg][0]
        if not sname.startswith(".dsstate$"):
            continue
        groups[(seg, sname)].append((off, size, s["name"]))
        if s["name"].startswith("_Z"):
            zs.add(s["name"])
    per.append((p, groups))

# demangle Itanium names to qualified names
dm = {}
if zs:
    zl = sorted(zs)
    out = subprocess.run([os.path.join(os.environ.get("PORT_TOOLS") or os.path.join(HERE, "..", "..", "..", "..", "tools"), "wasi-sdk", "bin", "llvm-cxxfilt")],
                         input="\n".join(zl), capture_output=True, text=True).stdout.splitlines()
    dm = dict(zip(zl, out))

def key(n):
    if n.startswith("_Z"):
        return dm.get(n, n)
    if n.startswith("__flat_Z"):
        return None
    return n

bad = 0; good = 0; unmapped = 0; examples = []
for p, groups in per:
    for (seg, sname), lst in groups.items():
        lst.sort()
        mapped = [(off, n, msvc.get(key(n))) for off, size, n in lst if key(n) in msvc]
        unmapped += len(lst) - len(mapped)
        if len(mapped) < 2:
            continue
        addrs = [a for _o, _n, a in mapped]
        if addrs == sorted(addrs):
            good += 1
        else:
            bad += 1
            examples.append((p.split("CMakeFiles/")[-1], sname, mapped))
print("sections in order:", good, " out of order:", bad, " unmapped symbols:", unmapped)
for p, sname, mapped in examples[:int(sys.argv[1]) if len(sys.argv) > 1 else 5]:
    print("==", p, sname)
    for off, n, a in mapped:
        print("   wasm +%-6d msvc %08x  %s" % (off, a, n))
