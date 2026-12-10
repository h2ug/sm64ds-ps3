/* wasm32 build of hal/pmf_tc.h. On Windows a thiscall member takes its receiver in
 * ECX while the flat ROM function reads it off the stack, so hal/pmf_tc.cpp writes an
 * x86 stub between the two. The wasm C++ ABI passes `this` as the first parameter of
 * a member, exactly as the flat cdecl(this) function takes it, so the function itself
 * is its own entry and there is nothing to make, pin or rebuild. */
#include "hal/pmf_tc.h"

extern "C" {
void *port_pmf_tc(const void *flat) { return (void *)flat; }
void port_pmf_tc_cells(void *, const int *, int) {}
int port_pmf_tc_pinned(void) { return 1; }
unsigned port_pmf_tc_base(void) { return 0; }
int port_pmf_tc_count(void) { return 0; }
void port_pmf_tc_entry(int, unsigned *flat, unsigned *stub)
{
    if (flat) *flat = 0;
    if (stub) *stub = 0;
}
int port_pmf_tc_rebuild(const unsigned *, int) { return -1; }
}
