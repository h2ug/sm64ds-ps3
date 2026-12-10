"""Error-driven source fixes for the wasm32 build (used by wcc.py).

cl and mwccarm accept a few things clang rejects. Each is a spot where MSVC's own
semantics are clear, so instead of editing the decomp (byte-verified for the DS) or
the generators, wcc.py compiles, reads clang's diagnostics, applies the fix MSVC's
reading implies to the preprocessed text, and compiles again:

  REDECL   one global given different types in different blocks
           (`extern char *gCamera;` here, `extern dCamera_c *gCamera;` there).
           MSVC decorates each with its type and the port's /alternatename rows
           send every spelling to the one datum; on Itanium a global-namespace
           variable's symbol is its bare name, so they are one symbol already and
           only the front end objects. The block-scope declaration becomes
               extern T NAME__wfN __asm__("NAME"); auto &NAME = NAME__wfN;
           (same symbol, its own type, and a local name that shadows the other).
           A file-scope definition that conflicts with an earlier file-scope
           declaration is renamed the same way (its symbol stays NAME).
  LINKAGE  a datum declared extern "C" in one place and C++ in another: for a
           global-namespace variable both spell the same symbol, so the later
           declaration is wrapped in the earlier one's linkage.
  ARRDEF   `T name[];` at namespace scope (inside an extern "C" block): cl reads
           it as a declaration; it gets `extern`.
  PTRSUB   `char *` minus `void *` in C: cl subtracts bytes; the void * side gets
           a (char *) cast.
  GOTO     a goto past an initialisation: clang allows it as a Microsoft
           extension under -fms-compatibility, which the retry turns on.

Positions come from compiling a copy of the .ii whose line markers are blanked
(same line count), so clang reports positions in the .ii itself; fixes never add
or remove newlines, so the markers go back in place afterwards.
"""
import re
import subprocess

DIAG = re.compile(r'^(?P<file>.*?):(?P<line>\d+):(?P<col>\d+):(?:(?P<ranges>(?:\{\d+:\d+-\d+:\d+\})+):)?'
                  r' (?P<kind>error|warning|note|fatal error): (?P<msg>.*)$')
RANGE = re.compile(r'\{(\d+):(\d+)-(\d+):(\d+)\}')
MARKER = re.compile(r'^#\s+\d+\s+"')

R_REDECL = re.compile(r"^(?:redeclaration|redefinition) of '(\w+)' with a different type")
R_LINKAGE = re.compile(r"^declaration of '(\w+)' has a different language linkage")
R_ARRDEF = re.compile(r"^definition of variable with array type needs an explicit size or an initializer")
R_PTRSUB = re.compile(r"^'(.+?)' and '(.+?)' are not pointers to compatible types")
R_GOTO = re.compile(r"^cannot jump from (?:this goto statement|switch statement) to (?:its label|this case label)")
R_PREV = re.compile(r"^previous (?:declaration|definition) is here")

IDENT = re.compile(r'[A-Za-z_]\w*')


class Text:
    """The .ii text (latin-1, byte-transparent) with line/col <-> offset and a brace map."""

    def __init__(self, s):
        self.s = s
        self.starts = [0]
        for m in re.finditer(r'\n', s):
            self.starts.append(m.end())
        self._pairs = None

    def off(self, line, col):
        if line - 1 >= len(self.starts):
            return len(self.s)
        return self.starts[line - 1] + col - 1

    def pairs(self):
        """[(open, close)] for every brace pair, skipping literals and # lines."""
        if self._pairs is not None:
            return self._pairs
        s = self.s
        out, stack = [], []
        i, n = 0, len(s)
        bol = True
        while i < n:
            c = s[i]
            if bol and c == '#':
                j = s.find('\n', i)
                i = n if j < 0 else j
                continue
            if c == '\n':
                bol = True
                i += 1
                continue
            if not c.isspace():
                bol = False
            if c == '"' or c == "'":
                if c == '"' and i > 0 and s[i - 1] == 'R' and (i < 2 or not (s[i - 2].isalnum() or s[i - 2] == '_')):
                    # raw string R"delim( ... )delim"
                    k = s.find('(', i)
                    delim = s[i + 1:k]
                    e = s.find(')' + delim + '"', k)
                    i = n if e < 0 else e + len(delim) + 2
                    continue
                j = i + 1
                while j < n and s[j] != c and s[j] != '\n':
                    j += 2 if s[j] == '\\' else 1
                i = j + 1
                continue
            if c == '{':
                stack.append(i)
            elif c == '}':
                if stack:
                    out.append((stack.pop(), i))
            i += 1
        out.sort()
        self._pairs = out
        return out

    def enclosing(self, x):
        """Brace pairs containing offset x, outermost first."""
        return [p for p in self.pairs() if p[0] < x < p[1]]

    def brace_kind(self, open_):
        head = self.s[max(0, open_ - 300):open_].rstrip()
        if re.search(r'extern\s*"C(?:\+\+)?"$', head):
            return "linkage"
        if re.search(r'\bnamespace(?:\s+[\w:]+)?(?:\s+__attribute__\s*\(\(.*\)\))?$', head):
            return "namespace"
        seg = re.split(r'[;{}()]', head)[-1]
        if re.search(r'\b(?:struct|class|union|enum)\b', seg) and '=' not in seg:
            return "class"
        if head.endswith('='):
            return "init"
        return "block"

    def scope(self, x):
        """'file' (only linkage blocks around x), 'block' (inside a function or
        statement block, no class or namespace around), or 'other'."""
        kinds = [self.brace_kind(o) for o, _ in self.enclosing(x)]
        if any(k in ("namespace", "class", "init") for k in kinds):
            return "other", kinds
        if any(k == "block" for k in kinds):
            return "block", kinds
        return "file", kinds

    def stmt_start(self, x):
        """Start of the declaration statement containing offset x."""
        s = self.s
        i = x
        while i > 0 and s[i - 1] not in ';{}':
            i -= 1
        # skip whitespace, # lines and labels (case X:, default:, access specifiers, user labels)
        while True:
            m = re.compile(r'\s+').match(s, i)
            if m:
                i = m.end()
            if s.startswith('#', i) and (i == 0 or s[i - 1] == '\n'):
                j = s.find('\n', i)
                i = len(s) if j < 0 else j
                continue
            m = re.compile(r'(?:case\b[^;:{}]*?|default|public|private|protected|[A-Za-z_]\w*)\s*:(?!:)').match(s, i)
            if m and not re.match(r'(?:extern|static|const|volatile|unsigned|signed|struct|class|union|enum)\b', s[i:]):
                i = m.end()
                continue
            return i

    def stmt_end(self, x):
        """Offset of the ';' ending the statement that contains x (depth-aware)."""
        s = self.s
        depth = 0
        i = x
        while i < len(s):
            c = s[i]
            if c in '([{':
                depth += 1
            elif c in ')]}':
                depth -= 1
            elif c == ';' and depth <= 0:
                return i
            elif c == '"' or c == "'":
                j = i + 1
                while j < len(s) and s[j] != c and s[j] != '\n':
                    j += 2 if s[j] == '\\' else 1
                i = j
            i += 1
        return -1

    def declarator_end(self, after_ident):
        """Where an asm label goes: the first '=', ';', ',' or '{' at depth <= 0."""
        s = self.s
        depth = 0
        i = after_ident
        while i < len(s):
            c = s[i]
            if c in '([':
                depth += 1
            elif c in ')]':
                depth -= 1
            elif c in '=;,{' and depth <= 0:
                return i
            i += 1
        return -1

    def ident_at(self, x, name):
        """Offset of identifier `name` at or just after x on the same line."""
        s = self.s
        if s.startswith(name, x) and not (x > 0 and (s[x - 1].isalnum() or s[x - 1] == '_')):
            return x
        eol = s.find('\n', x)
        m = re.compile(r'\b' + re.escape(name) + r'\b').search(s, x, len(s) if eol < 0 else eol)
        return m.start() if m else -1


class Fixer:
    def __init__(self, text, is_cxx):
        self.t = Text(text)
        self.is_cxx = is_cxx
        self.edits = []         # (offset, delete_len, insert)
        self.notes = []
        self.counter = 0
        self.need_ms_compat = False
        self.touched = set()

    def _edit(self, off, dlen, ins):
        """Queue a replacement of [off, off+dlen) by ins; refuse overlaps."""
        for o, d, _ in self.edits:
            if d and dlen:
                if off < o + d and o < off + dlen:
                    return False
            elif d:
                if o < off < o + d:
                    return False
            elif dlen:
                if off < o < off + dlen:
                    return False
        self.edits.append((off, dlen, ins))
        return True

    def _fresh(self, name):
        if not self.counter:
            used = [int(v) for v in re.findall(r'__wf(\d+)\b', self.t.s)]
            self.counter = max(used) if used else 0
        self.counter += 1
        return "%s__wf%d" % (name, self.counter)

    def block_extern_to_ref(self, x, name):
        """Block-scope `extern T NAME...;` at identifier offset x -> private name + local reference."""
        t = self.t
        if not self.is_cxx:
            return False
        st = t.stmt_start(x)
        head = t.s[st:x]
        if not re.match(r'extern\b', head) or 'extern "' in head:
            return False
        end = t.stmt_end(x)
        if end < 0:
            return False
        dend = t.declarator_end(x + len(name))
        if dend < 0 or dend > end or t.s[dend] != ';':
            return False          # an initialiser or a second declarator: leave it
        key = ("ref", st)
        if key in self.touched:
            return True
        new = self._fresh(name)
        if not self._edit(x, len(name), new):
            return False
        self._edit(dend, 0, ' __asm__("%s")' % name)
        self._edit(end + 1, 0, ' auto &%s = %s;' % (name, new))
        self.touched.add(key)
        self.notes.append("REDECL " + name)
        return True

    def file_def_rename(self, x, name):
        """File-scope definition/declaration -> private name with asm label NAME."""
        t = self.t
        st = t.stmt_start(x)
        end = t.stmt_end(x)
        dend = t.declarator_end(x + len(name))
        if end < 0 or dend < 0 or dend > end:
            return False
        if re.match(r'\s*\(', t.s[x + len(name):]):
            return False          # a function: its symbol is not its name in C++
        key = ("ren", st)
        if key in self.touched:
            return True
        new = self._fresh(name)
        if not self._edit(x, len(name), new):
            return False
        self._edit(dend, 0, ' __asm__("%s")' % name)
        self.touched.add(key)
        self.notes.append("REDEF " + name)
        return True

    def fix_redecl(self, d, prev):
        name = R_REDECL.match(d["msg"]).group(1)
        t = self.t
        x = t.ident_at(t.off(d["line"], d["col"]), name)
        if x < 0:
            return False
        sc, _ = t.scope(x)
        if sc == "block":
            return self.block_extern_to_ref(x, name)
        if prev is not None:
            px = t.ident_at(t.off(prev["line"], prev["col"]), name)
            if px >= 0 and t.scope(px)[0] == "block":
                return self.block_extern_to_ref(px, name)
        if sc == "file":
            return self.file_def_rename(x, name)
        return False

    def fix_linkage(self, d, prev):
        name = R_LINKAGE.match(d["msg"]).group(1)
        t = self.t
        x = t.ident_at(t.off(d["line"], d["col"]), name)
        if x < 0 or re.match(r'\s*\(', t.s[x + len(name):]):
            return False
        sc, kinds = t.scope(x)
        if sc == "block" and prev is not None:
            return self.block_extern_to_ref(x, name)
        if sc != "file":
            return False
        st = t.stmt_start(x)
        end = t.stmt_end(x)
        if end < 0:
            return False
        head = t.s[st:x]
        m = re.match(r'extern\s*"C"\s*', head)
        in_c_block = False
        for o, _ in t.enclosing(x):
            h = t.s[max(0, o - 40):o].rstrip()
            if re.search(r'extern\s*"C"$', h):
                in_c_block = True
            elif re.search(r'extern\s*"C\+\+"$', h):
                in_c_block = False
        if m:
            # `extern "C" T x;` -> `extern T x;` (C++ linkage, still a declaration)
            ok = self._edit(st, m.end(), "extern ")
        elif in_c_block:
            ok = self._edit(st, 0, 'extern "C++" { ') and self._edit(end + 1, 0, ' }')
        else:
            ok = self._edit(st, 0, 'extern "C" { ') and self._edit(end + 1, 0, ' }')
        if ok:
            self.notes.append("LINKAGE " + name)
        return ok

    def fix_arrdef(self, d):
        t = self.t
        x = t.off(d["line"], d["col"])
        st = t.stmt_start(x)
        head = t.s[st:x]
        if re.match(r'(?:extern|static|typedef)\b', head):
            return False
        if t.scope(x)[0] != "file":
            return False
        if ("arr", st) in self.touched:
            return True
        self.touched.add(("arr", st))
        ok = self._edit(st, 0, "extern ")
        if ok:
            self.notes.append("ARRDEF")
        return ok

    def fix_ptrsub(self, d):
        m = R_PTRSUB.match(d["msg"])
        rs = RANGE.findall(d["ranges"] or "")
        if len(rs) != 2:
            return False
        which = 1 if m.group(2).strip() == "void *" else 0 if m.group(1).strip() == "void *" else -1
        if which < 0:
            return False
        l1, c1, l2, c2 = (int(v) for v in rs[which])
        a = self.t.off(l1, c1)
        b = self.t.off(l2, c2)          # -fdiagnostics-print-source-range-info: end is one past the operand
        ok = self._edit(a, 0, "((char *)(") and self._edit(b, 0, "))")
        if ok:
            self.notes.append("PTRSUB")
        return ok

    def apply(self, diags):
        fixed = 0
        for i, d in enumerate(diags):
            if d["kind"] not in ("error", "fatal error"):
                continue
            msg = d["msg"]
            prev = None
            for n in diags[i + 1:i + 4]:
                if n["kind"] != "note":
                    break
                if R_PREV.match(n["msg"]):
                    prev = n
                    break
            try:
                if R_REDECL.match(msg):
                    fixed += bool(self.fix_redecl(d, prev))
                elif R_LINKAGE.match(msg):
                    fixed += bool(self.fix_linkage(d, prev))
                elif R_ARRDEF.match(msg):
                    fixed += bool(self.fix_arrdef(d))
                elif R_PTRSUB.match(msg):
                    fixed += bool(self.fix_ptrsub(d))
                elif R_GOTO.match(msg):
                    if not self.need_ms_compat:
                        self.need_ms_compat = True
                        fixed += 1
            except (IndexError, ValueError):
                continue
        return fixed

    def result(self):
        s = self.t.s
        for off, dlen, ins in sorted(self.edits, key=lambda e: (e[0], -e[1]), reverse=True):
            s = s[:off] + ins + s[off + dlen:]
        return s


def parse_diags(stderr_text, path):
    out = []
    for ln in stderr_text.splitlines():
        m = DIAG.match(ln)
        if not m or not m.group("file").endswith(path):
            continue
        d = m.groupdict()
        d["line"] = int(d["line"])
        d["col"] = int(d["col"])
        out.append(d)
    return out


FIXABLE = (R_REDECL, R_LINKAGE, R_ARRDEF, R_PTRSUB, R_GOTO)


def has_fixable(stderr_text):
    for ln in stderr_text.splitlines():
        m = DIAG.match(ln)
        if m and m.group("kind") in ("error", "fatal error") and any(r.match(m.group("msg")) for r in FIXABLE):
            return True
    return False


def fix_loop(cmd_prefix, text, fix_path, is_cxx, rounds=8, log=None):
    """cmd_prefix: the compile command without the input file.
    Returns (new_text, extra_flags, notes) -- text with markers restored."""
    lines = text.split("\n")
    markers = {}
    for i, ln in enumerate(lines):
        if MARKER.match(ln):
            markers[i] = ln
            lines[i] = ""
    plain = "\n".join(lines)
    extra = []
    notes = []
    for _ in range(rounds):
        with open(fix_path, "w", encoding="latin-1") as f:
            f.write(plain)
        cmd = cmd_prefix + extra + ["-ferror-limit=0", "-fno-caret-diagnostics", "-fno-color-diagnostics",
                                    "-fdiagnostics-print-source-range-info", "-fsyntax-only", fix_path]
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE)
        err = p.stderr.decode("latin-1")
        if p.returncode == 0:
            break
        diags = parse_diags(err, fix_path)
        fx = Fixer(plain, is_cxx)
        n = fx.apply(diags)
        if fx.need_ms_compat and "-fms-compatibility" not in extra:
            # (with cl's version: below 19 clang drops the char16_t/char32_t keywords)
            extra += ["-fms-compatibility", "-fms-compatibility-version=19.40"]
            notes.append("GOTO")
        if not fx.edits and not (fx.need_ms_compat and n):
            break
        plain = fx.result()
        notes += fx.notes
        if log:
            log("wfix: round: %d fixes" % n)
    out = plain.split("\n")
    if len(out) != len(lines):
        return text, extra, notes + ["LINECOUNT-CHANGED: fixes dropped"]
    for i, ln in markers.items():
        out[i] = ln
    return "\n".join(out), extra, notes
