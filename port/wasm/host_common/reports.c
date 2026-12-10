/* port/wasm/host_common/reports.c -- what the module does that wasm would not allow.
 *
 * The port was written for x86, where calling a function through a pointer of another
 * type works as long as the callee only uses what it was given. wasm traps on that, so
 * the build patches wasm2c's check (w2cgen.py: relax) to call through anyway and report
 * each table slot once here. The x86-64 and PPC64 calling conventions pass arguments in
 * registers, so a spare argument or an ignored result costs nothing there. What does
 * matter is marked "LOOK": an argument the callee reads and nobody passed, int against
 * float, or a result the caller may use and the callee never set. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "host.h"
#include "sm64-types.h"

#define X(i, n) extern const char *const w2c_sm64_t##i;
SM64_FUNC_TYPES(X)
#undef X

static const char *type_name(const void *t)
{
#define X(i, n) if (t == (const void *)w2c_sm64_t##i || (t && !memcmp(t, w2c_sm64_t##i, 32))) return n;
    SM64_FUNC_TYPES(X)
#undef X
    return "?";
}

static const char *verdict(const char *call, const char *fn)
{
    const char *cr = strchr(call, '_'), *fr = strchr(fn, '_');
    if (!cr || !fr) return "LOOK: unknown type";
    size_t nc = (size_t)(cr - call), nf = (size_t)(fr - fn);
    for (size_t i = 0; i < nf; ++i) {
        if (i >= nc) return "LOOK: the function takes an argument nobody passed";
        if (call[i] != fn[i]) return "LOOK: an argument changes type";
    }
    if (strcmp(cr, "_v") && !strcmp(fr, "_v")) return "LOOK: the caller expects a result";
    if (strcmp(cr, "_v") && strcmp(cr, fr)) return "LOOK: the result changes type";
    return nc > nf ? "harmless: spare argument" : "harmless: ignored result";
}

void w2c_host_relaxed_call(uint32_t index, const void *expected, const void *actual)
{
    static uint8_t *seen;
    static uint32_t seen_n;
    if (!seen) {
        seen_n = g_inst.w2c_0x5F_indirect_function_table.size;
        seen = calloc((seen_n + 7) / 8 + 1, 1);
    }
    if (index < seen_n) {
        if (seen[index / 8] & (1u << (index % 8))) return;
        seen[index / 8] |= (uint8_t)(1u << (index % 8));
    }
    char who[160], what[160];
    const void *fn = index < seen_n ? (const void *)g_inst.w2c_0x5F_indirect_function_table.data[index].func : NULL;
    const char *c = type_name(expected), *f = type_name(actual);
    host_log("[host] call_indirect type mismatch at table slot %u: %s (%s), called as %s by %s -- %s\n", index,
             host_place(host_code(fn), what, sizeof what), f, c,
             host_place(host_caller(1), who, sizeof who),   /* 0 is wasm2c's check, which is never inlined */
             verdict(c, f));
    if (getenv("SM64_WASM_TRAP_MISMATCH")) host_fatal("call_indirect type mismatch at slot %u", index);
}

/* w2cgen.py arm_division(): a zero divisor in the module gets the cartridge's answer.
 * Each place is named once, like the Windows build's [div0] lines. */
void w2c_host_div0(void)
{
    static const void *seen[256];
    static int n;
    const void *pc = __builtin_return_address(0);
    for (int i = 0; i < n; ++i)
        if (seen[i] == pc) return;
    if (n == (int)(sizeof seen / sizeof seen[0])) return;
    seen[n++] = pc;
    char who[160];
    host_log("[div0] division by zero in %s -> cartridge answer (first hit at this place)\n",
             host_place(pc, who, sizeof who));
}
