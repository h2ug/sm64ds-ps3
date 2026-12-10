"""Minimal reader/patcher for wasm relocatable object files (the LLVM 'linking' format).

Only what the alias resolver needs: list a module's undefined/defined symbols with
their function signatures, see which functions it calls directly, and rename
UNDEFINED symbols (function/global imports and undefined data symbols). A rename onto
a name the object already carries merges the two symbols by pointing the relocations
at the existing one. Everything else in the file is copied byte for byte.
"""
import struct

SYM_FUNCTION, SYM_DATA, SYM_GLOBAL, SYM_SECTION, SYM_TAG, SYM_TABLE = range(6)
F_WEAK, F_LOCAL, F_HIDDEN, F_UNDEFINED, F_EXPORTED, F_EXPLICIT_NAME = 0x1, 0x2, 0x4, 0x10, 0x20, 0x40


def read_uleb(b, p):
    r = 0
    s = 0
    while True:
        x = b[p]
        p += 1
        r |= (x & 0x7F) << s
        if not x & 0x80:
            return r, p
        s += 7


def read_sleb(b, p):
    r = 0
    s = 0
    while True:
        x = b[p]
        p += 1
        r |= (x & 0x7F) << s
        s += 7
        if not x & 0x80:
            if x & 0x40:
                r -= 1 << s
            return r, p


def write_sleb(v):
    out = bytearray()
    while True:
        x = v & 0x7F
        v >>= 7
        if (v == 0 and not x & 0x40) or (v == -1 and x & 0x40):
            out.append(x)
            return bytes(out)
        out.append(x | 0x80)


# relocation types that carry an addend (llvm/BinaryFormat/WasmRelocs.def)
RELOC_ADDEND = {3, 4, 5, 8, 9, 11, 14, 15, 16, 17, 21, 22, 23, 25}
R_FUNCTION_INDEX_LEB = 0     # a `call`: the symbol is called directly
R_TYPE_INDEX_LEB = 6         # index is a TYPE index, not a symbol
RELOC_TABLE_INDEX = {1, 2, 12, 18, 19, 24}   # the function's address is taken
# relocations that resolve to a memory address (symbol + addend)
RELOC_MEMORY = {3, 4, 5, 11, 14, 15, 16, 17, 21, 23, 25}
VALTYPE = {0x7F: "i", 0x7E: "j", 0x7D: "f", 0x7C: "d", 0x7B: "V", 0x70: "F", 0x6F: "E"}


def sig_code(sig):
    """(params, results) of valtype bytes -> 'ii_v' style text."""
    params, results = sig
    return "".join(VALTYPE.get(t, "?") for t in params) + "_" + ("".join(VALTYPE.get(t, "?") for t in results) or "v")


def write_uleb(v):
    out = bytearray()
    while True:
        x = v & 0x7F
        v >>= 7
        if v:
            out.append(x | 0x80)
        else:
            out.append(x)
            return bytes(out)


def read_name(b, p):
    n, p = read_uleb(b, p)
    return b[p:p + n].decode("utf-8", "replace"), p + n


def enc_name(s):
    raw = s.encode("utf-8")
    return write_uleb(len(raw)) + raw


def _skip_limits(b, p):
    flags = b[p]
    p += 1
    _, p = read_uleb(b, p)
    if flags & 1:
        _, p = read_uleb(b, p)
    if flags & 0x08:  # custom page size proposal
        _, p = read_uleb(b, p)
    return p


class WasmObject:
    def __init__(self, data):
        if data[:4] != b"\0asm":
            raise ValueError("not a wasm module")
        self.header = data[:8]
        self.sections = []  # list of [id, payload(bytes)]
        p = 8
        while p < len(data):
            sid = data[p]
            p += 1
            size, p = read_uleb(data, p)
            self.sections.append([sid, data[p:p + size]])
            p += size
        self._parse()

    def _parse(self):
        self.imports = []  # (module, field, kind, desc_bytes)
        self.import_sec = None
        self.linking_sec = None
        self.types = []          # [(params bytes, results bytes)]
        self.func_types = []     # type index of each DEFINED function, in order
        self.reloc_secs = {}     # section index -> (target section, [[type, offset, index, addend]])
        for i, (sid, payload) in enumerate(self.sections):
            if sid == 2:
                self.import_sec = i
                self.imports = self._parse_imports(payload)
            elif sid == 1:
                self.types = self._parse_types(payload)
            elif sid == 3:
                n, q = read_uleb(payload, 0)
                for _ in range(n):
                    t, q = read_uleb(payload, q)
                    self.func_types.append(t)
            elif sid == 0:
                name, q = read_name(payload, 0)
                if name == "linking":
                    self.linking_sec = i
                elif name.startswith("reloc."):
                    self.reloc_secs[i] = self._parse_relocs(payload, q)
        self.func_imports = [k for k, imp in enumerate(self.imports) if imp[2] == 0]
        self.global_imports = [k for k, imp in enumerate(self.imports) if imp[2] == 3]
        self.symbols = self._parse_symbols() if self.linking_sec is not None else []

    @staticmethod
    def _parse_types(b):
        n, p = read_uleb(b, 0)
        out = []
        for _ in range(n):
            form = b[p]
            p += 1
            if form != 0x60:
                raise ValueError("type form 0x%x" % form)
            k, p = read_uleb(b, p)
            params = bytes(b[p:p + k])
            p += k
            k, p = read_uleb(b, p)
            results = bytes(b[p:p + k])
            p += k
            out.append((params, results))
        return out

    @staticmethod
    def _parse_relocs(b, q):
        target, q = read_uleb(b, q)
        cnt, q = read_uleb(b, q)
        ents = []
        for _ in range(cnt):
            t, q = read_uleb(b, q)
            off, q = read_uleb(b, q)
            idx, q = read_uleb(b, q)
            add = None
            if t in RELOC_ADDEND:
                add, q = read_sleb(b, q)
            ents.append([t, off, idx, add])
        return target, ents

    def _encode_relocs(self, secidx):
        payload = self.sections[secidx][1]
        name, _ = read_name(payload, 0)
        target, ents = self.reloc_secs[secidx]
        out = bytearray(enc_name(name)) + write_uleb(target) + write_uleb(len(ents))
        for t, off, idx, add in ents:
            out += write_uleb(t) + write_uleb(off) + write_uleb(idx)
            if t in RELOC_ADDEND:
                out += write_sleb(add)
        return bytes(out)

    def sym_sig(self, s):
        """(params, results) of a function symbol, or None."""
        if s["kind"] != SYM_FUNCTION:
            return None
        if s["flags"] & F_UNDEFINED:
            imp = s.get("import")
            if imp is None:
                return None
            desc = self.imports[imp][3]
            t, _ = read_uleb(desc, 1)
            return self.types[t]
        k = s["index"] - len(self.func_imports)
        if 0 <= k < len(self.func_types):
            return self.types[self.func_types[k]]
        return None

    def code_refs(self):
        """Names of symbols that relocations in the CODE section refer to: what this
        object's functions call or take the address of (data tables such as vtables
        excluded)."""
        out = set()
        for target, ents in self.reloc_secs.values():
            if target >= len(self.sections) or self.sections[target][0] != 10:
                continue
            for t, _off, idx, _add in ents:
                if t != R_TYPE_INDEX_LEB and idx < len(self.symbols):
                    n = self.symbols[idx]["name"]
                    if n:
                        out.add(n)
        return out

    def called_directly(self):
        """Indices of symbols that some `call` instruction in this object targets."""
        out = set()
        for target, ents in self.reloc_secs.values():
            for t, _off, idx, _add in ents:
                if t == R_FUNCTION_INDEX_LEB:
                    out.add(idx)
        return out

    def address_taken(self):
        """Indices of symbols whose (table) address this object uses."""
        return {e[2] for _t, ents in self.reloc_secs.values() for e in ents if e[0] in RELOC_TABLE_INDEX}

    def split_calls(self, pos, new_name):
        """Give the direct calls of the undefined function symbol at `pos` a symbol of their
        own, `new_name`: the same import, so the same signature. Its address stays with the
        old symbol."""
        s = self.symbols[pos]
        t = dict(s, name=new_name, flags=s["flags"] | F_EXPLICIT_NAME, explicit=True, pos=len(self.symbols))
        self.symbols.append(t)
        for secidx, (_target, ents) in self.reloc_secs.items():
            hit = False
            for e in ents:
                if e[0] == R_FUNCTION_INDEX_LEB and e[2] == pos:
                    e[2] = t["pos"]
                    hit = True
            if hit:
                self.sections[secidx][1] = self._encode_relocs(secidx)
        self._rewrite_tables()

    @staticmethod
    def _parse_imports(b):
        n, p = read_uleb(b, 0)
        out = []
        for _ in range(n):
            mod, p = read_name(b, p)
            fld, p = read_name(b, p)
            kind = b[p]
            start = p
            p += 1
            if kind == 0:
                _, p = read_uleb(b, p)
            elif kind == 1:
                p += 1  # reftype
                p = _skip_limits(b, p)
            elif kind == 2:
                p = _skip_limits(b, p)
            elif kind == 3:
                p += 2
            elif kind == 4:
                p += 1
                _, p = read_uleb(b, p)
            else:
                raise ValueError("unknown import kind %d" % kind)
            out.append([mod, fld, kind, b[start:p]])
        return out

    def segments(self):
        """[(name, alignment_log2, flags)] of the data segments (linking subsection 5)."""
        if self.linking_sec is None:
            return []
        payload, p = self._linking_payload()
        _ver, p = read_uleb(payload, p)
        while p < len(payload):
            st = payload[p]
            p += 1
            ln, p = read_uleb(payload, p)
            if st == 5:
                cnt, q = read_uleb(payload, p)
                out = []
                for _ in range(cnt):
                    name, q = read_name(payload, q)
                    align, q = read_uleb(payload, q)
                    flags, q = read_uleb(payload, q)
                    out.append((name, align, flags))
                return out
            p += ln
        return []

    def retain_segments(self, pred):
        """Sets WASM_SEG_FLAG_RETAIN (4) on the data segments whose name satisfies pred,
        so --gc-sections keeps them. Returns how many changed."""
        if self.linking_sec is None:
            return 0
        payload, p = self._linking_payload()
        _ver, p = read_uleb(payload, p)
        while p < len(payload):
            st = payload[p]
            head = p
            p += 1
            ln, body = read_uleb(payload, p)
            end = body + ln
            if st != 5:
                p = end
                continue
            cnt, q = read_uleb(payload, body)
            ents = []
            changed = 0
            for _ in range(cnt):
                name, q = read_name(payload, q)
                align, q = read_uleb(payload, q)
                flags, q = read_uleb(payload, q)
                if pred(name) and not flags & 4:
                    flags |= 4
                    changed += 1
                ents.append((name, align, flags))
            if not changed:
                return 0
            sub = bytearray(write_uleb(cnt))
            for name, align, flags in ents:
                nb = name.encode("utf-8")
                sub += write_uleb(len(nb)) + nb + write_uleb(align) + write_uleb(flags)
            new = bytes(payload[:head]) + bytes([5]) + write_uleb(len(sub)) + bytes(sub) + bytes(payload[end:])
            self.sections[self.linking_sec][1] = new
            return changed
        return 0

    def _linking_payload(self):
        payload = self.sections[self.linking_sec][1]
        _, q = read_name(payload, 0)
        return payload, q

    def _parse_symbols(self):
        payload, p = self._linking_payload()
        _ver, p = read_uleb(payload, p)
        syms = []
        while p < len(payload):
            st = payload[p]
            p += 1
            ln, p = read_uleb(payload, p)
            end = p + ln
            if st == 8:
                cnt, q = read_uleb(payload, p)
                for _ in range(cnt):
                    kind = payload[q]
                    q += 1
                    flags, q = read_uleb(payload, q)
                    s = {"kind": kind, "flags": flags, "name": None, "index": None, "explicit": False,
                         "pos": len(syms)}
                    if kind in (SYM_FUNCTION, SYM_GLOBAL, SYM_TAG, SYM_TABLE):
                        idx, q = read_uleb(payload, q)
                        s["index"] = idx
                        if not (flags & F_UNDEFINED) or (flags & F_EXPLICIT_NAME):
                            s["name"], q = read_name(payload, q)
                            s["explicit"] = True
                        else:
                            # name is the import's field name
                            imps = self.func_imports if kind == SYM_FUNCTION else (
                                self.global_imports if kind == SYM_GLOBAL else [])
                            if kind in (SYM_FUNCTION, SYM_GLOBAL) and idx < len(imps):
                                s["name"] = self.imports[imps[idx]][1]
                                s["import"] = imps[idx]
                    elif kind == SYM_DATA:
                        s["name"], q = read_name(payload, q)
                        s["explicit"] = True
                        if not (flags & F_UNDEFINED):
                            seg, q = read_uleb(payload, q)
                            off, q = read_uleb(payload, q)
                            size, q = read_uleb(payload, q)
                            s["seg"] = (seg, off, size)
                    elif kind == SYM_SECTION:
                        s["index"], q = read_uleb(payload, q)
                    else:
                        raise ValueError("unknown symbol kind %d" % kind)
                    syms.append(s)
            p = end
        return syms

    def undefined(self):
        return [s for s in self.symbols if s["flags"] & F_UNDEFINED and s["name"]
                and s["kind"] in (SYM_FUNCTION, SYM_DATA, SYM_GLOBAL)]

    def defined(self):
        return [s for s in self.symbols if not (s["flags"] & F_UNDEFINED) and s["name"]
                and not (s["flags"] & F_LOCAL) and s["kind"] in (SYM_FUNCTION, SYM_DATA, SYM_GLOBAL)]

    def rename_undefined(self, mapping, on_conflict=None, addends=None):
        """mapping: old_name -> new_name for undefined symbols. Returns the count renamed.

        When the new name is already a symbol of this object the two are merged: the
        relocations move to the existing symbol and the renamed one is retired under a
        unique weak name. Two FUNCTIONS are merged when their signatures agree or when the
        renamed one is never called here (an address has no arity, and it must be THE
        function's address: the port compares them); otherwise, since a `call` takes its
        arity from the callee, on_conflict(old, new, sig) supplies a different name for
        the reference (None leaves it alone).
        addends: old_name -> bytes added to every memory relocation against it (the new
        name's address plus that offset is what the old name stood for)."""
        changed = 0
        called = self.called_directly()
        merged = {}   # retired symbol position -> surviving position
        shifted = {}  # renamed symbol position -> addend delta
        by_name = {}
        for s in self.symbols:
            if s["name"] and not (s["flags"] & F_LOCAL) and s["kind"] != SYM_SECTION:
                by_name.setdefault(s["name"], s["pos"])
        for s in self.symbols:
            if not (s["flags"] & F_UNDEFINED) or s["name"] not in mapping:
                continue
            old = s["name"]
            new = mapping[old]
            hit = by_name.get(new)
            if hit is not None and hit != s["pos"]:
                other = self.symbols[hit]
                if other["kind"] != s["kind"] or (
                        s["kind"] == SYM_FUNCTION and s["pos"] in called
                        and self.sym_sig(other) != self.sym_sig(s)):
                    alt = on_conflict(old, new, self.sym_sig(s)) if on_conflict else None
                    if not alt:
                        continue
                    new = alt
                    hit = by_name.get(new)
            if addends and addends.get(old):
                shifted[s["pos"]] = addends[old]
            if hit is not None and hit != s["pos"]:
                merged[s["pos"]] = hit
                new = "__wlink_retired_%d_%s" % (s["pos"], old)
                s["flags"] |= F_WEAK
            if "import" in s and not s["explicit"]:
                self.imports[s["import"]][1] = new
            del_pos = by_name.get(old)
            if del_pos == s["pos"]:
                del by_name[old]
            s["name"] = new
            by_name.setdefault(new, s["pos"])
            changed += 1
        if not changed:
            return 0
        if merged or shifted:
            for secidx, (target, ents) in self.reloc_secs.items():
                hit = False
                for e in ents:
                    if e[0] == R_TYPE_INDEX_LEB:
                        continue
                    if e[2] in shifted and e[0] in RELOC_MEMORY:
                        e[3] += shifted[e[2]]
                        hit = True
                    if e[2] in merged:
                        e[2] = merged[e[2]]
                        hit = True
                if hit:
                    self.sections[secidx][1] = self._encode_relocs(secidx)
        self._rewrite_tables()
        return changed

    def demote_defined(self, name, new_name):
        """Make this object's definition of `name` file-local under `new_name` (another
        object's definition wins the link). Returns True if it was here."""
        for s in self.symbols:
            if s["name"] == name and not (s["flags"] & F_UNDEFINED) and not (s["flags"] & F_LOCAL):
                s["name"] = new_name
                s["flags"] = (s["flags"] & ~(F_WEAK | F_EXPORTED)) | F_LOCAL
                self._rewrite_tables()
                return True
        return False

    def _rewrite_tables(self):
        # Rebuild the import section.
        if self.import_sec is not None:
            body = bytearray(write_uleb(len(self.imports)))
            for mod, fld, kind, desc in self.imports:
                body += enc_name(mod) + enc_name(fld) + desc
            self.sections[self.import_sec][1] = bytes(body)
        # Rebuild the symbol table subsection.
        payload, p = self._linking_payload()
        head = payload[:p]
        ver, p2 = read_uleb(payload, p)
        out = bytearray(head) + write_uleb(ver)
        q = p2
        while q < len(payload):
            st = payload[q]
            q += 1
            ln, q = read_uleb(payload, q)
            sub = payload[q:q + ln]
            q += ln
            if st == 8:
                sub = self._encode_symtab()
            out += bytes([st]) + write_uleb(len(sub)) + sub
        self.sections[self.linking_sec][1] = bytes(out)

    def _encode_symtab(self):
        body = bytearray(write_uleb(len(self.symbols)))
        for s in self.symbols:
            kind, flags = s["kind"], s["flags"]
            body.append(kind)
            body += write_uleb(flags)
            if kind in (SYM_FUNCTION, SYM_GLOBAL, SYM_TAG, SYM_TABLE):
                body += write_uleb(s["index"])
                if not (flags & F_UNDEFINED) or (flags & F_EXPLICIT_NAME):
                    body += enc_name(s["name"])
            elif kind == SYM_DATA:
                body += enc_name(s["name"])
                if not (flags & F_UNDEFINED):
                    seg, off, size = s["seg"]
                    body += write_uleb(seg) + write_uleb(off) + write_uleb(size)
            elif kind == SYM_SECTION:
                body += write_uleb(s["index"])
        return bytes(body)

    def to_bytes(self):
        out = bytearray(self.header)
        for sid, payload in self.sections:
            out.append(sid)
            out += write_uleb(len(payload))
            out += payload
        return bytes(out)
