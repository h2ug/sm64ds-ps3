#!/usr/bin/env python3
"""mkpack.py ROOT OUT [FOLDER ...] -- the files below ROOT/FOLDER (default: extracted) in one file; the layout is in pack.h.
It holds the player's own game data: never to be shared."""
import os
import struct
import sys


def files(root, tops):
    found = []
    for top in tops:
        for d, _, names in os.walk(os.path.join(root, top), followlinks=True):
            found += [os.path.join(d, n) for n in names]
    named = sorted(((os.path.relpath(p, root).replace(os.sep, "/"), p) for p in found), key=lambda x: x[0].lower().encode())
    for a, b in zip(named, named[1:]):
        if a[0].lower() == b[0].lower():
            sys.exit("mkpack.py: %s and %s differ only in their capitals" % (a[0], b[0]))
    return named


def fresh(root, out, tops=("extracted",)):
    """out holds exactly these files as they are now"""
    if not os.path.exists(out):
        return False
    t = os.path.getmtime(out)
    named = files(root, tops)
    if any(os.path.getmtime(p) > t for _, p in named):
        return False
    with open(out, "rb") as f:
        h = f.read(28)
        if h[:8] != b"SM64PACK":
            return False
        ver, n, names, start, size = struct.unpack("<5I", h[8:])
        f.seek(28 + 12 * n)
        have = f.read(names).split(b"\0")[:-1]
    return ver == 1 and have == [k.encode() for k, _ in named] and size == sum(os.path.getsize(p) for _, p in named)


def make(root, out, tops=("extracted",)):
    named = files(root, tops)
    if not named:
        sys.exit("mkpack.py: no files in %s" % ", ".join(os.path.join(root, t) for t in tops))
    table, names, at = b"", b"", 0
    for name, path in named:
        table += struct.pack("<3I", len(names), at, os.path.getsize(path))
        names += name.encode() + b"\0"
        at += os.path.getsize(path)
    with open(out + ".new", "wb") as f:
        f.write(b"SM64PACK" + struct.pack("<5I", 1, len(named), len(names), 28 + len(table) + len(names), at) + table + names)
        for _, path in named:
            with open(path, "rb") as g:
                f.write(g.read())
        if f.tell() != 28 + len(table) + len(names) + at:
            sys.exit("mkpack.py: a file changed its size while it was read")
    os.replace(out + ".new", out)
    return len(named), at


def public_recipe(src, dst):
    """The recipe for romdata.bin (cart.c) as a package for everybody carries it: places and lengths. The build's own has a check
    sum for every piece as well. That of a piece of a few bytes gives the bytes away to whoever tries them all, and nobody needs
    them: the whole dump is checked before, and the whole table after, against the one in the first line."""
    with open(src) as f, open(dst, "w") as g:
        g.write(f.readline())
        for line in f:
            g.write("\t".join(line.rstrip("\n").split("\t")[:4]) + "\n")


if __name__ == "__main__":
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    print("%s: %d files, %d bytes" % ((sys.argv[2],) + make(sys.argv[1], sys.argv[2], tuple(sys.argv[3:]) or ("extracted",))))
