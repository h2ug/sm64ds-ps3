#!/usr/bin/env python3
"""What the bottom screen costs an SPU, without a PS3: spusim.py [--prof] [--like OTHER.elf] [--parts N] ELF|spu-folder JOB...
JOBs come from the game (debug/spucap.py). A folder is compiled first, as host_ps3/build.py does it. --like also runs the jobs with
another program and compares the pictures. --prof says where the cycles go, by function and by source line. See spusim.c.
    spusim.py --random N [--from F] ELF|spu-folder
N made-up screens, on all cores but two (SPUSIM_CORES), each held against the plain version (spusim_plain.c): the program's own test."""
import os, re, subprocess, sys, tempfile
from concurrent.futures import ThreadPoolExecutor
HERE = os.path.dirname(os.path.abspath(__file__))
DEV = os.environ.get("PS3DEV", os.path.expanduser("~/ps3dev")); BIN = DEV + "/spu/bin/spu-"
FX2 = set("a ai ah ahi sf sfi sfh sfhi addx sfx cg bg and andc andi andhi andbi or orc ori orhi orbi xor xori xorhi xorbi nor nand eqv selb il ilh ilhu ila iohl xsbh xshw xswd clz "
          "ceq ceqi ceqh ceqhi ceqb ceqbi cgt cgti cgth cgthi cgtb cgtbi clgt clgti clgth clgthi clgtb clgtbi heq heqi".split())
FX3 = set("shl shli shlh shlhi rot roti roth rothi rotm rotmi rothm rothmi rotma rotmai rotmah rotmahi".split())
BYTE = set("cntb sumb avgb absdb".split()); MUL = set("mpy mpyi mpyu mpyui mpyh mpya mpyhh mpyhhu mpys csflt cflts cuflt cfltu fi".split())
FP = set("fa fs fm fma fms fnms".split()); DP = set("dfa dfs dfm dfma dfms dfnms frds fesd".split())
STORE = set("stqd stqx stqr stqa".split()); BR = set("br bra brsl brasl brz brnz brhz brhnz bi bisl biz binz bihz bihnz".split())
def timing(op):
    """(pipe, cycles to the result)"""
    if op in FX2 or op == "nop": return 0, 2
    if op in FX3 or op in BYTE: return 0, 4
    if op in FP: return 0, 6
    if op in MUL: return 0, 7
    if op in DP: return 0, 13
    if op.startswith(("lq", "stq")) or op in ("rdch", "wrch", "rchcnt"): return 1, 6
    return 1, 4          # shuffles, branches, hints
def run(*a): return subprocess.run(a, check=True, capture_output=True, text=True).stdout
def table(elf, path):
    with open(path, "w") as f:
        for l in run(BIN + "objdump", "-d", "--no-show-raw-insn", elf).splitlines():
            m = re.match(r"\s+([0-9a-f]+):\t(\S+)\s*(.*)", l)
            if not m: continue
            pc, op, rest = m.groups(); rest = re.sub(r"\s*#.*| *<[^>]*>", "", rest).strip()
            p = [x.strip() for x in rest.split(",")] if rest else []
            rt = ra = rb = rc = -1; imm = imm2 = 0; dst = 255; src = []
            reg = lambda s: int(s[1:]) if re.fullmatch(r"\$\d+", s) else {"$sp": 1, "$lr": 0}[s]
            mem = re.fullmatch(r"(-?\d+)\((\$\w+)\)", p[-1]) if p else None
            if op in ("hbrr", "hbra"): imm, imm2 = int(p[0], 16), int(p[1], 16)
            elif op in ("hbr", "hbrp"): imm, ra = int(p[0], 16), reg(p[1]); src = [ra] if op == "hbr" else []
            elif op in ("nop", "lnop", "sync", "dsync", "stop", "stopd", "rdch", "wrch", "rchcnt"): pass
            elif op in ("br", "bra"): imm = int(p[0], 16)
            elif op in ("brsl", "brasl"): rt, imm = reg(p[0]), int(p[1], 16); dst = rt
            elif op in ("brz", "brnz", "brhz", "brhnz"): rt, imm = reg(p[0]), int(p[1], 16); src = [rt]
            elif op == "bi": ra = reg(p[0]); src = [ra]
            elif op == "bisl": rt, ra = reg(p[0]), reg(p[1]); src, dst = [ra], rt
            elif op in ("biz", "binz", "bihz", "bihnz"): rt, ra = reg(p[0]), reg(p[1]); src = [rt, ra]
            elif op in ("lqr", "lqa", "stqr", "stqa"): rt, imm = reg(p[0]), int(p[1], 16); src, dst = ([rt], 255) if op in STORE else ([], rt)
            elif mem: rt, imm, ra = reg(p[0]), int(mem.group(1)), reg(mem.group(2)); src, dst = ([ra, rt], 255) if op in STORE else ([ra], rt)
            else:
                r = [reg(x) for x in p if x.startswith("$")]; n = [x for x in p if not x.startswith("$")]
                rt = r[0]; ra = r[1] if len(r) > 1 else -1; rb = r[2] if len(r) > 2 else -1; rc = r[3] if len(r) > 3 else -1
                imm = int(n[0], 0) if n else 0; src = r[1:]; dst = rt
                if op in STORE or op in ("addx", "sfx", "iohl"): src = r[1:] + [rt]
                if op in STORE: dst = 255
                if op in ("heq", "heqi"): src, dst, ra, rb = r[-1:] if op == "heqi" else r[-2:], 255, r[-1] if op == "heqi" else r[-2], r[-1]
            pipe, lat = timing(op); s = (src + [0] * 4)[:4]
            f.write(" ".join(map(str, [pc, op, pipe, lat, dst, len(src), *s, rt, ra, rb, rc, imm, imm2])) + "\n")
def build(folder, out):
    srcs = sorted(os.path.join(folder, f) for f in os.listdir(folder) if f.endswith(".c"))
    run(BIN + "gcc", "-O3", "-g", "-Wall", "-ffp-contract=off", "-ffunction-sections", "-I" + folder, "-I" + DEV + "/spu/include", "-o", out, *srcs, "-Wl,--gc-sections")
def ready(elf, tmp, tag):
    t, im, out = (os.path.join(tmp, tag + x) for x in (".tab", ".bin", ".out")); table(elf, t); run(BIN + "objcopy", "-O", "binary", "-R", ".comment", elf, im)
    with open(im, "ab") as f: f.write(b"\0" * (0x40000 - f.tell()))
    sym = {l.split()[2]: l.split()[0] for l in run(BIN + "nm", elf).splitlines() if len(l.split()) == 3}
    exe = os.path.join(tmp, "spusim")
    if not os.path.exists(exe): run("gcc", "-O3", "-march=native", "-w", "-I" + HERE + "/../host_ps3/spu", "-o", exe, HERE + "/spusim.c", HERE + "/spusim_plain.c")
    return [exe, t, im, *(sym.get(n, "ffffffff") for n in ("sub_run", "dma_get", "dma_put", "dma_put_start", "dma_put_end"))], out, sym
def sim(elf, jobs, tmp, tag, parts, prof=""):
    cmd, out, sym = ready(elf, tmp, tag)
    p = subprocess.run([*cmd, str(parts), out, *jobs], capture_output=True, text=True, env=dict(os.environ, **({"SPUSIM_PROF": prof} if prof else {})))
    if p.returncode: raise SystemExit(p.stdout + p.stderr)
    return p.stdout, open(out, "rb").read(), sym
def made_up(elf, tmp, first, n):
    cmd, out, _ = ready(elf, tmp, "r"); cores = int(os.environ.get("SPUSIM_CORES", max(1, (os.cpu_count() or 3) - 2))); step = max(1, min(100, -(-n // cores)))
    def part(f): p = subprocess.run([*cmd, "5", "-", "random", str(f), str(min(step, first + n - f))], capture_output=True, text=True); return p.returncode, p.stdout + p.stderr
    with ThreadPoolExecutor(cores) as ex: got = list(ex.map(part, range(first, first + n, step)))
    wrong = [t for c, t in got if c]; seen = [list(map(int, re.findall(r"\d+", t[t.rindex("screens "):]))) for _, t in got if "screens " in t]
    for t in wrong[:4]: print(t, end="")
    tot = [sum(x) for x in zip(*[s[2:-1] for s in seen])]; names = "differ, without effects, with sprites, with two turned layers of extended palettes, layers off, text, affine, extended, bitmap, direct".split(", ")
    print("%d screens of %d ran: %s; deepest stack %d bytes" % (sum(s[1] - s[0] + 1 for s in seen), n, ", ".join("%d %s" % x for x in zip(tot, names)), max(s[-1] for s in seen) if seen else 0))
    return 1 if wrong else 0
def main():
    a = sys.argv[1:]; prof = like = False; parts = 5; rand = 0; first = 0
    while a and a[0].startswith("--"):
        o = a.pop(0)
        if o == "--prof": prof = True
        elif o == "--like": like = a.pop(0)
        elif o == "--parts": parts = int(a.pop(0))
        elif o == "--random": rand = int(a.pop(0))
        elif o == "--from": first = int(a.pop(0))
    with tempfile.TemporaryDirectory() as tmp:
        def elf_of(x, tag):
            if not os.path.isdir(x): return x
            build(x, os.path.join(tmp, tag + ".elf")); return os.path.join(tmp, tag + ".elf")
        if rand: return made_up(elf_of(a[0], "new"), tmp, first, rand)
        elf, jobs = elf_of(a[0], "new"), a[1:]; pf = os.path.join(tmp, "prof")
        txt, pic, sym = sim(elf, jobs, tmp, "a", parts, pf if prof else ""); print(txt, end="")
        if like:
            txt2, pic2, _ = sim(elf_of(like, "old"), jobs, tmp, "b", parts); print("--- the other program"); print(txt2, end="")
            bad = [os.path.basename(j) for i, j in enumerate(jobs) if pic[i * 196608:(i + 1) * 196608] != pic2[i * 196608:(i + 1) * 196608]]
            print("--- pictures: %d of %d the same%s" % (len(jobs) - len(bad), len(jobs), ": not " + " ".join(bad) if bad else ""))
        if prof:
            fs = sorted((int(v, 16), k) for k, v in sym.items() if not k.startswith(("_end", "__bss")) ); at = {}; ln = {}; rows = [(int(x, 16), int(y)) for x, y in (l.split() for l in open(pf))]; tot = sum(y for _, y in rows)
            where = run(BIN + "addr2line", "-e", elf, *["%x" % x for x, _ in rows]).splitlines()
            for (x, y), w in zip(rows, where):
                f = [k for v, k in fs if v <= x][-1]; at[f] = at.get(f, 0) + y; w = os.path.basename(w.split(" ")[0]); ln[w] = ln.get(w, 0) + y
            print("--- by function: " + ", ".join("%s %.0f%%" % (k, 100 * v / tot) for k, v in sorted(at.items(), key=lambda q: -q[1])[:10]))
            print("--- by line:"); [print("%5.1f%%  %s" % (100 * v / tot, k)) for k, v in sorted(ln.items(), key=lambda q: -q[1])[:40]]
sys.exit(main())
