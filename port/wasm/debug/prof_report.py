#!/usr/bin/env python3
"""prof_report.py LOG NAMES [TOP]

The "[prof]" lines of a console log (build.py --profile, host_ps3/prof.c) with names: NAMES is
the prof_names.txt of that build. Prints each window's time per picture and its busiest functions."""
import re, sys


def demangle(n):
    n = re.sub(r"^w2c_sm64_", "", n)
    return re.sub(r"0x([0-9A-F]{2})", lambda m: chr(int(m.group(1), 16)), n)


names = open(sys.argv[2]).read().split("\n")
top = int(sys.argv[3]) if len(sys.argv) > 3 else 45
window, rows = None, []
for line in open(sys.argv[1], errors="replace"):
    m = re.match(r"\[prof\] window (\S+): (\d+) pictures, (\d+) ticks, timebase (\d+)", line)
    if m:
        window, rows = (m[1], int(m[2]), int(m[3]), int(m[4])), []
        continue
    m = re.match(r"\[prof\] (\d+) (\d+) (\d+)$", line.strip())
    if m and window:
        rows.append((int(m[2]), int(m[3]), int(m[1])))
    elif line.startswith("[prof] end") and window:
        name, pictures, total, hz = window
        ms = lambda t: t * 1000.0 / hz / pictures
        print("== %s: %.2f ms a picture, %d pictures; listed below %.2f ms" % (name, ms(total), pictures, ms(sum(r[0] for r in rows))))
        for t, calls, i in sorted(rows, reverse=True)[:top]:
            what = "(before the first mark)" if i >= len(names) else demangle(names[i])
            print("%7.2f ms %9.0f calls  %s" % (ms(t), calls / pictures, what[:130]))
        window = None
