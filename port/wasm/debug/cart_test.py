#!/usr/bin/env python3
"""cart_test.py ROM.nds KIT [WORK] -- does the console's side of a first start (host_common/cart.c, pack.c) do what it should?
KIT: a folder with the romdata.recipe.tsv and romdata.manifest to use (build/assets of a public build). WORK: where to work (default: a new temporary folder,
taken away again). Compares with the PC kit's extract_assets.py byte for byte, then hands it bad dumps, full disks, and cuts
its power at any moment. Runs on this machine, with the compiler's memory checks on. The files it makes are the player's own
game data: they stay in WORK."""
import os
import random
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time
from concurrent.futures import ThreadPoolExecutor

HERE = os.path.dirname(os.path.abspath(__file__))
COMMON = os.path.join(HERE, "..", "host_common")
sys.path.insert(0, COMMON)
import mkpack  # noqa: E402
import w2cgen as gen  # noqa: E402

OK, READ, NOT_NDS, OTHER_GAME, OTHER_REGION, SHORT, CHANGED, NO_ROOM, WRITE, PACKAGE, MEMORY, STOPPED = range(12)
bad = 0
OUT = {}                 # each part's lines, printed in one piece


def say(ok, what):
    global bad
    bad += not ok
    OUT.setdefault(threading.get_ident(), []).append("  %s %s" % ("ok " if ok else "BAD", what))


def title(what):
    OUT.setdefault(threading.get_ident(), []).append(what)


def main():
    rom, kit = sys.argv[1:3]
    work = sys.argv[3] if len(sys.argv) > 3 else tempfile.mkdtemp(prefix="cart_test.")
    os.makedirs(work, exist_ok=True)
    exe = os.path.join(work, "cart_test")
    head = next(d for d in (os.path.join(gen.REPO, "build-wasm", k, "w2c") for k in ("linux", "linux-ps3", "ps3")) if os.path.exists(os.path.join(d, "sm64.h")))
    subprocess.run(["gcc", "-std=gnu11", "-O2", "-g", "-Wall", "-fsanitize=address,undefined", "-fno-sanitize-recover=undefined", "-I" + head,
                    "-I" + os.path.join(gen.WABT, "include"), "-I" + gen.RT, "-I" + COMMON, "-o", exe, os.path.join(HERE, "cart_test.c")] +
                   [os.path.join(COMMON, f) for f in ("cart.c", "pack.c")] + ["-lpthread"], check=True)
    data = open(rom, "rb").read()
    used = struct.unpack_from("<I", data, 0x80)[0]

    def run(*a, **k):
        r = subprocess.run([exe] + list(a), capture_output=True, text=True, **k)
        if r.returncode < 0 or "Sanitizer" in r.stderr or "runtime error" in r.stderr:
            say(False, "%s: it crashed\n%s" % (a, r.stderr[-1500:]))
        return r

    def folder(name):
        d = os.path.join(work, name)
        shutil.rmtree(d, ignore_errors=True)
        os.makedirs(d)
        mkpack.public_recipe(os.path.join(kit, "romdata.recipe.tsv"), os.path.join(d, "romdata.recipe.tsv"))
        return d

    def dump(name, b):
        p = os.path.join(work, name)
        with open(p, "wb") as f:
            f.write(b)
        return p

    def assets(d):
        a = os.path.join(d, "build", "assets")
        return {f: open(os.path.join(a, f), "rb").read() for f in os.listdir(a)} if os.path.isdir(a) else {}

    pc = folder("pc")
    for f in ("romdata.recipe.tsv", "romdata.manifest"):
        shutil.copyfile(os.path.join(kit, f), os.path.join(pc, f))
    r = subprocess.run([sys.executable, os.path.join(gen.REPO, "port", "tools", "portable_kit", "extract_assets.py"), "--rom", rom, "--destination", pc],
                       capture_output=True, text=True)
    if r.returncode:
        sys.exit(r.stdout[-2000:] + r.stderr[-2000:])
    want = assets(pc)
    want["romdata.manifest"] = want["romdata.manifest"].splitlines(True)[0]      # the console's has no more
    fnt, fat = struct.unpack_from("<I", data, 0x40)[0], struct.unpack_from("<I", data, 0x48)[0]
    names = "".join(line.split("\t")[2] + "\n" for line in want["files.tsv"].decode().splitlines()[1:])

    def made_right(d):
        got = assets(d)
        got.pop("made.txt", 0)
        return got == want and open(os.path.join(d, "cart.nds"), "rb").read() == data

    def patch(at, b):
        x = bytearray(data)
        x[at:at + len(b)] = b
        return bytes(x)

    def good():
        title("a good dump")
        c = folder("console")
        r = run("install", rom, c)
        say(r.returncode == OK, "install: " + r.stdout.strip())
        say(want and made_right(c), "cart.nds and the same %d files in build/assets as the PC kit's extractor makes, byte for byte: %s" % (len(want), ", ".join(sorted(want))))
        say(run("ready", c).stdout == "1\n", "ready afterwards")
        say(not [f for _, _, fs in os.walk(c) for f in fs if f.endswith(".new")], "nothing half done lies about")
        mkpack.make(pc, os.path.join(pc, "files.pack"))
        a = run("files", c, input=names)
        b = run("files", pc, input=names)
        say(a.stdout == b.stdout and a.stdout.count("\t1\n") == names.count("\n"), "%d files, the same out of cart.nds as out of files.pack" % names.count("\n"))
        say(a.stdout.splitlines()[-1] == "folder 1, other folder 0, no such file 0", "folders, and a name that is not there")

    def good_too():
        title("dumps that are good in another way")
        enc = bytearray(data)
        enc[0x4000:0x4800] = random.Random(1).randbytes(0x800)
        for what, b in (("without what follows the cartridge's end", data[:used]), ("filled up to 32 MB", data + b"\xff" * (32 * 1048576 - len(data))),
                        ("with an encrypted secure area", bytes(enc))):
            d = folder("g")
            r = run("install", dump("g.nds", b), d)
            got = assets(d)
            got.pop("made.txt", 0)
            say(r.returncode == OK and got == want and run("ready", d).stdout == "1\n", what)
        title("in the game's folder already")
        d = folder("g")
        shutil.copyfile(rom, os.path.join(d, "Mi juego.NDS"))
        r = run("install", os.path.join(d, "Mi juego.NDS"), d)
        say(r.returncode == OK and not os.path.exists(os.path.join(d, "Mi juego.NDS")) and run("ready", d).stdout == "1\n", "under another name")
        shutil.rmtree(os.path.join(d, "build"))
        say(run("ready", d).stdout == "0\n", "without its tables it is not ready")
        r = run("install", os.path.join(d, "cart.nds"), d)
        say(r.returncode == OK and run("ready", d).stdout == "1\n", "and the tables are made again without a dump")
        p = os.path.join(d, "romdata.recipe.tsv")
        t = open(p).read()
        total = t.split()[3]
        open(p, "w").write(t.replace(total, total[::-1], 1))
        say(run("ready", d).stdout == "0\n", "a new version with other tables: not ready")

    def refused():
        title("dumps that will not do")
        for what, b, code in (("an empty file", b"", NOT_NDS), ("100 bytes", data[:100], NOT_NDS), ("a photo", random.Random(2).randbytes(300000), NOT_NDS),
                              ("another DS game", patch(0, b"OTHER GAME\0\0ABCP"), OTHER_GAME), ("the American one", patch(0xF, b"E"), OTHER_REGION),
                              ("the Japanese one", patch(0xF, b"J"), OTHER_REGION), ("cut off at 10 MB", data[:10 << 20], SHORT),
                              ("one byte short of its end", data[:used - 1], SHORT), ("one bit in a file", patch(0xA00000, bytes([data[0xA00000] ^ 4])), CHANGED),
                              ("one bit in the program", patch(0x9000, bytes([data[0x9000] ^ 1])), CHANGED),
                              ("its last byte", patch(used - 1, bytes([data[used - 1] ^ 128])), CHANGED),
                              ("the list of names", patch(fnt + 100, b"\xff\xff"), CHANGED), ("the list of places", patch(fat + 900, b"\xff\xff\xff\xff"), CHANGED),
                              ("the list of names is said to be elsewhere", patch(0x40, struct.pack("<I", 0xFFFFFFF0)), CHANGED),
                              ("a length of nothing", patch(0x80, b"\0\0\0\0"), CHANGED)):
            d = folder("r")
            r = run("install", dump("r.nds", b), d)
            left = [f for f in os.listdir(d) if f != "romdata.recipe.tsv"]
            say(r.returncode == code and run("ready", d).stdout == "0\n" and not left, "%s: %s%s" % (what, r.stdout.split("|")[0].strip(), " LEFT " + str(left) if left else ""))
        d = folder("r")
        say(run("install", os.path.join(work, "nothing.nds"), d).returncode == READ, "a file that is not there")

    def trouble():
        title("a package that is not whole")
        for what, f, b in (("no recipe", "romdata.recipe.tsv", None), ("a recipe that ends early", "romdata.recipe.tsv", 0.5),
                           ("a recipe of nonsense", "romdata.recipe.tsv", b"# romdata-recipe v1 " + b"a" * 64 + b" 996155\n1\t2\tov999\t3\n")):
            d = folder("p")
            p = os.path.join(d, f)
            t = open(p, "rb").read()
            os.unlink(p)
            if b:
                open(p, "wb").write(b if isinstance(b, bytes) else t[:int(len(t) * b)])
            say(run("install", rom, d).returncode == PACKAGE and run("ready", d).stdout == "0\n", what)
        title("a disk that takes no more, a player who stops")
        for limit in (3 << 20, 100000):
            d = folder("p")
            if limit == 100000:
                shutil.copyfile(rom, os.path.join(d, "cart.nds"))
            r = subprocess.run(["bash", "-c", "trap '' XFSZ; ulimit -f %d; exec \"$@\"" % (limit // 1024), "-", exe, "install",
                                rom if limit != 100000 else os.path.join(d, "cart.nds"), d], capture_output=True, text=True)
            say(r.returncode == WRITE and run("ready", d).stdout == "0\n", "full after %d bytes: %s" % (limit, r.stdout.split("|")[0].strip()))
        d = folder("p")
        r = run("install", rom, d, "stop")
        say(r.returncode == STOPPED and run("ready", d).stdout == "0\n" and not os.path.exists(os.path.join(d, "cart.nds.new")), "stopped by the player")

    def power(k):
        rnd, states = random.Random(k), {}
        d = folder("c%d" % k)
        t0 = time.time()
        run("install", rom, d)
        whole = time.time() - t0
        for i in range(24):
            if i % 3 == 0:
                d = folder("c%d" % k)
            p = subprocess.Popen([exe, "install", rom, d], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            time.sleep(whole * (rnd.uniform(0, 1.1) if i % 2 else rnd.uniform(.6, 1.1)))   # the tables are made at the end
            p.kill()
            p.wait()
            ready = run("ready", d).stdout == "1\n"
            key = ("ready" if ready else "not ready", made_right(d) if ready else True)
            states[key] = states.get(key, 0) + 1
        title("the power goes at any moment")
        say(all(k[1] for k in states), "24 times: %s" % ", ".join("%s %d times%s" % (k[0], n, "" if k[1] else " AND WRONG") for k, n in sorted(states.items())))
        say(run("install", rom, d).returncode == OK and made_right(d), "and the next start puts everything right")

    def rotten():
        title("a cart.nds that went bad on the disk later")
        d, rnd = folder("b"), random.Random(5)
        run("install", rom, d)
        size, n = struct.unpack_from("<I", data, 0x44)[0], 0
        with open(os.path.join(d, "cart.nds"), "r+b") as f:
            for i in range(120):
                at = rnd.choice((0x40, fnt, fnt, fat, fat))
                at += rnd.randrange(0x44 if at == 0x40 else size if at == fnt else 17400)
                f.seek(at)
                was = f.read(4)
                f.seek(at)
                f.write(rnd.choice((b"\xff\xff\xff\xff", b"\0\0\0\0", rnd.randbytes(4))))
                f.flush()
                n += run("files", d, input="data/message/msg_data_spn.bin\n").returncode == 0
                f.seek(at)
                f.write(was)
                f.flush()
        say(n == 120, "120 ways of it, no crash")

    def part(f, *a):
        me = threading.get_ident()
        OUT[me] = []
        try:
            f(*a)
        except Exception as e:
            say(False, "%s: %r" % (f.__name__, e))
        return "\n".join(OUT.pop(me))
    with ThreadPoolExecutor(5) as ex:
        jobs = [ex.submit(part, f) for f in (good, refused, good_too, trouble, rotten)] + [ex.submit(part, power, k) for k in range(3)]
        for j in jobs:
            print(j.result(), flush=True)

    if len(sys.argv) <= 3:
        shutil.rmtree(work)
    print("ALL GREEN" if not bad else "%d BAD" % bad)
    return bad != 0


if __name__ == "__main__":
    sys.exit(main())
