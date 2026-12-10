/* MSVC <intrin.h> for the wasm32 build: the SSE shims plus the handful of MSVC
 * intrinsics the port uses. The module is single-threaded (DS threads are
 * coroutines), so the Interlocked family is plain read-modify-write. */
#ifndef PORT_WASM_INTRIN_H
#define PORT_WASM_INTRIN_H
#include <emmintrin.h>
#ifdef __cplusplus
extern "C" {
#endif
/* _Interlocked*, _ReadWriteBarrier, _BitScan*, __popcnt, _rotl/_rotr are clang builtins
   under -fms-extensions (single-threaded module: their atomics are trivially right). */
unsigned long long port_wasm_rdtsc(void);
#define __rdtsc() port_wasm_rdtsc()
static __inline__ void __cpuid(int info[4], int leaf) { (void)leaf; info[0] = info[1] = info[2] = info[3] = 0; }
static __inline__ void __cpuidex(int info[4], int leaf, int sub) { (void)leaf; (void)sub; info[0] = info[1] = info[2] = info[3] = 0; }
#ifdef __cplusplus
}
#endif
#endif
