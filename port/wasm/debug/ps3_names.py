#!/usr/bin/env python3
"""ps3_names.py LOG [ELF]: a log of the PS3 program with names beside the code addresses.

The PS3 host writes places in the code as bare addresses (0x00123456), and so does RPCS3
in its own log. This prints LOG with function+offset after each one, and file:line where
the code is ours and not generated. ELF (default: build-wasm/ps3/obj/sm64ds.elf) has to be the
build that wrote the log."""
import bisect
import os
import re
import subprocess
import sys

REPO = os.path.abspath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", ".."))
PPU = os.path.join(os.environ.get("PS3DEV") or os.path.expanduser("~/ps3dev"), "ppu", "bin", "ppu-")
ADDR = re.compile(r"\b0x(0{0,10}[0-9a-fA-F]{5,8})\b")
ESCAPE = re.compile(r"0x([0-9A-F]{2})")


class Names:
    def __init__(self, elf):
        self.elf, self.seen = elf, {}
        rows = []
        # a function's own symbol names its descriptor; --synthetic adds ".name" for the code itself
        for line in subprocess.run([PPU + "nm", "--synthetic", "-n", elf], capture_output=True, text=True,
                                   check=True).stdout.splitlines():
            f = line.split()
            if len(f) == 3 and f[1] in "Tt" and f[2].startswith("."):
                rows.append((int(f[0], 16), f[2][1:]))
        rows.sort()
        self.at, self.name = [r[0] for r in rows], [r[1] for r in rows]
        for line in subprocess.run([PPU + "size", "-A", elf], capture_output=True, text=True).stdout.splitlines():
            f = line.split()
            if f and f[0] == ".text":
                self.lo, self.hi = int(f[2]), int(f[2]) + int(f[1])

    def __call__(self, a):
        if not self.lo <= a < self.hi:
            return None
        if a not in self.seen:
            # a return address can be the first one after a function that never returns
            i = bisect.bisect_right(self.at, a - 4) - 1
            name = self.name[i]
            text = ESCAPE.sub(lambda m: chr(int(m.group(1), 16)), re.sub(r"^(wrap_)?w2c_sm64_", "", name))
            text += "+0x%x" % (a - self.at[i])
            if not name.startswith(("w2c_", "wrap_w2c_")):
                where = subprocess.run([PPU + "addr2line", "-e", self.elf, "0x%x" % (a - 4)], capture_output=True,
                                       text=True).stdout.split()
                if where and not where[0].startswith("?"):
                    text += " " + os.path.basename(where[0])
            self.seen[a] = text
        return self.seen[a]


def main():
    if len(sys.argv) not in (2, 3):
        sys.exit(__doc__)
    names = Names(sys.argv[2] if len(sys.argv) == 3 else os.path.join(REPO, "build-wasm", "ps3", "obj", "sm64ds.elf"))

    def put(m):
        n = names(int(m.group(1), 16))
        return m.group(0) + (" <%s>" % n if n else "")
    with open(sys.argv[1], errors="replace") as f:
        for line in f:
            sys.stdout.write(ADDR.sub(put, line))


if __name__ == "__main__":
    try:
        main()
    except BrokenPipeError:
        os.dup2(os.open(os.devnull, os.O_WRONLY), 1)
