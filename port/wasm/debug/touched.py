#!/usr/bin/env python3
"""touched.py PID: which parts of the module's 256 MB linear memory a running sm64ds-linux has touched.
Reads /proc/PID/maps (the 8 GB wasm reservation) and /proc/PID/pagemap (present or swapped bits)."""
import os, re, struct, sys
pid = int(sys.argv[1])
gran = int(sys.argv[2], 0) if len(sys.argv) > 2 else 0x10000
base = None
maps = [l.split() for l in open(f"/proc/{pid}/maps")]
for i, m in enumerate(maps):
    a, b = [int(x, 16) for x in m[0].split("-")]
    if b - a == 0x10000000 and m[1].startswith("rw"):
        base = a
if base is None:
    sys.exit("no 256 MB region")
pages = 0x10000000 // 4096
with open(f"/proc/{pid}/pagemap", "rb") as f:
    f.seek(base // 4096 * 8)
    raw = f.read(pages * 8)
ent = struct.unpack(f"<{pages}Q", raw)
hit = [i for i, e in enumerate(ent) if e >> 62]
step = gran // 4096
blocks = sorted({i // step for i in hit})
runs = []
for b in blocks:
    if runs and runs[-1][1] == b:
        runs[-1][1] = b + 1
    else:
        runs.append([b, b + 1])
print(f"4K pages touched: {len(hit)} = {len(hit)*4096/1048576:.1f} MB; in {gran//1024}K blocks: {len(blocks)*gran/1048576:.1f} MB")
for a, b in runs:
    n = sum(1 for i in hit if a * step <= i < b * step)
    print(f"  0x{a*gran:08x}-0x{b*gran:08x}  {(b-a)*gran/1048576:7.2f} MB   ({n*4/1024:.2f} MB touched)")
