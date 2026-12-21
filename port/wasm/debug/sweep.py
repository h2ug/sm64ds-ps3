#!/usr/bin/env python3
"""Run every level and every scene of the converted game, unattended, and list what dies.

usage (from the repo root):
    port/wasm/debug/sweep.py OUTDIR [--jobs N] [--frames N] [--root DIR] [--bin PROGRAM] [--like OTHER_OUTDIR]
                             [level:1 scene:4 ...]
The lists and the switches are the Windows build's own (port/tools/battery.py: 300
frames, SM64DS_FAULTS_FATAL so a caught fault is not a pass). Each run gets its own root
folder: the game data as links, its own save, cache and settings. No window, no sound,
no waiting for the clock. Writes OUTDIR/<kind><id>/run.log with the last picture next to it
(last.png for a level, last.bmp for a scene) and OUTDIR/summary.tsv.
A clean exit says nothing about the picture: look at them.

Two builds can be compared. The runs go by a made-up clock, so the same build gives the same
pictures to the last pixel; pictures.txt in each folder has a checksum for every one of them.
--bin runs another program, and --like compares with the sweep in another folder:
    sweep.py /some/dir/old --bin build-wasm/play/sm64ds-linux --frames 900
    sweep.py /some/dir/new --frames 900 --like /some/dir/old

Those pictures are game graphics: keep OUTDIR out of git."""
import concurrent.futures as cf
import glob
import hashlib
import os
import re
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
sys.path.insert(0, os.path.join(REPO, "port", "tools"))
import battery as B  # noqa: E402

HOST = os.path.join(REPO, "build-wasm", "linux", "sm64ds-linux")
TIMEOUT = 240
OWN = ("save", "cache", "playlog", "sm64ds-crashes")      # never shared between runs
FRAME = re.compile(r"\((?:w2c_sm64_|wrap_w2c_sm64_)([^+()]+)\+")


def make_root(src, dst):
    os.makedirs(dst)
    for n in os.listdir(src):
        p = os.path.join(src, n)
        if n in OWN:
            if n == "save":
                shutil.copytree(p, os.path.join(dst, n))
            else:
                os.makedirs(os.path.join(dst, n))
        elif n == "settings.json":
            shutil.copy(p, dst)
        else:
            os.symlink(os.path.realpath(p), os.path.join(dst, n))


def pretty(sym):
    """w2c's name mangling back to something readable"""
    return re.sub(r"0x([0-9A-F]{2})", lambda m: chr(int(m.group(1), 16)), sym)


def checksum(path):
    return hashlib.sha1(open(path, "rb").read()).hexdigest()


def compare(out, other, want):
    """pictures of the two sweeps that differ, run by run"""
    same = total = 0
    for k, n in want:
        a, b = [], []
        for d, to in ((other, a), (out, b)):
            p = os.path.join(d, "%s%03d" % (k, n), "pictures.txt")
            to += open(p).read().splitlines() if os.path.exists(p) else []
        bad = [x.split()[0] for x, y in zip(a, b) if x != y]
        total += max(len(a), len(b))
        same += sum(1 for x, y in zip(a, b) if x == y)
        if bad or len(a) != len(b):
            print("%s %d: %d of %d pictures differ, the first is %s" % (k, n, len(bad), len(b), bad[0] if bad else "missing"))
    print("compared with %s: %d of %d pictures are the same" % (other, same, total))


def verdict(rc, log):
    if rc == 0:
        return ""
    why = ""
    for pat in (r"^\[host\] (wasm trap: .*)$", r"^\[host\] (unresolved.*)$", r"^(FATAL.*)$", r"^(.*FAULT.*)$",
                r"^\[host\] (.*abort.*)$"):
        m = re.findall(pat, log, re.M)
        if m:
            why = m[-1].strip()
            break
    tail = log[log.rfind("native backtrace"):] if "native backtrace" in log else ""
    fns = [pretty(f) for f in FRAME.findall(tail)]
    if not why:
        why = (log.strip().splitlines() or ["(no output)"])[-1]
    return " ".join((why[:150] + (" | " + " < ".join(fns[:5]) if fns else "")).split())


def run_one(job):
    kind, n, out, frames, root, host = job
    d = os.path.join(out, "%s%03d" % (kind, n))
    shutil.rmtree(d, ignore_errors=True)
    os.makedirs(os.path.join(d, "shots"))
    make_root(root, os.path.join(d, "root"))
    env = B.selftest_env(n) if kind == "level" else B.scene_env(n)
    env["SM64DS_WINDOW_SELFTEST" if kind == "level" else "SM64DS_SCENE_FRAMES"] = str(frames)
    env.update(SDL_VIDEODRIVER="dummy", SDL_AUDIODRIVER="dummy", SM64_HOST_TURBO="2",
               SM64_HOST_SHOTS=os.path.join(d, "shots") + ":" + os.environ.get("SWEEP_SHOT_EVERY", "60"))   # an odd number catches pictures between ticks too
    if kind == "scene":                   # a scene run presents nothing; it can write its last frame
        env["SM64DS_SCENE_BMP"], env["SM64DS_SCENE_BMP_STACKED"] = "main.bmp", "both.bmp"
    t = time.time()
    with open(os.path.join(d, "run.log"), "w") as f:
        try:
            rc = subprocess.run([host, "--root", os.path.join(d, "root")], cwd=REPO, env=env, stdout=f,
                                stderr=subprocess.STDOUT, timeout=TIMEOUT).returncode
        except subprocess.TimeoutExpired:
            rc = "hang"
    log = open(os.path.join(d, "run.log"), errors="replace").read()
    shots = sorted(glob.glob(os.path.join(d, "shots", "*.png")))
    sums = ["%s %s" % (os.path.basename(p), checksum(p)) for p in shots]
    if shots:
        shutil.move(shots[-1], os.path.join(d, "last.png"))
    for n_bmp in ("both.bmp", "main.bmp"):          # both screens where the scene uses them
        bmp = os.path.join(d, "root", n_bmp)
        if os.path.isfile(bmp):
            sums.append("%s %s" % (n_bmp, checksum(bmp)))
            shutil.move(bmp, os.path.join(d, "last.bmp"))
            shots.append(bmp)
            break
    with open(os.path.join(d, "pictures.txt"), "w") as f:
        f.write("".join(x + "\n" for x in sums))
    shutil.rmtree(os.path.join(d, "shots"))
    shutil.rmtree(os.path.join(d, "root"))
    return kind, n, rc, time.time() - t, len(shots), verdict(rc, log)


def main():
    a = sys.argv[1:]
    opt = {"--jobs": "8", "--frames": B.SELFTEST_FRAMES, "--root": os.path.join(REPO, "build-wasm", "root"),
           "--bin": HOST, "--like": ""}
    pos = []
    while a:
        x = a.pop(0)
        if x in opt:
            opt[x] = a.pop(0)
        else:
            pos.append(x)
    if not pos:
        raise SystemExit(__doc__)
    out = os.path.abspath(pos[0])
    want = [(k, int(n)) for k, n in (p.split(":") for p in pos[1:])]
    if not want:
        want = [("level", n) for n in B.mounted_levels(REPO)] + [("scene", n) for n in B.hosted_scenes(REPO)]
    os.makedirs(out, exist_ok=True)
    jobs = [(k, n, out, int(opt["--frames"]), os.path.abspath(opt["--root"]), os.path.abspath(opt["--bin"]))
            for k, n in want]
    with cf.ThreadPoolExecutor(int(opt["--jobs"])) as ex:
        rows = list(ex.map(run_one, jobs))
    with open(os.path.join(out, "summary.tsv"), "w") as f:
        for k, n, rc, s, shots, why in rows:
            f.write("%s\t%d\t%s\t%.1f\t%d\t%s\n" % (k, n, rc, s, shots, why))
    for k, n, rc, s, shots, why in rows:
        if rc != 0:
            print("%s %d: exit %s after %.0f s: %s" % (k, n, rc, s, why))
    for k in ("level", "scene"):
        r = [x for x in rows if x[0] == k]
        if r:
            print("%ss: %d of %d ran clean" % (k, sum(1 for x in r if x[2] == 0), len(r)))
    if opt["--like"]:
        compare(out, os.path.abspath(opt["--like"]), want)


if __name__ == "__main__":
    main()
