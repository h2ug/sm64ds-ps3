#!/usr/bin/env python3
"""worker_reach.py [W2C_DIR]: everything the host's worker threads can run.

The raster's jobs (ntr/gx.cpp RasterPool, gx_parallel_rows) run on several host threads at once over one
linear memory. The module is compiled without atomics and with a one-thread malloc, so a job may not allocate,
take a lock, or call the host (port_host_atomic_add excepted). This walks the calls of the converted C from
every function handed to the pool and lists what breaks that, plus every indirect call (which the walk cannot follow)."""
import glob, os, re, sys
d = sys.argv[1] if len(sys.argv) > 1 else "build-wasm/linux/w2c"
DEF = re.compile(r"^(?:static )?(?:void|u32|u64|f32|f64|v128|struct \w+) (\w+)\(w2c_sm64\* instance[^;]*\{$")
CALL = re.compile(r"\b(w2c_\w+)\(")
body, name = {}, None
for p in sorted(glob.glob(os.path.join(d, "sm64_*.c"))):
    for ln in open(p, errors="replace"):
        m = DEF.match(ln)
        if m:
            name = m.group(1); body[name] = []
        elif ln.startswith("}"):
            name = None
        elif name:
            body[name].append(ln)
def plain(s):
    return re.sub(r"0x([0-9A-F]{2})", lambda m: chr(int(m.group(1), 16)), s.replace("w2c_sm64_", ""))
calls = {f: {c for ln in b for c in CALL.findall(ln)} for f, b in body.items()}
indirect = {f for f, b in body.items() if any("CALL_INDIRECT(" in ln for ln in b)}
pats = sys.argv[2:] or [r"gx_render.*__invoke", r"\baa_band", r"\bpar_band"]
roots = [f for f in body if any(re.search(p, plain(f)) for p in pats)]
print("roots:"); [print("  ", plain(r)[:150]) for r in roots]
bad = re.compile(r"malloc|calloc|realloc|\bfree\b|operator new|operator delete|__cxa_guard|pthread|mutex|^w2c_port|^w2c_wasi")
seen, work = {}, [(r, None) for r in roots]
while work:
    f, par = work.pop()
    if f in seen: continue
    seen[f] = par
    for c in calls.get(f, ()): work.append((c, f))
print("reached: %d functions" % len(seen))
def path(f):
    out = []
    while f: out.append(plain(f)[:70]); f = seen[f]
    return " <- ".join(out)
hits = [f for f in seen if bad.search(plain(f)) or f.startswith(("w2c_port", "w2c_wasi"))]
print("not allowed in a worker:"); [print("  ", path(h)) for h in sorted(hits)] or print("   none")
ind = [f for f in seen if f in indirect]
print("indirect calls in:"); [print("  ", path(h)) for h in sorted(ind)] or print("   none")
