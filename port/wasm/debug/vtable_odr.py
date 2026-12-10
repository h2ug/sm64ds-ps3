#!/usr/bin/env python3
"""Vtables that two objects define differently.

The port declares many classes more than once (the real header, cut-down shadows), and
-fforce-emit-vtables makes every file that sees one emit its vtable. The linker keeps one
of the copies, so if they differ, code can get a shadow's table. Reads the kept .ll files.

usage (from the repo root, after a build with PORT_WCC_KEEP_PP=1):
    port/wasm/debug/vtable_odr.py [build dir]
Exit status 1 if a vtable has two different bodies."""
import collections
import concurrent.futures
import os
import re
import sys

BUILD = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else "build-wasm")
DEF = re.compile(r'^@("?)(_ZTV[\w$.]+|\?\?_7[^"]+)\1 = (.*?)(?:constant|global) (.*)$')


def scan(path):
    out = []
    with open(path, encoding="latin-1") as f:
        for ln in f:
            if ln.startswith("@") and ("_ZTV" in ln[:8] or "??_7" in ln[:8]):
                m = DEF.match(ln)
                if m and "external" not in m.group(3).split() and "available_externally" not in m.group(3):
                    body = re.sub(r", (?:comdat|align|section)\b.*$", "", m.group(4))
                    out.append((m.group(2), m.group(3).split()[0] if m.group(3).split() else "", body))
            elif ln.startswith("define"):
                break
    return out


def entries(body):
    m = re.search(r"\{ ?(.*) ?\}$", body)
    return re.findall(r"ptr (@[\w$.\"?]+|null|inttoptr \([^)]*\))", m.group(1)) if m else [body]


def main():
    files = []
    for root, _d, names in os.walk(os.path.join(BUILD, "CMakeFiles")):
        files += [os.path.join(root, n) for n in names if n.endswith(".ll")]
    tabs = collections.defaultdict(lambda: collections.defaultdict(list))
    with concurrent.futures.ThreadPoolExecutor(16) as ex:
        for path, res in zip(files, ex.map(scan, files)):
            for name, link, body in res:
                tabs[name][body].append((link, re.sub(r"\.obj\.ll$", "", path.split("CMakeFiles/")[-1])))
    bad = {n: b for n, b in tabs.items() if len(b) > 1}
    print("%d files, %d vtables, %d defined in more than one way" % (len(files), len(tabs), len(bad)))
    for n in sorted(bad):
        print("\n" + n)
        for body, where in sorted(bad[n].items(), key=lambda kv: -len(kv[1])):
            e = entries(body)
            print("   %2d entries, %d files (%s): %s" % (len(e), len(where), where[0][0], ", ".join(w[-60:] for _l, w in where[:3])))
            print("        " + " ".join(e)[:700])
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
