#!/usr/bin/env python3
"""Pictures between two ticks, checksummed level by level: ipcheck.py OUT BIN [--like OTHER_OUT] [--from F --to T] [--env K=V ...] LEVEL...
Every run: own root, no window, made-up clock, SM64DS_INTERP_PROBE=3 at 60 with SmoothMotion. Compares checksums (and tick pictures)."""
import concurrent.futures as cf, os, re, subprocess, sys, shutil
R = os.getcwd(); sys.path.insert(0, R + "/port/wasm/debug"); sys.path.insert(0, R + "/port/tools")
import sweep, battery as B
a = sys.argv[1:]; o = {"--like": "", "--from": "60", "--to": "300"}; env2 = {}; pos = []
while a:
    x = a.pop(0)
    if x == "--env": k, v = a.pop(0).split("=", 1); env2[k] = v
    elif x in o: o[x] = a.pop(0)
    else: pos.append(x)
out, bin_, levels = os.path.abspath(pos[0]), os.path.abspath(pos[1]), [int(x) for x in pos[2:]]
def run(n):
    d = "%s/L%d" % (out, n); shutil.rmtree(d, ignore_errors=True); os.makedirs(d)
    sweep.make_root(R + "/build-wasm/root", d + "/root")
    e = B.selftest_env(n)
    e.update(SM64DS_WINDOW_SELFTEST=str(int(o["--to"]) + 10), SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy", SM64_HOST_TURBO="2",
             SM64DS_SMOOTH_MOTION="1", SM64DS_FRAMERATE="60", SM64DS_FRAME_RATE="60", SM64DS_INTERP_PROBE="3", SM64DS_INTERP_PROBE_BMP="0",
             SM64DS_INTERP_PROBE_FROM=o["--from"], SM64DS_INTERP_PROBE_TO=o["--to"], SM64DS_RSTICK_SCRIPT="120-200:24000:0", **env2)
    with open(d + "/run.log", "w") as f:
        try: rc = subprocess.run([bin_, "--root", d + "/root"], cwd=R, env=e, stdout=f, stderr=subprocess.STDOUT, timeout=170).returncode
        except subprocess.TimeoutExpired: rc = "timeout"
    shutil.rmtree(d + "/root")
    L = [l for l in open(d + "/run.log", errors="replace") if "[interp] probe" in l]
    open(d + "/pics", "w").writelines(L)
    pics = [l for l in L if " pic " in l]
    bad = [l for l in L if "alpha 1 vs" in l and ": 0 pixel" not in l]
    s = "L%d rc %s: %d probe lines, %d pictures, %d distinct, %d alpha-1 misses" % (n, rc, len(L), len(pics), len({l.split()[-1] for l in pics}), len(bad))
    if o["--like"]:
        A = open("%s/L%d/pics" % (os.path.abspath(o["--like"]), n)).readlines()
        dif = [i for i, (p, q) in enumerate(zip(A, L)) if p != q]
        s += " | lines differing from the other: %d%s" % (len(dif) + abs(len(A) - len(L)), ("\n   A " + A[dif[0]] + "   B " + L[dif[0]]) if dif else "")
    return s
with cf.ThreadPoolExecutor(int(os.environ.get("JOBS","6"))) as ex:
    for s in ex.map(run, levels): print(s, flush=True)
