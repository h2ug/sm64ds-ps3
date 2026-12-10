#!/usr/bin/env python3
"""ps3_prof.py FILE [ELF] [--top N]: the samples of ps3_prof.c as a list of functions, a
thread at a time. ELF has to be the build that ran (default: build-wasm/ps3/obj/sm64ds.elf)."""
import argparse
import collections
import os

from ps3_names import REPO, Names


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("file")
    ap.add_argument("elf", nargs="?", default=os.path.join(REPO, "build-wasm", "ps3", "obj", "sm64ds.elf"))
    ap.add_argument("--top", type=int, default=40)
    a = ap.parse_args()
    names = Names(a.elf)
    thread, count = {}, collections.defaultdict(collections.Counter)
    for line in open(a.file):
        f = line.split()
        if f[0] == "thread":
            thread[int(f[1])] = " ".join(f[2:])
            continue
        n, t, guest, pc = int(f[0]), int(f[1]), int(f[2], 16), f[3]
        name = names(guest + 4) if guest else None
        count[t][name.rsplit("+0x", 1)[0] if name else "(RPCS3 or the kernel)"] += n
    for t in sorted(count):
        total = sum(count[t].values())
        print("== %s: %d samples" % (thread.get(t, t), total))
        for name, n in count[t].most_common(a.top):
            print("  %5.1f%%  %s" % (100 * n / total, name))


if __name__ == "__main__":
    main()
