#!/usr/bin/env python3
"""romscan.py [--known LIST] ROM.nds FILE... -- is there a piece of the cartridge in these files? romscan.c does the looking.
The cartridge's parts: every file as it is, and unpacked where it is packed (LZ10, alone or in an archive), and its programs
(ARM9, ARM7, overlays) unpacked. Prints what was found, the longest stretch first; exit 1 if anything was. --known LIST
(romscan_known.tsv): names of files, and the number tables listed there, are counted and not printed."""
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "..", "tools", "portable_kit"))
import extract_assets as kit  # noqa: E402


def lz10(d):
    """None: it is not packed that way"""
    if d[:4] == b"LZ77":
        d = d[4:]
    if len(d) < 8 or d[0] != 0x10:
        return None
    size, out, at = d[1] | d[2] << 8 | d[3] << 16, bytearray(), 4
    if not size:
        return None
    try:
        while len(out) < size:
            flags = d[at]
            at += 1
            for bit in range(7, -1, -1):
                if len(out) >= size:
                    break
                if flags >> bit & 1:
                    n, back = (d[at] >> 4) + 3, ((d[at] & 15) << 8 | d[at + 1]) + 1
                    at += 2
                    if back > len(out):
                        return None
                    if back >= n:
                        out += out[-back:len(out) - back + n]
                    else:
                        for _ in range(n):
                            out.append(out[-back])
                else:
                    out.append(d[at])
                    at += 1
    except IndexError:
        return None
    return bytes(out[:size]) if at >= len(d) - 16 else None


def narc(d):
    """the files of an archive"""
    if d[:4] != b"NARC":
        return
    at, table, image = 16, None, None
    while at + 8 <= len(d):
        kind, size = d[at:at + 4], struct.unpack_from("<I", d, at + 4)[0]
        if kind == b"BTAF":
            n = struct.unpack_from("<H", d, at + 8)[0]
            table = [struct.unpack_from("<II", d, at + 12 + 8 * i) for i in range(n)]
        if kind == b"GMIF":
            image = at + 8
        at += size or len(d)
    for i, (a, b) in enumerate(table or ()):
        yield i, d[image + a:image + b]


def parts(rom):
    d = open(rom, "rb").read()
    u32 = lambda o: struct.unpack_from("<I", d, o)[0]
    fat, ovt = u32(0x48), u32(0x50)
    at = lambda i: d[u32(fat + 8 * i):u32(fat + 8 * i + 4)]
    yield "arm9", kit.expand_blz(d[u32(0x20):u32(0x20) + u32(0x2C)])
    yield "arm7", d[u32(0x30):u32(0x30) + u32(0x3C)]
    yield "header", d[:0x200]
    yield "banner", d[u32(0x68):u32(0x68) + 0x840]
    yield "file names", d[u32(0x40):u32(0x40) + u32(0x44)]
    yield "file places", d[fat:fat + u32(0x4C)]
    yield "overlay table", d[ovt:ovt + u32(0x54)]
    overlays = set()
    for i in range(u32(0x54) // 32):
        e = ovt + 32 * i
        overlays.add(u32(e + 24))
        b = at(u32(e + 24))
        yield "ov%03d" % u32(e), kit.expand_blz(b) if d[e + 31] & 1 else b
    for i in range(u32(0x4C) // 8):
        if i in overlays:
            continue
        b = at(i)
        yield "file %d" % i, b
        more = lz10(b)
        if more:
            yield "file %d, unpacked" % i, more
        for k, m in narc(more or b):
            y = lz10(m)
            if y:
                yield "file %d, %d in it, unpacked" % (i, k), y


def unknown(found, known):
    """the lines that are neither a name of a file nor a table in the list"""
    listed = {}
    for l in open(known):
        if not l.startswith("#"):
            part, a, b = l.split("\t")[:3]
            listed.setdefault(part, []).append((int(a, 16), int(b, 16)))
    names = tables = 0
    left = []
    for l in found:
        n, path, at, part, where = l.split("\t")[:5]
        n, at, frm = int(n), int(at, 16), int(where.split()[0], 16)
        with open(path, "rb") as f:
            f.seek(at)
            b = f.read(n)
        n -= len(b) - len(b.rstrip(b"\0"))        # zeros around it are nobody's
        frm += len(b) - len(b.lstrip(b"\0"))
        n -= len(b) - len(b.lstrip(b"\0"))
        if re.fullmatch(rb"[A-Za-z0-9_.\-/ \0]*", b):
            names += n
        elif " " not in where and any(a <= frm and frm + n <= z for a, z in listed.get(part, ())):
            tables += n
        else:
            left.append(l)
    print("names of files: %d bytes; number tables of the decompiled source: %d bytes; anything else: %d stretches" % (names, tables, len(left)), file=sys.stderr)
    return left


def main():
    args = sys.argv[1:]
    known = args.pop(args.index("--known") + 1) if "--known" in args else None
    if known:
        args.remove("--known")
    rom, files = args[0], args[1:]
    work = tempfile.mkdtemp(prefix="romscan.")
    try:
        exe = os.path.join(work, "romscan")
        subprocess.run(["gcc", "-O2", "-Wall", "-o", exe, os.path.join(HERE, "romscan.c")], check=True)
        with open(os.path.join(work, "list"), "w") as f:
            for i, (name, b) in enumerate(parts(rom)):
                p = os.path.join(work, "%d" % i)
                with open(p, "wb") as g:
                    g.write(b)
                f.write("%s\t%s\n" % (name, p))
        r = subprocess.run([exe, os.path.join(work, "list")] + files, stdout=subprocess.PIPE, text=True)
        if r.returncode > 1 or r.returncode < 0:
            return r.returncode
        left = r.stdout.splitlines()
        if known:
            left = unknown(left, known)
        print("".join(l + "\n" for l in left), end="")
        return 1 if left else 0
    finally:
        shutil.rmtree(work)


if __name__ == "__main__":
    sys.exit(main())
