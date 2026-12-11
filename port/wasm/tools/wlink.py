"""Link step for the wasm32 build: honour the port's MSVC linker directives, then wasm-ld.

The Windows build leans on ~9,400 `/alternatename:A=B` directives ("if A is unresolved,
use B") and a few `/INCLUDE:` roots. wasm-ld has neither, so before linking we:

  1. gather every directive (object sidecars, archive sidecars, command line),
  2. list what every input defines and leaves undefined (wobj.py),
  3. map each unresolved symbol to a target:
       a. its own /alternatename (names undecorated: x86 `_c`, `@fast@N`, `_std@N`),
       b. an MSVC-mangled /alternatename whose demangled signature equals the
          unresolved Itanium name's demangled signature (clang emits Itanium names),
       c. a C++ reference to a free function that the decomp defines with C linkage
          (`_Z4funcv` -> `func`),
       d. a member-pointer variable (`__pmf_X`, marked by wir.py) to the Windows alias of
          the C++-decorated X, or to the flat X where Windows has no such alias,
  4. rename the unresolved references inside the objects (copies; archives are rebuilt);
     a rename onto a name the object already uses merges the two symbols, or -- for a
     function seen there with another signature -- goes through a generated forwarder,
  5. link; functions still unresolved become imports (--allow-undefined) so the host
     can trap with a name, unresolved DATA gets zero-filled stand-ins,
  6. post-link (wpost.py): wasm-ld's signature-mismatch stubs become adapters,
and everything is written to <output>.link-report.txt.

MSVC-mangled names are demangled with llvm-undname (not in wasi-sdk: taken from
$PORT_LLVM_UNDNAME, PATH or a system LLVM install).
"""
import glob
import os
import re
import shutil
import subprocess
import sys
import tempfile

import wir
import wobj
import wpost

HERE = os.path.dirname(os.path.abspath(__file__))


def undecorate(s):
    s = s.strip()
    if not s or s.startswith("?"):
        return None
    if s.startswith("@"):
        m = re.match(r"@(.+)@\d+$", s)
        return m.group(1) if m else s[1:]
    if s.startswith("_"):
        t = s[1:]
        m = re.match(r"(.+)@\d+$", t)
        return m.group(1) if m else t
    return s


FLAT = "__flat"   # wcc.py flat_rename: `_Z...` spelled in source -> `__flat_Z...`


def flat(name):
    """A plain (non-MSVC-mangled) name from a directive: `_Z...` there is a flat name."""
    return FLAT + name if name.startswith("_Z") else name


def is_flat(name):
    return name.startswith(FLAT + "_Z")


def unflat(name):
    return name[len(FLAT):] if is_flat(name) else name


def msvc_vftable(name):
    """??_7B@A@@6B@ (A::B's complete-object vftable) -> its Itanium vtable symbol. MSVC's
    symbol is the address of slot 0; Itanium's starts with offset-to-top and the typeinfo
    pointer, so the same address is _ZTV... + 8 on wasm32 (the caller adds it)."""
    m = re.match(r"\?\?_7((?:[A-Za-z_][A-Za-z0-9_]*@)+)@6B@$", name)
    if not m:
        return None
    parts = [p for p in m.group(1).split("@") if p][::-1]
    enc = "".join("%d%s" % (len(p), p) for p in parts)
    return "_ZTV" + (enc if len(parts) == 1 else "N" + enc + "E")


VFTABLE_ADDEND = 8

# defined by wasm-ld itself when referenced
LINKER_DEFINED = {"__dso_handle", "__data_end", "__heap_base", "__heap_end", "__global_base",
                  "__stack_low", "__stack_high", "__memory_base", "__table_base", "__tls_base",
                  "__wasm_first_page_end"}


def msvc_data_name(lhs):
    """?b@A@@2... / ?b@@3... (a variable: storage class digit 0-4 after the scope) -> A::b."""
    m = re.match(r"\?([A-Za-z_][A-Za-z0-9_]*)@((?:[A-Za-z_][A-Za-z0-9_]*@)*)@[0-4]", lhs)
    if not m:
        return None
    parts = [m.group(1)] + [p for p in m.group(2).split("@") if p]
    return "::".join(reversed(parts))


# clang's own segment names that happen to contain '$' (lambdas): not MSVC groups
NOT_GROUPED = (".bss.", ".data.", ".rodata.", ".tdata.", ".tbss.", ".text.", ".init_array")


def grouped_sections(objs):
    """MSVC lays out sections named group$suffix contiguously, sorted by suffix (the port
    packs DS memory bands that way: .dsstate$..., and bracket pairs such as sinit$X$a/$z).
    Returns every such name in that order."""
    names = set()
    for o in objs.values():
        for n, _al, _fl in o.segments():
            if "$" in n and not n.startswith(NOT_GROUPED):
                names.add(n)
    return sorted(names, key=lambda n: tuple(n.split("$", 1)))


def parse_directives(lines):
    alias = {}      # undecorated LHS -> raw RHS
    msvc_alias = {}  # raw MSVC LHS -> raw RHS
    includes = set()
    for line in lines:
        for d in re.findall(r"/[A-Za-z]+:[^\s]+", line):
            key, val = d[1:].split(":", 1)
            k = key.lower()
            if k == "alternatename" and "=" in val:
                lhs, rhs = val.split("=", 1)
                rhs = rhs.rstrip(",.`")
                if lhs.startswith("?"):
                    msvc_alias.setdefault(lhs, rhs)
                else:
                    u = undecorate(lhs)
                    if u:
                        alias.setdefault(flat(u), rhs)
            elif k == "include":
                u = undecorate(val) if not val.startswith("?") else None
                if u:
                    includes.add(flat(u))
    return alias, msvc_alias, includes


def find_undname(sdk):
    cands = [os.environ.get("PORT_LLVM_UNDNAME"), os.path.join(sdk, "bin", "llvm-undname"),
             shutil.which("llvm-undname")]
    cands += sorted(glob.glob("/usr/lib/llvm-*/bin/llvm-undname"), reverse=True)
    cands += sorted(glob.glob("/usr/bin/llvm-undname-*"), reverse=True)
    for c in cands:
        if c and os.path.isfile(c) and os.access(c, os.X_OK):
            return c
    return None


def demangle_many(sdk, names):
    names = list(names)
    out = {}
    itanium = [n for n in names if not n.startswith("?")]
    msvc = [n for n in names if n.startswith("?")]
    if itanium:
        filt = os.path.join(sdk, "bin", "llvm-cxxfilt")
        p = subprocess.run([filt], input="\n".join(itanium) + "\n", capture_output=True, text=True)
        lines = p.stdout.split("\n")
        for i, n in enumerate(itanium):
            out[n] = lines[i] if i < len(lines) else n
    if msvc:
        tool = find_undname(sdk)
        if not tool:
            sys.stderr.write("wlink: llvm-undname not found (set PORT_LLVM_UNDNAME); "
                             "MSVC-mangled /alternatename directives cannot be matched\n")
        else:
            # llvm-undname echoes each input line, then the demangled text (or an error), then a blank line
            p = subprocess.run([tool], input="\n".join(msvc) + "\n", capture_output=True, text=True)
            lines = p.stdout.split("\n")
            i = 0
            for n in msvc:
                while i < len(lines) and lines[i] != n:
                    i += 1
                if i + 1 >= len(lines):
                    break
                d = lines[i + 1]
                if d and not d.startswith("error"):
                    out[n] = d
                i += 2
    return out


_QUAL = re.compile(r"^(public|private|protected): ")


def norm_sig(dem):
    """Normalise a demangled name (MSVC or Itanium) to 'qual::name(params)[const]'."""
    s = dem.strip()
    s = _QUAL.sub("", s)
    for w in ("static ", "virtual "):
        if s.startswith(w):
            s = s[len(w):]
    s = re.sub(r"\b__(cdecl|thiscall|stdcall|fastcall|vectorcall|clrcall)\b\s*", "", s)
    s = re.sub(r"\b(struct|class|enum|union) ", "", s)
    s = s.replace("__int64", "long long").replace("__ptr32", "")
    s = s.replace("`anonymous namespace'", "(anonymous namespace)")
    s = re.sub(r"\s+([*&])", r"\1", s)
    s = re.sub(r"\(\s*void\s*\)", "()", s)
    s = re.sub(r"\s+", " ", s).strip()
    s = re.sub(r">\s+>", ">>", s)
    # MSVC mangles a pointer parameter's own const (`char *const`); Itanium does not
    s = re.sub(r"([*&])\s*const(?=\s*[,)])", r"\1", s)
    # strip the return type: find the parameter list (last top-level paren group)
    if s.endswith(")") or s.endswith(") const"):
        tail = " const" if s.endswith(") const") else ""
        body = s[: len(s) - len(tail)]
        depth = 0
        i = len(body) - 1
        while i >= 0:
            c = body[i]
            if c == ")":
                depth += 1
            elif c == "(":
                depth -= 1
                if depth == 0:
                    break
            i -= 1
        params = body[i:]
        head = body[:i]
        # name = last space-separated token at template depth 0
        depth = 0
        j = len(head) - 1
        while j >= 0:
            c = head[j]
            if c == ">":
                depth += 1
            elif c == "<":
                depth -= 1
            elif c == " " and depth == 0:
                break
            j -= 1
        name = head[j + 1:]
        return name + params + tail
    # data symbol: 'type name' -> name
    return s.split(" ")[-1]


def split_scope(name):
    out, depth, cur = [], 0, ""
    i = 0
    while i < len(name):
        c = name[i]
        if c == "<":
            depth += 1
        elif c == ">":
            depth -= 1
        if depth == 0 and name.startswith("::", i):
            out.append(cur)
            cur = ""
            i += 2
            continue
        cur += c
        i += 1
    out.append(cur)
    return out


_IT_XTOR = re.compile(r"(C[1-5]|D[0-5])(?=E|I|B)")


def xtor_tag(mangled, sig):
    """'#C1'/'#D0'/... for constructor/destructor symbols, '' otherwise. The demangled
    text of D0/D1/D2 (and C1/C2) is identical, and binding a complete-object destructor
    to the deleting one would free the object."""
    if mangled.startswith("??0"):
        return "#C1"
    if mangled.startswith("??1"):
        return "#D1"
    if not mangled.startswith("_Z"):
        return ""
    parts = [re.sub(r"<.*>$", "", x) for x in split_scope(sig.split("(")[0])]
    if len(parts) < 2 or parts[-1] not in (parts[-2], "~" + parts[-2]):
        return ""
    m = _IT_XTOR.search(mangled)
    return "#" + m.group(1) if m else ""


# a base-object variant stands in for the complete-object one (no virtual bases here)
XTOR_EQUIV = {"#D1": ("#D2",), "#D2": ("#D1",), "#C1": ("#C2",), "#C2": ("#C1",)}


def xtor_twins(mangled):
    """Itanium C1<->C2, D1<->D2 spellings of a constructor/destructor symbol. clang never
    emits the complete-object variant of an inline structor (calls to it are rewritten to
    the base-object one), but the port's shadow classes still name it."""
    m = _IT_XTOR.search(mangled)
    if not m:
        return []
    v = m.group(1)
    alt = {"C1": "C2", "C2": "C1", "D1": "D2", "D2": "D1"}.get(v)
    return [mangled[:m.start()] + alt + mangled[m.end():]] if alt else []


ITANIUM_FREE = re.compile(r"^_Z(\d+)([A-Za-z_][A-Za-z0-9_]*)")


def itanium_free_base(sym):
    m = ITANIUM_FREE.match(sym)
    if not m:
        return None
    n = int(m.group(1))
    rest = sym[len("_Z") + len(m.group(1)):]
    if len(rest) < n:
        return None
    return rest[:n]


# C++ runtime names: where the SDK's libc++/libc++abi define one, the library's wins
CXX_RUNTIME = ("_ZSt", "_ZNSt", "_ZNKSt", "__cxa_", "__gxx_", "_ZTISt", "_ZTSSt", "_ZTVSt",
               "_ZTIN10__cxxabiv", "_ZTVN10__cxxabiv")


def lib_symbols(sdk, cache_dir):
    """{name: True if strongly defined} for everything the SDK's libraries define (cached)."""
    sysroot = os.path.join(sdk, "share", "wasi-sysroot", "lib", "wasm32-wasip1")
    libs = sorted(glob.glob(os.path.join(sysroot, "*.a")) + glob.glob(os.path.join(sysroot, "noeh", "*.a"))
                  + glob.glob(os.path.join(sdk, "lib", "clang", "*", "lib", "*", "*.a")))
    stamp = repr([(l, os.path.getmtime(l)) for l in libs])
    cache = os.path.join(cache_dir, ".wlink-libsyms.txt")
    if os.path.isfile(cache):
        with open(cache, encoding="utf-8") as f:
            if f.readline().rstrip("\n") == stamp:
                out = {}
                for ln in f:
                    n, k = ln.rstrip("\n").rsplit(" ", 1)
                    out[n] = k == "S"
                return out
    nm = os.path.join(sdk, "bin", "llvm-nm")
    out = {}
    for lib in libs:
        r = subprocess.run([nm, "-P", "--defined-only", "--extern-only", lib], capture_output=True, text=True)
        for ln in r.stdout.splitlines():
            f = ln.split()
            if len(f) < 2 or ln.endswith(":"):
                continue
            strong = f[1] in "TDBRC"
            out[f[0]] = out.get(f[0], False) or strong
    with open(cache, "w", encoding="utf-8") as f:
        f.write(stamp + "\n")
        for n, k in sorted(out.items()):
            f.write("%s %s\n" % (n, "S" if k else "W"))
    return out


def is_game_src(path):
    q = path.replace("\\", "/")
    return "/decomp/src/" in q or "/host-src/src/" in q


def scan(paths):
    """path -> WasmObject for plain objects; archives are extracted by the caller."""
    objs = {}
    for p in paths:
        with open(p, "rb") as f:
            data = f.read()
        try:
            objs[p] = wobj.WasmObject(data)
        except Exception as e:  # not a wasm object (e.g. linker script) -> ignore
            sys.stderr.write("wlink: skipping %s (%s)\n" % (p, e))
    return objs


def link(drv, target_flags, args, cmdline_directives, verbose=False):
    sdk = os.environ.get("PORT_WASI_SDK") or os.path.abspath(os.path.join(HERE, "..", "..", "..", "..", "tools", "wasi-sdk"))
    out = None
    inputs = []   # (index in args, path, kind)
    for i, a in enumerate(args):
        if a == "-o" and i + 1 < len(args):
            out = args[i + 1]
    for i, a in enumerate(args):
        if i > 0 and args[i - 1] == "-o":
            continue
        if a.startswith("-"):
            continue
        if a.endswith((".o", ".obj")) and os.path.isfile(a):
            inputs.append((i, a, "obj"))
        elif a.endswith((".a", ".lib")) and os.path.isfile(a):
            inputs.append((i, a, "ar"))
    if not inputs:   # CMake asking the linker who it is: nothing to link, and no report to leave behind
        return subprocess.run([drv] + target_flags + args).returncode
    if out is None:
        out = "a.wasm"
    work = tempfile.mkdtemp(prefix="wlink-", dir=os.path.dirname(os.path.abspath(out)) or ".")
    report = []
    try:
        # 1. directives
        lines = list(cmdline_directives)
        for _, p, _k in inputs:
            side = p + ".directives"
            if os.path.isfile(side):
                with open(side, "r", encoding="utf-8") as f:
                    lines.extend(f.read().splitlines())
        alias, msvc_alias, includes = parse_directives(lines)
        # 2. expand archives into member lists
        ar_members = {}  # archive path -> [member paths in work dir]
        llvm_ar = os.path.join(sdk, "bin", "llvm-ar")
        for n, (_, p, k) in enumerate(inputs):
            if k != "ar":
                continue
            d = os.path.join(work, "ar%d" % n)
            os.makedirs(d)
            names = subprocess.run([llvm_ar, "t", p], capture_output=True, text=True).stdout.split()
            subprocess.check_call([llvm_ar, "x", os.path.abspath(p)], cwd=d)
            ar_members[p] = [os.path.join(d, m) for m in names]
        all_obj_paths = [p for _, p, k in inputs if k == "obj"]
        for mem in ar_members.values():
            all_obj_paths.extend(mem)
        objs = scan(all_obj_paths)
        defined = {}
        undefined = {}
        refs_of = {}      # object -> undefined names its CODE refers to (to spot faces:
        #                   a face forwards by calling; a vtable naming a symbol does not)
        for p, o in objs.items():
            for s in o.defined():
                defined.setdefault(s["name"], (p, s["kind"]))
            mine = set()
            for s in o.undefined():
                undefined.setdefault(s["name"], s["kind"])
                mine.add(s["name"])
            refs_of[p] = mine & o.code_refs()
        # Duplicate definitions. MSVC decorates apart what Itanium spells alike (return
        # type, static vs member, virtual vs not, namespace vs class), so the port has
        # pairs that never met on Windows:
        #   a reverse face (a C++ definition with the Windows caller's decoration that
        #     forwards to the flat ROM name) loses to the real definition: its object
        #     refers to the flat twin of the very name it defines;
        #   otherwise a game-source definition (decomp/, host-src/src/) beats port shims;
        #   otherwise the first in link order wins (MSVC's pick-any COMDAT rule);
        #   our copy of a C++ runtime name loses to the SDK library's.
        # A loser is made file-local, so its own object keeps working.
        libsyms = lib_symbols(sdk, os.path.dirname(os.path.abspath(out)))
        dup_log = []
        dirty = {}
        # Vtables first. The port declares many classes twice, whole and cut down to the few
        # members a face file needs, and clang gives the cut-down one a strong vtable when that
        # file defines its first virtual; it would beat the whole class's weak copies. (MSVC
        # emits a table only where a constructor is compiled.) So the longest table wins,
        # whatever its binding. port/wasm/debug/vtable_odr.py lists every disagreement.
        tables = {}
        for p, o in objs.items():
            for s in o.defined():
                if s["name"].startswith("_ZTV") and s["kind"] == wobj.SYM_DATA:
                    tables.setdefault(s["name"], []).append((s["seg"][2], not s["flags"] & wobj.F_WEAK, p))
        for name, copies in tables.items():
            most = max(c[0] for c in copies)
            losers = [p for size, _strong, p in copies if size < most]
            if not losers:
                continue
            best = [c for c in copies if c[0] == most]
            keep = next((p for _size, is_strong, p in best if is_strong), best[0][2])
            for k, p in enumerate(losers):
                if objs[p].demote_defined(name, "__wlink_short%d_%s" % (k, name)):
                    dirty[p] = objs[p]
            defined[name] = (keep, wobj.SYM_DATA)
            dup_log.append((name, keep, losers, "longest vtable"))
        strong = {}
        for p, o in objs.items():
            for s in o.defined():
                if not (s["flags"] & wobj.F_WEAK):
                    strong.setdefault(s["name"], []).append(p)
        for name, paths in strong.items():
            lib_wins = libsyms.get(name) is True and name.startswith(CXX_RUNTIME)
            if len(paths) < 2 and not lib_wins:
                continue
            if lib_wins:
                keep, losers, why = None, list(paths), "library"
            else:
                faces = [p for p in paths if FLAT + name in refs_of.get(p, ())]
                rest = [p for p in paths if p not in faces] or paths[:1]
                game = [p for p in rest if is_game_src(p)]
                keep = (game or rest)[0]
                losers = [p for p in paths if p != keep]
                why = "reverse face" if faces else ("game source" if game else "first")
            for k, p in enumerate(losers):
                if objs[p].demote_defined(name, "__wlink_dup%d_%s" % (k, name)):
                    dirty[p] = objs[p]
            if keep:
                defined[name] = (keep, defined[name][1])
            else:
                defined.pop(name, None)
            dup_log.append((name, keep, losers, why))
        unresolved = {n: k for n, k in undefined.items()
                      if n not in defined and n not in libsyms and n not in LINKER_DEFINED}
        # Linker-provided / libc symbols are not ours to resolve.
        # 3. resolution
        renames = {}
        need_dem = set()
        for u in unresolved:
            if unflat(u).startswith("_Z"):
                need_dem.add(unflat(u))
        for lhs in msvc_alias:
            need_dem.add(lhs)
        for rhs in list(alias.values()) + list(msvc_alias.values()):
            if rhs.startswith("?"):
                need_dem.add(rhs)
        for n in defined:
            if unflat(n).startswith("_Z"):
                need_dem.add(unflat(n))
        dem = demangle_many(sdk, need_dem)

        def key_of(n):
            n = unflat(n)
            k = norm_sig(dem.get(n, n))
            k = re.sub(r"(?<![A-Za-z0-9_])__flat(?=_Z)", "", k)   # an Itanium-spelled member name, renamed by wcc
            return k + xtor_tag(n, k)

        def keys_of(n):
            k = key_of(n)
            out = [k]
            for tag, alts in XTOR_EQUIV.items():
                if k.endswith(tag):
                    out += [k[: -len(tag)] + a for a in alts]
            return out

        def_by_sig = {}       # C++ definitions (clang's Itanium names)
        flat_by_sig = {}      # flat definitions, by the C++ entity their name spells
        for n in defined:
            if n.startswith("_Z"):
                def_by_sig.setdefault(key_of(n), n)
            elif is_flat(n):
                flat_by_sig.setdefault(key_of(n), n)

        def forwards_to(definition, name):
            """True when `definition`'s object refers to `name`: a face for it (binding the
            reference to that definition would make it call itself)."""
            where = defined.get(definition)
            return bool(where) and name in refs_of.get(where[0], ())
        msvc_by_sig = {}
        msvc_data = {}        # A::b -> RHS, for variables
        msvc_pmf = {}         # b -> RHS, for a global of member-pointer type (?b@@3P8...)
        for lhs, rhs in msvc_alias.items():
            if lhs in dem:
                msvc_by_sig.setdefault(key_of(lhs), rhs)
            q = msvc_data_name(lhs)
            if q:
                msvc_data.setdefault(q, rhs)
                if lhs.startswith("?%s@@3P8" % q):
                    msvc_pmf.setdefault(q, rhs)
        deltas = {}           # renamed data reference -> addend to add (vftable address points)

        def data_target(u):
            """(name, addend) for an unresolved variable, from the Windows build's aliases."""
            if u.startswith(wir.PMF_PREFIX):
                q = u[len(wir.PMF_PREFIX):]
                t = target_of(msvc_pmf[q]) if q in msvc_pmf else None
                if t:
                    how["member pointer"] = how.get("member pointer", 0) + 1
                    return t, 0
                return (q, 0) if q in defined else data_target(q)
            if u.startswith("_Z"):
                q = dem.get(u)
            elif is_flat(u):
                q = unflat(u)          # declared in C++ under the Itanium spelling
            else:
                q = u
            for rhs in ([alias[u]] if u in alias else []) + ([msvc_data[q]] if q in msvc_data else []):
                v = msvc_vftable(rhs)
                if v:
                    if v in defined:
                        return v, VFTABLE_ADDEND
                    continue
                t = target_of(rhs)
                if t:
                    return t, 0
            return None, 0

        def lookup(table, n):
            for k in keys_of(n):
                if k in table:
                    return table[k]
            return None

        def target_of(rhs, depth=0):
            if depth > 8:
                return None
            if rhs.startswith("?"):
                if rhs not in dem:
                    return None
                cand = lookup(def_by_sig, rhs)
                if cand:
                    return cand
                plain = key_of(rhs).split("(")[0]
                if plain in defined:
                    return plain
                if rhs in msvc_alias:
                    return target_of(msvc_alias[rhs], depth + 1)
                return None
            t = undecorate(rhs)
            if t is None:
                return None
            t = flat(t)
            if t in defined:
                return t
            if t in alias:
                return target_of(alias[t], depth + 1)
            if is_flat(t) and unflat(t) in defined:
                return unflat(t)       # a flat name the C++ entity of the same spelling stands for
            return None

        how = {"alias": 0, "msvc-sig": 0, "flat->c++": 0, "c++->flat": 0, "c-linkage": 0, "data": 0}

        def via_msvc(n):
            rhs = lookup(msvc_by_sig, n) if n.startswith("_Z") else msvc_by_sig.get(n)
            return target_of(rhs) if rhs else None

        for u in sorted(unresolved):
            t = None
            if unresolved[u] == wobj.SYM_DATA:
                t, d = data_target(u)
                if t and t != u:
                    renames[u] = t
                    if d:
                        deltas[u] = d
                    how["data"] += 1
                    continue
            if u in alias:
                t = target_of(alias[u])
                if t:
                    how["alias"] += 1
            if not t and not is_flat(u):
                t = via_msvc(u)
                if t:
                    how["msvc-sig"] += 1
            if not t and u.startswith("_Z") and xtor_tag(u, key_of(u)):
                for alt in xtor_twins(u):
                    if alt in defined and not forwards_to(alt, u):
                        t = alt
                        how["structor-variant"] = how.get("structor-variant", 0) + 1
            if not t and is_flat(u):
                # the Windows build's faces bound a flat name to the C++ entity it spells
                c = unflat(u)
                cand = c if c in defined else via_msvc(c)
                if not cand and xtor_tag(c, key_of(c)):
                    cand = next((a for a in xtor_twins(c) if a in defined and not forwards_to(a, c)), None)
                if cand and not forwards_to(cand, u):
                    t = cand
                    how["flat->c++"] += 1
            if not t and u.startswith("_Z"):
                f = FLAT + u
                if f in defined and not forwards_to(f, u):
                    t = f
                    how["c++->flat"] += 1
                elif f not in defined:
                    cand = lookup(flat_by_sig, u)
                    if cand and not forwards_to(cand, u):
                        t = cand
                        how["c++->flat"] += 1
            if not t and u.startswith("_Z"):
                base = itanium_free_base(u)
                if base and base in defined and "::" not in key_of(u):
                    t = base
                    how["c-linkage"] += 1
            if t and t != u:
                renames[u] = t
        # 4. patch objects
        patched = dict(dirty)
        forwarders = []   # (name, caller signature, target)

        def on_conflict(old, new, sig):
            if sig is None:
                return None
            name = "__wlink_fwd_%d_%s" % (len(forwarders), old)
            forwarders.append((name, sig, new))
            return name

        for p, o in objs.items():
            mine = {s["name"]: renames[s["name"]] for s in o.undefined() if s["name"] in renames}
            if mine and o.rename_undefined(mine, on_conflict, deltas):
                patched[p] = o
        # A file that calls a function with another signature than its definition's AND uses
        # its address: wasm-ld turns the file's symbol into a mismatch stub, and "the address
        # of a stub is zero" (ElemSection::addEntry). So the calls get a forwarder with the
        # caller's signature, and the address is then the definition's.
        def_sig = {}
        for o in objs.values():
            for s in o.defined():
                if s["kind"] == wobj.SYM_FUNCTION:
                    def_sig.setdefault(s["name"], o.sym_sig(s))
        split = []
        for p, o in objs.items():
            both = o.called_directly() & o.address_taken()
            for i in sorted(both):
                s = o.symbols[i]
                if s["kind"] != wobj.SYM_FUNCTION or not s["flags"] & wobj.F_UNDEFINED:
                    continue
                sig, want = o.sym_sig(s), def_sig.get(s["name"])
                if sig is None or want is None or sig == want:
                    continue
                name = "__wlink_fwd_%d_%s" % (len(forwarders), s["name"])
                forwarders.append((name, sig, s["name"]))
                split.append((s["name"], p))
                o.split_calls(i, name)
                patched[p] = o
        # MSVC never discards a non-COMDAT section, and the port's grouped sections
        # (.dsstate$... packs) are laid out by offset, so wasm-ld must not drop the
        # members nobody references either.
        n_retained = 0
        for p, o in objs.items():
            k = o.retain_segments(lambda n: "$" in n and not n.startswith(NOT_GROUPED))
            if k:
                n_retained += k
                patched[p] = o

        def short(q):
            return q.split("CMakeFiles/")[-1]
        new_args = list(args)
        for idx, p, k in inputs:
            if k == "obj" and p in patched:
                q = os.path.join(work, "o%d_%s" % (idx, os.path.basename(p)))
                with open(q, "wb") as f:
                    f.write(patched[p].to_bytes())
                new_args[idx] = q
            elif k == "ar":
                members = ar_members[p]
                if any(m in patched for m in members):
                    for m in members:
                        if m in patched:
                            with open(m, "wb") as f:
                                f.write(patched[m].to_bytes())
                    q = os.path.join(work, "a%d_%s" % (idx, os.path.basename(p)))
                    subprocess.check_call([llvm_ar, "qc", q] + members)
                    subprocess.check_call([os.path.join(sdk, "bin", "llvm-ranlib"), q])
                    new_args[idx] = q
        still = {u: k for u, k in unresolved.items() if u not in renames}
        # 5. data stand-ins for unresolved data symbols
        data_missing = sorted(u for u, k in still.items() if k == wobj.SYM_DATA)
        extra_objs = []
        if data_missing:
            stub_c = os.path.join(work, "wlink_data_standins.c")
            with open(stub_c, "w") as f:
                f.write("/* zero-filled stand-ins for data the link could not resolve (wlink.py) */\n")
                for i, u in enumerate(data_missing):
                    f.write('__attribute__((aligned(16))) char wlink_standin_%d[4096] __asm__("%s");\n' % (i, u))
            stub_o = stub_c[:-2] + ".o"
            subprocess.check_call([os.path.join(sdk, "bin", "clang")] + target_flags + ["-c", stub_c, "-o", stub_o])
            extra_objs.append(stub_o)
        if forwarders:
            # each forwarder calls its target through the CALLER's signature; where that
            # differs from the definition wasm-ld routes it through a mismatch stub, which
            # the post-link pass turns into an adapter. One file per forwarder keeps every
            # object's view of a target to a single signature.
            for i, (name, sig, target) in enumerate(forwarders):
                params, results = sig
                ctype = {0x7F: "int", 0x7E: "long long", 0x7D: "float", 0x7C: "double"}
                ps = [ctype[t] for t in params]
                ret = ctype[results[0]] if results else "void"
                decl = ", ".join("%s a%d" % (t, k) for k, t in enumerate(ps)) or "void"
                args = ", ".join("a%d" % k for k in range(len(ps)))
                fc = os.path.join(work, "wlink_fwd_%d.c" % i)
                with open(fc, "w") as f:
                    f.write("%s wlink_target(%s) __asm__(\"%s\");\n" % (ret, ", ".join(ps) or "void", target))
                    f.write("%s wlink_fwd(%s) __asm__(\"%s\");\n" % (ret, decl, name))
                    f.write("%s wlink_fwd(%s) { %swlink_target(%s); }\n"
                            % (ret, decl, "return " if ret != "void" else "", args))
                fo = fc[:-2] + ".o"
                subprocess.check_call([os.path.join(sdk, "bin", "clang")] + target_flags + ["-O2", "-c", fc, "-o", fo])
                extra_objs.append(fo)
        # MSVC section order. wasm-ld creates output segments in the order it first meets
        # their names and lays them out in that order, so an object linked FIRST that names
        # every grouped section, in MSVC's order, reproduces the layout. Its markers are
        # zero-size (no bytes added) and `used` (the segment is retained).
        order = grouped_sections(objs)
        if order:
            sec_c = os.path.join(work, "wlink_sections.c")
            with open(sec_c, "w") as f:
                f.write("/* MSVC grouped-section order for wasm-ld (wlink.py) */\n")
                for i, n in enumerate(order):
                    f.write('__attribute__((used, section("%s"))) char wlink_sec_%d[0];\n'
                            % (n.replace("\\", "\\\\").replace('"', '\\"'), i))
            sec_o = sec_c[:-2] + ".o"
            subprocess.check_call([os.path.join(sdk, "bin", "clang")] + target_flags + ["-c", sec_c, "-o", sec_o])
            first = min(idx for idx, _p, _k in inputs) if inputs else len(new_args)
            new_args.insert(first, sec_o)
            report_sections = len(order)
        else:
            report_sections = 0
        for u in sorted(includes):
            new_args.append("-Wl,--undefined=" + u)
        func_missing = sorted(u for u, k in still.items() if k != wobj.SYM_DATA)
        # report
        rp = out + ".link-report.txt"
        with open(rp, "w") as f:
            f.write("inputs: %d objects (%d from archives)\n" % (len(objs), sum(len(v) for v in ar_members.values())))
            f.write("directives: %d alternatename (+%d MSVC-mangled), %d include\n" % (len(alias), len(msvc_alias), len(includes)))
            f.write("unresolved before: %d; renamed: %d %s\n" % (len(unresolved), len(renames), how))
            f.write("unresolved functions -> imports: %d\n" % len(func_missing))
            f.write("unresolved data -> zero stand-ins: %d\n" % len(data_missing))
            f.write("forwarders (a name the object uses with two signatures): %d, %d of them to keep an address\n"
                    % (len(forwarders), len(split)))
            f.write("duplicate definitions settled: %d\n" % len(dup_log))
            f.write("grouped sections ordered the MSVC way: %d (segments retained: %d)\n\n"
                    % (report_sections, n_retained))
            f.write("== duplicates (kept <- dropped, why)\n")
            for name, keep, losers, why in dup_log:
                f.write("%s\t%s <- %s\t%s\n" % (name, short(keep) if keep else "(library)",
                                                ", ".join(short(q) for q in losers), why))
            f.write("\n")
            f.write("== calls split from an address (wasm-ld would have made the address zero)\n")
            for name, p in split:
                f.write("%s\t%s\n" % (name, short(p)))
            f.write("\n")
            f.write("== renames\n")
            for u in sorted(renames):
                f.write("%s -> %s\n" % (u, renames[u]))
            f.write("\n== unresolved functions\n")
            for u in func_missing:
                f.write("%s\t%s\n" % (u, dem.get(u, "")))
            f.write("\n== unresolved data\n")
            for u in data_missing:
                f.write("%s\t%s\n" % (u, dem.get(u, "")))
        sys.stderr.write("wlink: %d unresolved -> %d renamed, %d functions left as imports, %d data stand-ins (see %s)\n"
                         % (len(unresolved), len(renames), len(func_missing), len(data_missing), rp))
        link_flags = [
            "-Wl,--allow-undefined",
            "-Wl,--no-demangle", "-Wl,--error-limit=0",
            "-Wl,--stack-first", "-Wl,-z,stack-size=1048576",
            "-Wl,--global-base=134217728",
            # up to a little past the program's data; malloc grows it from there as the game
            # needs (the PS3 host puts memory behind it a megabyte at a time: host_ps3/mem.c)
            "-Wl,--initial-memory=%d" % 0x08900000, "-Wl,--max-memory=268435456",
            "-Wl,--export=__stack_pointer",
            "-Wl,--export-table",
            # Function pointers look like Windows image addresses (0x10000000 up): the
            # port tells host code from DS addresses by value (`>= 0x02400000` is host,
            # 151 places). With the default base 1 a function pointer is a small table
            # index, which those tests read as a ROM word. Above the 256 MB memory, a
            # function value can never equal a data address either. The table itself is
            # put back at slot 1 for wasm2c (host_linux/build.py: bias_table).
            "-Wl,--table-base=268435456",
            "-Wl,--export=malloc", "-Wl,--export=free",
            "-lwasi-emulated-signal", "-lwasi-emulated-mman",
            "-lwasi-emulated-process-clocks", "-lwasi-emulated-getpid",
        ]
        cmd = [drv] + target_flags + new_args + extra_objs + link_flags
        if verbose:
            sys.stderr.write("+ " + " ".join(cmd) + "\n")
        p = subprocess.run(cmd, capture_output=True, text=True)
        mism = sorted(set(re.findall(r"function signature mismatch: (\S+)", p.stderr)))
        if p.returncode == 0 and mism:
            # A definition reached only through mismatch stubs is garbage-collected
            # (the stub never calls it). Link again with those definitions kept alive
            # (exported), so the post-link adapters have something to call.
            rsp = os.path.join(work, "keep.rsp")
            with open(rsp, "w") as f:
                f.write("\n".join("--export-if-defined=" + n for n in mism) + "\n")
            p = subprocess.run(cmd + ["-Wl,@" + rsp], capture_output=True, text=True)
        sys.stderr.write(p.stdout)
        errs = [l for l in p.stderr.splitlines() if "error" in l]
        nmis = p.stderr.count("function signature mismatch")
        sys.stderr.write("\n".join(errs[-200:]) + ("\n" if errs else ""))
        if nmis:
            sys.stderr.write("wlink: %d signature-mismatch warnings from wasm-ld (adapted below)\n" % nmis)
        with open(rp, "a") as f:
            f.write("\n== wasm-ld output\n")
            f.write(p.stderr)
        if p.returncode != 0:
            return p.returncode
        # 6. post-link: mismatch stubs -> adapters; record what is still imported
        with open(rp, "a") as f:
            f.write("\n")
            done, missing = wpost.fix_stubs(out, f)
            imps = wpost.imports_of(out)
            env = [i for i in imps if i[0] == "env" and i[2] == 0]
            f.write("\n== imports left for the host (%d env functions)\n" % len(env))
            for mod, fld, kind, sig in imps:
                f.write("%s.%s\t%s\n" % (mod, fld, sig))
        sys.stderr.write("wlink: %d signature adapters; %d functions imported from env (unresolved); report %s\n"
                         % (len(done), len(env), rp))
        return 0
    finally:
        if not os.environ.get("PORT_WLINK_KEEP"):
            shutil.rmtree(work, ignore_errors=True)
