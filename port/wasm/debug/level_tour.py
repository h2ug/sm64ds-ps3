#!/usr/bin/env python3
"""level_tour.py [--route tour|pingpong:N|FRAME:LEVEL[:ENTRANCE],...] [--bin BIN] [--out DIR]

Many level changes in one hidden run of the Linux host, with the memory in use after each.
gdb asks the game itself for every level (LoadLevelNoReturn), so this is the real change:
fade, star select, tear-down, load. It answers "does it still crash after a dozen levels?"
and "does the memory keep growing?".

  tour         18 levels, the castle between the courses (the default)
  pingpong:N   castle and Cool Cool Mountain back and forth, N changes
"""
import argparse, os, re, shutil, subprocess, sys, tempfile, time
here = os.path.dirname(os.path.abspath(__file__))
repo = os.path.abspath(os.path.join(here, "../../.."))
TOUR = "1150:2:17,1700:10,2400:2,2700:6,3300:2,3600:7,4200:2,4500:8,5100:2,5400:13,6000:2,6300:21," \
       "6900:1,7200:29,7800:2,8100:33,8700:10"


def route_of(s):
    if s.startswith("pingpong:"):
        out, f = [], 1150
        for i in range(int(s.split(":")[1])):
            lvl = (2, 10)[i % 2]
            out.append((f, lvl, 0))
            f += 260 if lvl == 2 else 520
        return out
    r = [list(map(int, e.split(":"))) for e in (TOUR if s == "tour" else s).split(",")]
    return [(e[0], e[1], e[2] if len(e) > 2 else 0) for e in r]


ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
ap.add_argument("--route", default="tour")
ap.add_argument("--bin", default=os.path.join(repo, "build-wasm/linux/sm64ds-linux"))
ap.add_argument("--out", default=os.path.join(tempfile.gettempdir(), "sm64ds-tour"))
a = ap.parse_args()
route = route_of(a.route)
last = route[-1][0] + 700
root, log, gdbf = (os.path.join(a.out, n) for n in ("root", "run.log", "run.gdb"))
os.makedirs(a.out, exist_ok=True)
shutil.rmtree(root, ignore_errors=True)
subprocess.check_call(["cp", "-a", os.path.join(repo, "build-wasm/root"), root])
with open(gdbf, "w") as f:
    f.write("set pagination off\nset confirm off\nset width 0\n"
            "handle SIGSEGV nostop noprint pass\nhandle SIGBUS nostop noprint pass\n"
            "set $n=0\nbreak w2c_port_present\ncommands\nsilent\nset $n=$n+1\n")
    for fr, lvl, ent in route:
        f.write("if $n==%d\n  call (void)w2c_sm64_LoadLevelNoReturn(&g_inst,%d,%d,1,0)\nend\n" % (fr, lvl, ent))
    f.write("continue\nend\nrun --root %s > %s 2>&1\nbt 12\n" % (root, log))
# title, ADVENTURE, FILE A; then A every 40 pictures, which a course's star select waits for
script = "400:@265,645 700:@84,487 1000:Escape 1080:Escape " + " ".join("%d:pad=A" % n for n in range(1800, last, 40))
env = dict(os.environ, SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy", SM64_HOST_TURBO="1",
           SM64_HOST_FRAMES=str(last), SM64_HOST_SCRIPT=script)
t0 = time.time()
g = subprocess.Popen(["gdb", "-q", "-batch", "-x", gdbf, a.bin], env=env, stdout=open(os.path.join(a.out, "gdb.out"), "w"),
                     stderr=subprocess.STDOUT)
seen, peak = 0, 0.0
UP = re.compile(r"^\[lvl\] level (\d+) up", re.M)
while g.poll() is None:
    time.sleep(0.5)
    ups = UP.findall(open(log, errors="replace").read()) if os.path.exists(log) else []
    p = subprocess.run(["pgrep", "-f", "^%s --root %s" % (re.escape(a.bin), re.escape(root))], capture_output=True, text=True).stdout.split()
    if not p:
        continue
    r = subprocess.run([sys.executable, os.path.join(here, "touched.py"), p[0]], capture_output=True, text=True)
    m = re.search(r"= ([0-9.]+) MB", r.stdout)
    if not m:
        continue
    peak = max(peak, float(m.group(1)))
    if len(ups) != seen:
        seen = len(ups)
        print("change %2d: level %-2s  %6.1f MB in use" % (seen, ups[-1], float(m.group(1))), flush=True)
text = open(log, errors="replace").read()
trap = re.search(r".*wasm trap.*", text)
print("%d of %d changes done in %.0f s, at most %.1f MB in use; %s" %
      (len(UP.findall(text)), len(route), time.time() - t0, peak, trap.group(0).strip() if trap else "no crash"))
shutil.rmtree(root, ignore_errors=True)
sys.exit(1 if trap else 0)
