"""Post-link pass over the linked module: turn wasm-ld's signature-mismatch stubs into adapters.

The Windows build declares many functions with one signature and defines them with
another (a `void` declaration of a destructor that returns `this`, a handler declared
with fewer parameters than it takes, ...). On x86 that works: cdecl/thiscall arguments
are 32-bit stack slots the callee reads as it likes, and an unused return register is
ignored. A wasm `call` must match the callee's type exactly, so for each mismatched
DIRECT call wasm-ld routes the caller to a stub named "signature_mismatch:<name>" whose
body is `unreachable`.

This pass rewrites each such stub (its type is the caller's view) into a body that
calls the real definition the way x86 would have:
  * the caller's arguments are laid out as 32-bit slots (i32/f32 one slot, i64/f64 two,
    low half first) and the callee's parameters are read back from those slots, bit for
    bit; slots the caller did not supply read as 0, extra slots are dropped;
  * the callee's result is dropped, zero-filled, truncated/zero-extended or bit-cast to
    the caller's result type (float <-> double converts by value: both came back in ST0).
Indirect calls are not touched here (the wasm2c runtime relaxes call_indirect).
"""
import re
import struct
import sys

from wobj import read_uleb, write_uleb, read_name, write_sleb, VALTYPE, sig_code

I32, I64, F32, F64 = 0x7F, 0x7E, 0x7D, 0x7C

OP_LOCAL_GET, OP_CALL, OP_DROP, OP_END = 0x20, 0x10, 0x1A, 0x0B
OP_I32_CONST, OP_I64_CONST, OP_F32_CONST, OP_F64_CONST = 0x41, 0x42, 0x43, 0x44
OP_I32_WRAP_I64, OP_I64_EXTEND_I32_U = 0xA7, 0xAD
OP_I64_SHL, OP_I64_SHR_U, OP_I64_OR = 0x86, 0x88, 0x84
OP_I32_REINT_F32, OP_I64_REINT_F64, OP_F32_REINT_I32, OP_F64_REINT_I64 = 0xBC, 0xBD, 0xBE, 0xBF
OP_F32_DEMOTE_F64, OP_F64_PROMOTE_F32 = 0xB6, 0xBB


class Module:
    def __init__(self, data):
        if data[:4] != b"\0asm":
            raise ValueError("not a wasm module")
        self.header = data[:8]
        self.sections = []
        p = 8
        while p < len(data):
            sid = data[p]
            p += 1
            size, p = read_uleb(data, p)
            self.sections.append([sid, bytes(data[p:p + size])])
            p += size
        self.types = []
        self.imports = []          # (module, field, kind, type index or None)
        self.func_types = []       # type index per DEFINED function
        self.code_sec = None
        self.bodies = []
        self.names = {}            # function index -> name
        for i, (sid, b) in enumerate(self.sections):
            if sid == 1:
                self._types(b)
            elif sid == 2:
                self._imports(b)
            elif sid == 3:
                n, q = read_uleb(b, 0)
                for _ in range(n):
                    t, q = read_uleb(b, q)
                    self.func_types.append(t)
            elif sid == 10:
                self.code_sec = i
                n, q = read_uleb(b, 0)
                for _ in range(n):
                    sz, q = read_uleb(b, q)
                    self.bodies.append(b[q:q + sz])
                    q += sz
            elif sid == 0:
                name, q = read_name(b, 0)
                if name == "name":
                    self._names(b, q)
        self.n_func_imports = sum(1 for imp in self.imports if imp[2] == 0)

    def _types(self, b):
        n, p = read_uleb(b, 0)
        for _ in range(n):
            assert b[p] == 0x60
            p += 1
            k, p = read_uleb(b, p)
            params = b[p:p + k]
            p += k
            k, p = read_uleb(b, p)
            res = b[p:p + k]
            p += k
            self.types.append((params, res))

    def _imports(self, b):
        n, p = read_uleb(b, 0)
        for _ in range(n):
            mod, p = read_name(b, p)
            fld, p = read_name(b, p)
            kind = b[p]
            p += 1
            t = None
            if kind == 0:
                t, p = read_uleb(b, p)
            elif kind == 1:
                p += 1
                p = _limits(b, p)
            elif kind == 2:
                p = _limits(b, p)
            elif kind == 3:
                p += 2
            elif kind == 4:
                p += 1
                _, p = read_uleb(b, p)
            self.imports.append((mod, fld, kind, t))

    def _names(self, b, p):
        while p < len(b):
            sub = b[p]
            p += 1
            sz, p = read_uleb(b, p)
            end = p + sz
            if sub == 1:
                n, q = read_uleb(b, p)
                for _ in range(n):
                    idx, q = read_uleb(b, q)
                    nm, q = read_name(b, q)
                    self.names[idx] = nm
            p = end

    def func_type(self, idx):
        if idx < self.n_func_imports:
            k = 0
            for imp in self.imports:
                if imp[2] == 0:
                    if k == idx:
                        return self.types[imp[3]]
                    k += 1
        return self.types[self.func_types[idx - self.n_func_imports]]

    def to_bytes(self):
        if self.code_sec is not None:
            body = bytearray(write_uleb(len(self.bodies)))
            for fb in self.bodies:
                body += write_uleb(len(fb)) + fb
            self.sections[self.code_sec][1] = bytes(body)
        out = bytearray(self.header)
        for sid, b in self.sections:
            out.append(sid)
            out += write_uleb(len(b)) + b
        return bytes(out)


def _limits(b, p):
    flags = b[p]
    p += 1
    _, p = read_uleb(b, p)
    if flags & 1:
        _, p = read_uleb(b, p)
    if flags & 0x08:
        _, p = read_uleb(b, p)
    return p


def _slot_bits(k, t, part):
    """Code leaving the i32 bits of one 32-bit slot of parameter k (type t) on the stack."""
    c = bytearray([OP_LOCAL_GET]) + write_uleb(k)
    if t == I32:
        return bytes(c)
    if t == F32:
        return bytes(c + bytes([OP_I32_REINT_F32]))
    if t == F64:
        c.append(OP_I64_REINT_F64)
    if part == 1:
        c += bytes([OP_I64_CONST]) + write_sleb(32) + bytes([OP_I64_SHR_U])
    c.append(OP_I32_WRAP_I64)
    return bytes(c)


def _zero(t):
    if t == I32:
        return bytes([OP_I32_CONST, 0])
    if t == I64:
        return bytes([OP_I64_CONST, 0])
    if t == F32:
        return bytes([OP_F32_CONST]) + struct.pack("<f", 0.0)
    return bytes([OP_F64_CONST]) + struct.pack("<d", 0.0)


def _convert(src, dst):
    """Code converting a value of type src on the stack to type dst."""
    if src == dst:
        return b""
    if {src, dst} == {F32, F64}:
        return bytes([OP_F64_PROMOTE_F32 if dst == F64 else OP_F32_DEMOTE_F64])
    c = bytearray()
    # to integer bits of the same width
    if src == F32:
        c.append(OP_I32_REINT_F32)
        src = I32
    elif src == F64:
        c.append(OP_I64_REINT_F64)
        src = I64
    want_int = I32 if dst in (I32, F32) else I64
    if src == I32 and want_int == I64:
        c.append(OP_I64_EXTEND_I32_U)
    elif src == I64 and want_int == I32:
        c.append(OP_I32_WRAP_I64)
    if dst == F32:
        c.append(OP_F32_REINT_I32)
    elif dst == F64:
        c.append(OP_F64_REINT_I64)
    return bytes(c)


def is_xtor(name):
    """A constructor or destructor, by its Itanium name (with or without the port's __flat)."""
    m = re.match(r"(?:__flat)?_ZNK?", name)
    if not m:
        return False
    p = m.end()
    while p < len(name) and name[p].isdigit():
        n = re.match(r"\d+", name[p:]).group()
        p += len(n) + int(n)
    return bool(re.match(r"[CD][0-3]E", name[p:]))


def adapter_body(caller, callee, callee_index, returns_this=False):
    """caller/callee: (params, results) valtype bytes. Returns a code-section body.

    returns_this: the callee returns nothing, but ARM and MSVC both leave its first argument
    behind as the result (constructors: `p = C1(p)`)."""
    cparams, cres = caller
    rparams, rres = callee
    slots = []
    for k, t in enumerate(cparams):
        if t in (I32, F32):
            slots.append((k, t, 0))
        else:
            slots.append((k, t, 0))
            slots.append((k, t, 1))
    code = bytearray(b"\x00")      # no locals
    si = 0
    for t in rparams:
        if t in (I32, F32):
            if si < len(slots):
                k, st, part = slots[si]
                if st == t:
                    code += bytes([OP_LOCAL_GET]) + write_uleb(k)
                else:
                    code += _slot_bits(k, st, part) + (bytes([OP_F32_REINT_I32]) if t == F32 else b"")
            else:
                code += _zero(t)
            si += 1
        else:
            if si + 1 < len(slots) and slots[si][0] == slots[si + 1][0] and slots[si][2] == 0:
                k, st, _ = slots[si]
                code += bytes([OP_LOCAL_GET]) + write_uleb(k) + _convert(st, t)
            else:
                lo = _slot_bits(*slots[si]) if si < len(slots) else bytes([OP_I32_CONST, 0])
                hi = _slot_bits(*slots[si + 1]) if si + 1 < len(slots) else bytes([OP_I32_CONST, 0])
                code += lo + bytes([OP_I64_EXTEND_I32_U]) + hi + bytes([OP_I64_EXTEND_I32_U])
                code += bytes([OP_I64_CONST]) + write_sleb(32) + bytes([OP_I64_SHL, OP_I64_OR])
                if t == F64:
                    code.append(OP_F64_REINT_I64)
            si += 2
    code += bytes([OP_CALL]) + write_uleb(callee_index)
    if not cres:
        if rres:
            code.append(OP_DROP)
    elif not rres and returns_this and cparams and cparams[0] == I32 and cres[0] == I32:
        code += bytes([OP_LOCAL_GET, 0])
    elif not rres:
        code += _zero(cres[0])
    else:
        code += _convert(rres[0], cres[0])
    code.append(OP_END)
    return bytes(code)


PREFIX = "signature_mismatch:"


def fix_stubs(path, log=None):
    """Rewrite the module at `path` in place. Returns [(stub, target, caller sig, callee sig)]."""
    with open(path, "rb") as f:
        m = Module(f.read())
    by_name = {}
    for idx, nm in m.names.items():
        if not nm.startswith(PREFIX):
            by_name.setdefault(nm, idx)
    done = []
    missing = []
    for idx, nm in sorted(m.names.items()):
        if not nm.startswith(PREFIX) or idx < m.n_func_imports:
            continue
        target = nm[len(PREFIX):]
        real = by_name.get(target)
        if real is None:
            missing.append(target)
            continue
        caller = m.func_type(idx)
        callee = m.func_type(real)
        m.bodies[idx - m.n_func_imports] = adapter_body(caller, callee, real, is_xtor(target))
        done.append((nm, target, sig_code(caller), sig_code(callee)))
    if done:
        with open(path, "wb") as f:
            f.write(m.to_bytes())
    if log:
        log.write("== signature adapters (%d; %d stubs with no definition to adapt to)\n" % (len(done), len(missing)))
        for nm, target, a, b in done:
            log.write("%s\tcaller %s -> callee %s\n" % (target, a, b))
        for t in missing:
            log.write("NO TARGET\t%s\n" % t)
    return done, missing


def imports_of(path):
    with open(path, "rb") as f:
        m = Module(f.read())
    return [(mod, fld, kind, sig_code(m.types[t]) if t is not None else None) for mod, fld, kind, t in m.imports]


if __name__ == "__main__":
    d, miss = fix_stubs(sys.argv[1], sys.stdout)
