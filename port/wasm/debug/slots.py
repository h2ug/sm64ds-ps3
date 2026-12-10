#!/usr/bin/env python3
"""Names and types behind the host's "call_indirect type mismatch at table slot N" lines.

usage (from the repo root):
    port/wasm/debug/slots.py SLOT...            the function in each slot, with its type
    port/wasm/debug/slots.py --log RUN.log      every slot a run's log mentions
A function pointer's value is slot + 0x0fffffff (wlink.py: --table-base); values of
0x10000000 and up are accepted too. Run the host with SM64_WASM_TRAP_MISMATCH=1 to stop
at the first mismatch with a backtrace (the caller, whose type the callee disagrees with)."""
import os
import re
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
import wpost  # noqa: E402
from wobj import sig_code, read_uleb  # noqa: E402

WASM = os.environ.get("SM64_WASM", "build-wasm/walk_window")


def table(m):
    """slot (as the host numbers it) -> function index"""
    out = {}
    for sid, b in m.sections:
        if sid != 9:
            continue
        n, p = read_uleb(b, 0)
        for _ in range(n):
            flags, p = read_uleb(b, p)
            if flags != 0:
                raise SystemExit("slots.py: element segment flags %d not handled" % flags)
            assert b[p] == 0x41
            base, shift = 0, 0
            p += 1
            while True:
                c = b[p]
                p += 1
                base |= (c & 0x7F) << shift
                shift += 7
                if not c & 0x80:
                    break
            assert b[p] == 0x0B
            p += 1
            k, p = read_uleb(b, p)
            for i in range(k):
                f, p = read_uleb(b, p)
                out[base + i - 0x0FFFFFFF] = f
    return out


def main():
    a = sys.argv[1:]
    if a[:1] == ["--log"]:
        slots = [int(x) for x in re.findall(r"table slot (\d+)", open(a[1], errors="replace").read())]
    else:
        slots = [int(x, 0) for x in a]
    slots = [s - 0x0FFFFFFF if s >= 0x10000000 else s for s in slots]
    m = wpost.Module(open(WASM, "rb").read())
    t = table(m)
    names = [m.names.get(t.get(s), "?") for s in slots]
    sdk = os.environ.get("PORT_WASI_SDK") or os.path.join(HERE, "..", "..", "..", "..", "tools", "wasi-sdk")
    dem = subprocess.run([os.path.join(sdk, "bin", "llvm-cxxfilt")], input="\n".join(names), capture_output=True,
                         text=True).stdout.split("\n")
    for s, n, d in zip(slots, names, dem):
        sig = sig_code(m.func_type(t[s])) if s in t else "-"
        print("%6d  %-12s %s%s" % (s, sig, n, "   " + d if d != n else ""))


if __name__ == "__main__":
    main()
