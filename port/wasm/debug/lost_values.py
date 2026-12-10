#!/usr/bin/env python3
"""Values that get lost because a call site and the function it reaches disagree.

usage (from the repo root, after a module and host build):  port/wasm/debug/lost_values.py

On x86 a call made with too few arguments or with a result nobody returns still moves
whatever the stack or EAX holds, and the port was written against that. On wasm the adapter
(port/wasm/tools/wpost.py) passes zero. Most such calls are harmless: the function ignores the
argument, or nobody looks at the result. This reads the C that wasm2c made, follows each value
and prints only the ones that matter:

  ARG     a function that uses an argument its caller left out
  RESULT  a result that is used although the function returns nothing

Constructors are fine: their adapter returns `this`. Calls through function pointers are not
covered here; the host names those while the game runs ("[host] call_indirect type mismatch",
verdict LOOK)."""
import glob
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(HERE, "..", "tools"))
import wpost  # noqa: E402

W2C = os.environ.get("SM64_W2C", "build-wasm/linux/w2c")
REPORT = os.environ.get("SM64_REPORT", "build-wasm/walk_window.link-report.txt")
HEAD = re.compile(r"^(?:static )?(?:void|u32|u64|f32|f64) w2c_sm64_(\w+)\(w2c_sm64\* instance(?:, \w+ var_p\d+)*\) \{")
CALL = re.compile(r"w2c_sm64_(\w+)\(instance((?:, var_\w+)*)\)")
STUB = "signature_mismatch:"


def unescape(s):
    return re.sub(r"0x([0-9A-F]{2})", lambda m: chr(int(m.group(1), 16)), s)


def read_functions():
    out = {}
    for f in glob.glob(os.path.join(W2C, "*.c")):
        cur = None
        for line in open(f, errors="replace"):
            m = HEAD.match(line)
            if m:
                cur = unescape(m.group(1))
                out[cur] = []
            elif line.startswith("}"):
                cur = None
            elif cur:
                out[cur].append(line.strip())
    return out


class Reader:
    def __init__(self, functions):
        self.fn = functions
        self.memo = {}

    def use_of(self, name, k):
        """How function `name` uses parameter k (text), or None. Follows it through calls."""
        key = (name, k)
        if key in self.memo:
            return self.memo[key]
        self.memo[key] = None
        body = self.fn.get(name)
        if body is None:
            return "no body: " + name
        held = {"var_p%d" % k}
        for st in (s.strip() for line in body for s in line.split(";")):
            m = re.match(r"^(var_\w+) = (var_\w+)$", st)
            if m:
                (held.add if m.group(2) in held else held.discard)(m.group(1))
                continue
            c = CALL.search(st)
            m = re.match(r"^(var_\w+) = (.*)$", st)
            if c:
                for j, a in enumerate(x.strip() for x in c.group(2).split(",")[1:]):
                    if a in held:
                        u = self.use_of(unescape(c.group(1)), j)
                        if u:
                            self.memo[key] = u
                            return u
            elif any(re.search(r"\b%s\b" % h, m.group(2) if m else st) for h in held):
                self.memo[key] = "%s: %s" % (name, st[:90])
                return self.memo[key]
            if m:
                held.discard(m.group(1))
        return None

    def results(self, wanted):
        """(callee, function, use) for every call of a wanted function whose result goes on;
        use is None when the function just returns it."""
        out = []
        for f, body in self.fn.items():
            if f.startswith(STUB):
                continue
            for i, line in enumerate(body):
                m = re.match(r"^(var_\w+) = w2c_sm64_(\w+)\(instance", line)
                if not m or not wanted(unescape(m.group(2))):
                    continue
                held = {m.group(1)}
                for s in (x.rstrip(";") for x in body[i + 1:i + 80]):
                    a = re.match(r"^(var_\w+) = (var_\w+)$", s)
                    if a:
                        (held.add if a.group(2) in held else held.discard)(a.group(1))
                        continue
                    r = re.match(r"^return (var_\w+)$", s)
                    if r:
                        if r.group(1) in held:
                            out.append((unescape(m.group(2)), f, None))
                        break
                    a = re.match(r"^(var_\w+) = (.*)$", s)
                    if any(re.search(r"\b%s\b" % h, a.group(2) if a else s) for h in held):
                        out.append((unescape(m.group(2)), f, s[:100]))
                        break
                    if a:
                        held.discard(a.group(1))
                    if not held:
                        break
        return out


def main():
    rows = re.findall(r"^(.+?)\tcaller (\S+) -> callee (\S+)$", open(REPORT).read(), re.M)
    if not rows:
        sys.exit("lost_values.py: no adapters in " + REPORT)
    rd = Reader(read_functions())

    few = [r for r in rows if len(r[1].split("_")[0]) < len(r[2].split("_")[0])]
    bad = 0
    for name, caller, callee in few:
        for k in range(len(caller.split("_")[0]), len(callee.split("_")[0])):
            u = rd.use_of(name, k)
            if u:
                bad += 1
                print("ARG     %s, argument %d (%s -> %s): %s" % (name, k, caller, callee, u))
                break

    lost = {r[0] for r in rows if r[2].endswith("_v") and not r[1].endswith("_v") and not wpost.is_xtor(r[0])}
    wanted = {STUB + n for n in lost}
    used, level, seen = 0, None, set()
    for depth in range(8):
        hits = rd.results((lambda n: re.sub(r"\.\d+$", "", n) in wanted) if level is None else (lambda n: n in level))
        for callee, f, use in hits:
            if use:
                used += 1
                print("RESULT  %s, used in %s: %s" % (callee.replace(STUB, ""), f, use))
        level = {f for _c, f, use in hits if not use} - seen
        seen |= level
        if not level:
            break
    print("%d functions are called with too few arguments, %d of them use a missing one" % (len(few), bad))
    print("%d functions lose a result, %d uses of one" % (len(lost), used))
    return 1 if bad or used else 0


if __name__ == "__main__":
    sys.exit(main())
