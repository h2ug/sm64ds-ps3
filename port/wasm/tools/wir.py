"""IR repairs between clang's unoptimised output and the optimiser (wcc.py pass 2).

1. Inline functions stay available to other objects.
   `define linkonce_odr` becomes `define weak_odr`: the function is kept even where every
   call to it was inlined. MSVC emits an odr-used inline function as a COMDAT whatever
   the inliner did, and the port relies on that. Shadow-class faces declare a member
   out of line and call it; the header defines it inline (an inline destructor is
   typical). The linker still drops copies nobody references.

2. Calls whose type disagrees with the callee's declaration go through an adapter.
   The port calls functions through casts of their own prototypes, e.g.
   `((int (*)(void *, int))SetState)(p, 1)` against `void SetState(bool)`. LLVM's wasm
   back end fixes such a direct call with a wrapper. When the types are not
   bit-compatible (i32 vs i1, i32 vs i64) that wrapper is a bare `unreachable`, and
   missing arguments become poison. Here each such call is pointed at an internal
   adapter with the call's own type. The adapter converts and calls the real function
   the way x86 would have: integers are truncated or zero-extended (to bool means
   "non-zero"), pointers and integers convert, float and int of the same width
   bit-cast, float and double convert by value. Missing arguments are 0 and extra ones
   are dropped; a missing result is 0. Calls the adapter cannot express (aggregates,
   varargs, musttail) are left alone.
"""
import re

GNAME = r'@(?:"(?:[^"\\]|\\.)*"|[-a-zA-Z$._][-a-zA-Z$._0-9]*|\d+)'
CALLEE_RE = re.compile('(' + GNAME + r')\(')
CALL_LINE = re.compile(r'^(\s*(?:%(?:"[^"]*"|[-\w.$]+)\s*=\s*)?)((?:tail|notail)\s+)?call\s+(.*)$')
FN_LINE = re.compile(r'^(declare|define)\b(.*)$')
INT_T = re.compile(r'^i(\d+)$')
TYPE_WORDS = {"void", "half", "bfloat", "float", "double", "x86_fp80", "fp128", "ppc_fp128", "ptr", "token",
              "metadata", "label"}
FLT = {"float": 32, "double": 64}
KEEP_PARAM_ATTR = re.compile(r'^(zeroext|signext|inreg|byval\(.*\)|sret\(.*\))$')
EXT_ATTR = ("zeroext", "signext")


def split_top(s, sep):
    """Split at top-level separators (outside (), [], {}, <> and quotes). sep=None: whitespace."""
    out, cur, depth, q, i = [], [], 0, False, 0
    n = len(s)
    while i < n:
        c = s[i]
        if q:
            cur.append(c)
            if c == "\\" and i + 1 < n:
                cur.append(s[i + 1])
                i += 2
                continue
            if c == '"':
                q = False
        elif c == '"':
            q = True
            cur.append(c)
        elif c in "([{<":
            depth += 1
            cur.append(c)
        elif c in ")]}>":
            depth -= 1
            cur.append(c)
        elif depth == 0 and ((sep is None and c.isspace()) or c == sep):
            out.append("".join(cur))
            cur = []
        else:
            cur.append(c)
        i += 1
    out.append("".join(cur))
    if sep is None:
        return [t for t in out if t]
    return out


def group_end(s, i):
    """s[i] == '(' -> index just past the matching ')', or -1."""
    depth, q, n = 0, False, len(s)
    while i < n:
        c = s[i]
        if q:
            if c == "\\":
                i += 2
                continue
            if c == '"':
                q = False
        elif c == '"':
            q = True
        elif c in "([{<":
            depth += 1
        elif c in ")]}>":
            depth -= 1
            if depth == 0:
                return i + 1
        i += 1
    return -1


def is_type_tok(t):
    return t in TYPE_WORDS or bool(INT_T.match(t)) or t[:1] in "{[<%"


def last_type(toks):
    for t in reversed(toks):
        if is_type_tok(t):
            return t
    return None


def parse_params(body):
    """'i32 noundef %x, ptr byval(%s) align 4 %p' -> [(type, [kept attrs])], varargs"""
    out = []
    va = False
    for p in split_top(body, ","):
        toks = split_top(p.strip(), None)
        if not toks:
            continue
        if toks[0] == "...":
            va = True
            continue
        out.append((toks[0], [t for t in toks[1:] if KEEP_PARAM_ATTR.match(t)]))
    return out, va


def parse_fn(line):
    m = FN_LINE.match(line)
    if not m:
        return None
    rest = m.group(2)
    cm = CALLEE_RE.search(rest)
    if not cm:
        return None
    head = split_top(rest[:cm.start()], None)
    ret = last_type(head)
    if ret is None:
        return None
    end = group_end(rest, cm.end() - 1)
    if end < 0:
        return None
    params, va = parse_params(rest[cm.end():end - 1])
    return {"name": cm.group(1), "ret": ret, "ret_ext": [t for t in head if t in EXT_ATTR],
            "params": params, "varargs": va, "kind": m.group(1)}


def int_bits(t):
    m = INT_T.match(t)
    return int(m.group(1)) if m else None


def zero_of(t):
    if int_bits(t):
        return "0"
    if t == "ptr":
        return "null"
    if t in FLT:
        return "0.000000e+00"
    return "zeroinitializer"


def simple(t):
    return bool(int_bits(t)) or t == "ptr" or t in FLT


def convert(v, a, b, out, fresh):
    """Emit IR converting value v of type a to type b; returns the new value or None."""
    if a == b:
        return v
    if not (simple(a) and simple(b)):
        return None
    ia, ib = int_bits(a), int_bits(b)
    if ib == 1 and (ia or a == "ptr"):
        t = fresh()
        out.append("%s = icmp ne %s %s, %s" % (t, a, v, "null" if a == "ptr" else "0"))
        return t
    if ia and ib:
        t = fresh()
        out.append("%s = %s %s %s to %s" % (t, "trunc" if ia > ib else "zext", a, v, b))
        return t
    if a == "ptr" and ib:
        t = fresh()
        out.append("%s = ptrtoint ptr %s to %s" % (t, v, b))
        return t
    if ia and b == "ptr":
        t = fresh()
        out.append("%s = inttoptr %s %s to ptr" % (t, a, v))
        return t
    if a in FLT and b in FLT:
        t = fresh()
        out.append("%s = %s %s %s to %s" % (t, "fpext" if FLT[a] < FLT[b] else "fptrunc", a, v, b))
        return t
    if a in FLT:
        w = "i%d" % FLT[a]
        t = fresh()
        out.append("%s = bitcast %s %s to %s" % (t, a, v, w))
        return convert(t, w, b, out, fresh)
    if b in FLT:
        w = "i%d" % FLT[b]
        t = convert(v, a, w, out, fresh)
        if t is None:
            return None
        u = fresh()
        out.append("%s = bitcast %s %s to %s" % (u, w, t, b))
        return u
    return None


def _plain(name):
    return name[2:-1] if name.startswith('@"') else name[1:]


def make_adapter(aname, callee, decl, cret, cret_ext, cargs):
    """IR text of `define internal` adapter, or None if a conversion is not expressible."""
    n = [0]

    def fresh():
        n[0] += 1
        return "%%t%d" % n[0]

    body = []
    args = []
    for j, (pt, pattrs) in enumerate(decl["params"]):
        if j < len(cargs):
            v = convert("%%a%d" % j, cargs[j][0], pt, body, fresh)
            if v is None:
                return None
            attrs = pattrs
        else:
            v = zero_of(pt)
            attrs = [a for a in pattrs if not a.startswith(("byval", "sret"))]
        args.append(" ".join([pt] + attrs + [v]))
    dret = decl["ret"]
    call = "call %s%s %s(%s)" % ("".join(e + " " for e in decl["ret_ext"]), dret, callee, ", ".join(args))
    if dret == "void":
        body.append(call)
    else:
        body.append("%r = " + call)
    if cret == "void":
        body.append("ret void")
    elif dret == "void":
        body.append("ret %s %s" % (cret, zero_of(cret)))
    else:
        v = convert("%r", dret, cret, body, fresh)
        if v is None:
            return None
        body.append("ret %s %s" % (cret, v))
    params = ", ".join(" ".join([t] + attrs + ["%%a%d" % j]) for j, (t, attrs) in enumerate(cargs))
    return "define internal %s%s %s(%s) {\nentry:\n  %s\n}\n" % (
        "".join(e + " " for e in cret_ext), cret, aname, params, "\n  ".join(body))


# A global variable definition: name, then the rest of the line.
IR_GLOBAL_DEF = re.compile(r'^@("(?:[^"\\]|\\.)*"|[-a-zA-Z$._0-9]+) = (.*)$')
IR_SECTION = re.compile(r', section "([^"]*)"')
# A variable named for its DS address: data_XXXXXXXX or data_ovNNN_XXXXXXXX, alone or as
# one identifier of an Itanium name (whose length prefix must cover exactly that much).
DS_NAME = re.compile(r'^data_(?:ov\d{3}_)?([0-9a-f]{8})$')
DS_IN_MANGLED = re.compile(r'(\d+)(data_(?:ov\d{3}_)?([0-9a-f]{8}))')


def ds_address(name):
    """The DS address a variable is named for, or None."""
    name = name.strip('"')
    m = DS_NAME.match(name)
    if m:
        return int(m.group(1), 16)
    if name.startswith(("_Z", "__flat_Z")):
        for m in DS_IN_MANGLED.finditer(name):
            if int(m.group(1)) == len(m.group(2)):
                return int(m.group(3), 16)
    return None


IR_NAMED_TYPE = re.compile(r'^(%(?:"(?:[^"\\]|\\.)*"|[-a-zA-Z$._0-9]+)) = type (.*)$')
IR_ALIGN16 = re.compile(r', align 16(?=$|,)')
PRIM_ALIGN = {"half": 2, "bfloat": 2, "float": 4, "double": 8, "ptr": 4, "x86_fp80": 16, "fp128": 16}


class TypeAligns:
    """Natural (ABI) alignment of IR types on wasm32, for the types clang emits."""

    def __init__(self, lines):
        self.defs = {}
        for ln in lines:
            if ln.startswith("%"):
                m = IR_NAMED_TYPE.match(ln)
                if m:
                    self.defs[m.group(1)] = m.group(2)
        self.memo = {}

    def named(self, name):
        if name not in self.memo:
            self.memo[name] = None  # a cycle cannot happen by value, but stay safe
            body = self.defs.get(name)
            if body is None or body.startswith("opaque"):
                a = None
            elif body.startswith("<{"):
                a = 1  # a packed struct type (#pragma pack(1) in the source)
            else:
                a, _ = self.parse(body, 0)
            self.memo[name] = a
        return self.memo[name]

    def parse(self, t, i):
        """(alignment or None, index after the type) of the type starting at t[i].
        A literal packed struct gets the alignment of its widest member: clang uses
        those only to spell an array's initializer, not as a packed C type."""
        while t[i] == " ":
            i += 1
        if t.startswith("<{", i) or t[i] == "{":
            close = "}>" if t[i] == "<" else "}"
            i += 2 if close == "}>" else 1
            best = 1
            while True:
                while t[i] == " ":
                    i += 1
                if t.startswith(close, i):
                    return best, i + len(close)
                a, i = self.parse(t, i)
                if a is None:
                    return None, i
                best = max(best, a)
                while t[i] == " ":
                    i += 1
                if t[i] == ",":
                    i += 1
        if t[i] == "[" or t[i] == "<":
            close = "]" if t[i] == "[" else ">"
            vec = close == ">"
            m = re.compile(r"[\[<]\s*(\d+)\s+x\s+").match(t, i)
            if not m:
                return None, i
            a, i = self.parse(t, m.end())
            while t[i] == " ":
                i += 1
            if t[i] != close:
                return None, i
            return (16 if vec else a), i + 1
        m = re.compile(r'%(?:"(?:[^"\\]|\\.)*"|[-a-zA-Z$._0-9]+)|i(\d+)|[a-z_0-9]+').match(t, i)
        if not m:
            return None, i
        tok = m.group(0)
        if tok.startswith("%"):
            return self.named(tok), m.end()
        if m.group(1):
            bits = int(m.group(1))
            return min(max(1, (bits + 7) // 8), 8) if bits <= 64 else 16, m.end()
        return PRIM_ALIGN.get(tok), m.end()


def unalign_large_arrays(lines):
    """MSVC alignment for arrays in .dsstate$ sections.

    clang's wasm32 target aligns every array of 16 bytes or more to 16 (LargeArrayAlign);
    MSVC on x86 keeps an array at its element's alignment. Packed DS state depends on
    that: two u8[20] arrays the ROM keeps 20 bytes apart came out 32 apart. An explicit
    alignment in the source turns clang's rule off (so `align 16` never comes from an
    `__declspec(align(4))`), and nothing the port places in these sections asks for 16
    itself. Returns the number of globals changed."""
    ta = None
    n = 0
    for i, ln in enumerate(lines):
        if not ln.startswith("@") or ', section ".dsstate$' not in ln or ", align 16" not in ln:
            continue
        m = IR_GLOBAL_DEF.match(ln)
        if not m:
            continue
        rest = m.group(2)
        k = -1
        for kw in (" global ", " constant "):
            j = (" " + rest).find(kw)
            if j >= 0 and (k < 0 or j < k):
                k = j
        if k < 0:
            continue
        tpos = k + len(" global ") - 1 if (" " + rest)[k:].startswith(" global ") else k + len(" constant ") - 1
        if not rest[tpos:].lstrip().startswith(("[", "<{", "{")):
            continue  # only arrays (and the literal structs that spell an array's initializer)
        if ta is None:
            ta = TypeAligns(lines)
        a, _ = ta.parse(rest, tpos)
        if a is None or a >= 16:
            continue
        new = IR_ALIGN16.sub(", align %d" % a, ln, count=1)
        if new != ln:
            lines[i] = new
            n += 1
    return n


IR_CTOR_ENTRY = re.compile(r'\{ i32 (\d+), ptr (@(?:"(?:[^"\\]|\\.)*"|[-a-zA-Z$._0-9]+)|null), ptr ([^}]*?) \}')
# MSVC's CRT runs .CRT$XCC (compiler), then .CRT$XCL (lib), then .CRT$XCU (user, the default)
INIT_SEG_PRIORITY = {"compiler": 150, "lib": 200}


def apply_init_seg(lines, seg):
    """#pragma init_seg on a target clang does not support it for (it warns and drops it).

    MSVC puts a file's dynamic initializers wherever init_seg names. The port names its
    own sections (sinit$<unit>$m) so the CRT never runs them: hal/ov_sinit_noops.cpp runs
    them when the overlay is brought up, after the port has seated what they copy. Left
    as ordinary constructors they ran once before main, copying the ROM's words before
    any seat. So the file's constructor leaves llvm.global_ctors and a pointer to it goes
    into the named section. `lib`/`compiler` stay constructors and run early, as MSVC's
    CRT runs them. Returns the number of constructors moved or re-prioritised."""
    if not seg or seg == "user" or seg.upper() == ".CRT$XCU":
        return 0
    for i, ln in enumerate(lines):
        if ln.startswith("@llvm.global_ctors = "):
            break
    else:
        return 0
    entries = IR_CTOR_ENTRY.findall(lines[i])
    mine = [e for e in entries if e[0] == "65535" and e[1].lstrip("@").strip('"').startswith("_GLOBAL__sub_I_")]
    if not mine:
        return 0
    if seg in INIT_SEG_PRIORITY:
        lines[i] = IR_CTOR_ENTRY.sub(
            lambda m: m.group(0).replace("i32 65535,", "i32 %d," % INIT_SEG_PRIORITY[seg], 1)
            if m.group(1) == "65535" and m.group(2).lstrip("@").strip('"').startswith("_GLOBAL__sub_I_") else m.group(0),
            lines[i])
        return len(mine)
    rest = [e for e in entries if e not in mine]
    if rest:
        lines[i] = "@llvm.global_ctors = appending global [%d x { i32, ptr, ptr }] [%s]" % (
            len(rest), ", ".join("{ i32, ptr, ptr } { i32 %s, ptr %s, ptr %s }" % e for e in rest))
    else:
        lines[i] = ""
    sec = seg.replace("\\", "\\5C").replace('"', "\\22")
    ptrs = []
    for k, e in enumerate(mine):
        name = "@__wir_init_seg.%d" % k
        lines.insert(i + 1 + k, '%s = internal constant ptr %s, section "%s", align 4' % (name, e[1], sec))
        ptrs.append(name)
    add_used(lines, ptrs, i + 1 + len(mine))
    return len(mine)


def add_used(lines, names, at):
    """Appends globals to @llvm.used (made at line `at` if the module has none)."""
    for j, ln in enumerate(lines):
        if ln.startswith("@llvm.used = appending global ["):
            m = re.match(r'@llvm\.used = appending global \[(\d+) x ptr\] \[(.*)\], section "llvm\.metadata"$', ln)
            if not m:
                raise ValueError("wir: unexpected @llvm.used form: " + ln[:120])
            items = m.group(2) + ", " + ", ".join("ptr " + p for p in names)
            lines[j] = '@llvm.used = appending global [%d x ptr] [%s], section "llvm.metadata"' % (
                int(m.group(1)) + len(names), items)
            return
    lines.insert(at, '@llvm.used = appending global [%d x ptr] [%s], section "llvm.metadata"' % (
        len(names), ", ".join("ptr " + p for p in names)))


OVERLAY_FILE_SECTION = re.compile(r'^\.dsstate\$o\d{3}\$m_')
OVERLAY_SLACK = 32


def pad_overlay_sections(lines):
    """Zeroed slack after each overlay file's DS state.

    The ROM aligns an overlay's .bss to 32, so a file's last variable can be followed
    by up to 31 bytes nobody owns, and the port writes there: actor_classes_ov092.cpp
    seats two guard cells past the nine of data_ov092_02132568, in the overlay's
    alignment tail (delinks: d_a_onms.cpp's .bss ends at 0x021325b0, ov092's at
    0x021325c0). Under MSVC those cells landed on bracket bytes and the next file's
    still-zero words. Here each overlay file's section ends with 32 zero bytes of its
    own, so such a write stays inside the file. Returns the number of sections padded."""
    last = {}
    for i, ln in enumerate(lines):
        if not ln.startswith("@") or ', section ".dsstate$o' not in ln:
            continue
        m = IR_GLOBAL_DEF.match(ln)
        if not m or m.group(2).startswith(("external ", "extern_weak ")):
            continue
        sm = IR_SECTION.search(m.group(2))
        if sm and OVERLAY_FILE_SECTION.match(sm.group(1)):
            last[sm.group(1)] = i
    names = []
    for k, (sec, i) in enumerate(sorted(last.items(), key=lambda kv: -kv[1])):
        name = "@__wir_ov_slack.%d" % k
        lines.insert(i + 1, '%s = internal global [%d x i8] zeroinitializer, section "%s", align 1'
                     % (name, OVERLAY_SLACK, sec))
        names.append(name)
    if names:
        add_used(lines, names, max(last.values()) + 1 + len(names))
    return len(names)


def order_ds_sections(lines):
    """DS-named variables in a .dsstate$ section, in ROM address order.

    The port puts each file's DS state into one named section (`#pragma data_seg` /
    `bss_seg`). The ROM's code expects neighbours it shares a run with to stay
    neighbours (Cap_StateDispatch.cpp walks the nine mario-cap state records as one
    18-pair array). MSVC happened to keep the runs the port checks; clang lays a
    section out in first-use order, which does not. Inside each section the DS-named
    definitions go first, by address, then everything else in its own order.
    Returns the number of sections reordered."""
    groups = {}
    for i, ln in enumerate(lines):
        if not ln.startswith("@") or ', section ".dsstate$' not in ln:
            continue
        m = IR_GLOBAL_DEF.match(ln)
        if not m:
            continue
        rest = m.group(2)
        if rest.startswith(("external ", "extern_weak ")) or " comdat" in rest:
            continue
        sm = IR_SECTION.search(rest)
        if not sm:
            continue
        groups.setdefault(sm.group(1), []).append((i, ds_address(m.group(1))))
    n = 0
    for _sec, members in groups.items():
        ds = [x for x in members if x[1] is not None]
        if len(ds) < 2:
            continue
        order = sorted(ds, key=lambda x: (x[1], x[0])) + [x for x in members if x[1] is None]
        if [x[0] for x in order] == [x[0] for x in members]:
            continue
        texts = [lines[i] for i, _a in order]
        for (slot, _a), t in zip(members, texts):
            lines[slot] = t
        n += 1
    return n


def fix_module(text, init_seg=None):
    """Returns (text, n_weak, n_adapted_calls, n_adapters). init_seg: the file's
    `#pragma init_seg` argument (a section name, or compiler/lib/user), if any."""
    lines = text.split("\n")
    decls = {}
    n_weak = 0
    for i, ln in enumerate(lines):
        if ln.startswith("@_ZTV") and " = available_externally " in ln:
            # a speculative vtable copy (-fforce-emit-vtables) becomes a real, mergeable one
            lines[i] = ln = ln.replace(" = available_externally ", " = linkonce_odr ", 1)
            n_weak += 1
            continue
        if ln.startswith(("declare ", "define ")):
            if ln.startswith("define linkonce_odr "):
                lines[i] = ln = "define weak_odr " + ln[len("define linkonce_odr "):]
                n_weak += 1
            d = parse_fn(ln)
            if d:
                decls[d["name"]] = d
    adapters = {}
    defs = []
    n_calls = 0
    for i, ln in enumerate(lines):
        if "call " not in ln or "@" not in ln:
            continue
        m = CALL_LINE.match(ln)
        if not m:
            continue
        rest = m.group(3)
        cm = CALLEE_RE.search(rest)
        if not cm:
            continue
        name = cm.group(1)
        if name.startswith(("@llvm.", '@"llvm.')):
            continue
        pre = rest[:cm.start()]
        if pre.count("(") != pre.count(")"):      # not the callee: an indirect call's argument
            continue
        decl = decls.get(name)
        if decl is None or decl["varargs"]:
            continue
        ptoks = split_top(pre, None)
        if ptoks and ptoks[-1].startswith("("):
            if "..." in ptoks[-1]:
                continue
            cret = last_type(ptoks[:-1])
        else:
            cret = last_type(ptoks)
        if cret is None:
            continue
        end = group_end(rest, cm.end() - 1)
        if end < 0:
            continue
        cargs = []
        ok = True
        for a in split_top(rest[cm.end():end - 1], ","):
            toks = split_top(a.strip(), None)
            if not toks:
                continue
            if toks[0] == "metadata":
                ok = False
                break
            cargs.append((toks[0], [t for t in toks[1:-1] if KEEP_PARAM_ATTR.match(t)]))
        if not ok:
            continue
        if cret == decl["ret"] and [c[0] for c in cargs] == [p[0] for p in decl["params"]]:
            continue
        cret_ext = [t for t in ptoks if t in EXT_ATTR]
        key = (name, cret, tuple(cret_ext), tuple((t, tuple(a)) for t, a in cargs))
        aname = adapters.get(key)
        if aname is None:
            aname = '@"%s.wir%d"' % (_plain(name), len(adapters))
            text_def = make_adapter(aname, name, decl, cret, cret_ext, cargs)
            if text_def is None:
                adapters[key] = False
                continue
            adapters[key] = aname
            defs.append(text_def)
        elif aname is False:
            continue
        # point this call at the adapter (an explicit function type stays: it is the adapter's type)
        new_rest = rest[:cm.start()] + aname + rest[cm.end() - 1:]
        lines[i] = m.group(1) + (m.group(2) or "") + "call " + new_rest
        n_calls += 1
    n_weak += apply_init_seg(lines, init_seg)
    n_weak += unalign_large_arrays(lines)
    n_weak += order_ds_sections(lines)
    n_weak += pad_overlay_sections(lines)
    out = "\n".join(lines)
    if defs:
        out += "\n" + "\n".join(defs)
    return out, n_weak, n_calls, len(defs)
