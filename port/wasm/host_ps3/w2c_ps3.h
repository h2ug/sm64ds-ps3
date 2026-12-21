/* port/wasm/host_ps3/w2c_ps3.h -- wasm2c's building blocks, made for the PS3's main processor.
 *
 * build.py includes this at the end of sm64-impl.h, where it takes the place of what wasm2c
 * wrote there. That is right on every machine and slow on this one:
 *
 *   - Every load and store fetched the size and the end of the module's memory and compared.
 *     Now the end is in r14 and nothing compares. An address outside the parts mem.c fills in
 *     stops the program all the same, with an access violation at that place.
 *   - The module's stack pointer lived in memory. This processor waits some forty cycles for a
 *     value it has just stored, and every function with a frame did that. Now it is in r15.
 *   - Floats were moved through the integer registers and the stack, with the same wait.
 *   - trunc, floor, ceil, rint and isnan were calls into the C library.
 *   - Every call through a function pointer compared the function's type first. The Linux build
 *     does that and reports what disagrees (host_common/reports.c).
 *
 * r14 and r15 are set for every thread and coroutine before it enters the module (main.c). All
 * code is compiled with -ffixed-r14 -ffixed-r15; the libraries are not, but they give both
 * registers back as they found them, and nothing in them calls the module.
 *
 * build.py --checked leaves this file out and everything is compared again. */
#ifndef W2C_PS3_H
#define W2C_PS3_H

register uint8_t *g_mem_end __asm__("r14");
register u32 g_module_sp __asm__("r15");

/* ---------------------------------------------------------------- loads and stores */
#define PS3_AT(type, a) (*(type *)(g_mem_end - (a) - sizeof(type)))

#define i32_load_default32(b, n, m, a)     PS3_AT(u32, a)
#define i64_load_default32(b, n, m, a)     PS3_AT(u64, a)
#define f32_load_default32(b, n, m, a)     PS3_AT(f32, a)
#define f64_load_default32(b, n, m, a)     PS3_AT(f64, a)
#define i32_load8_s_default32(b, n, m, a)  ((u32)(s32)PS3_AT(s8, a))
#define i32_load8_u_default32(b, n, m, a)  ((u32)PS3_AT(u8, a))
#define i32_load16_s_default32(b, n, m, a) ((u32)(s32)PS3_AT(s16, a))
#define i32_load16_u_default32(b, n, m, a) ((u32)PS3_AT(u16, a))
#define i64_load8_s_default32(b, n, m, a)  ((u64)(s64)PS3_AT(s8, a))
#define i64_load8_u_default32(b, n, m, a)  ((u64)PS3_AT(u8, a))
#define i64_load16_s_default32(b, n, m, a) ((u64)(s64)PS3_AT(s16, a))
#define i64_load16_u_default32(b, n, m, a) ((u64)PS3_AT(u16, a))
#define i64_load32_s_default32(b, n, m, a) ((u64)(s64)PS3_AT(s32, a))
#define i64_load32_u_default32(b, n, m, a) ((u64)PS3_AT(u32, a))

#define i32_store_default32(b, n, m, a, v)   ((void)(PS3_AT(u32, a) = (v)))
#define i64_store_default32(b, n, m, a, v)   ((void)(PS3_AT(u64, a) = (v)))
#define f32_store_default32(b, n, m, a, v)   ((void)(PS3_AT(f32, a) = (v)))
#define f64_store_default32(b, n, m, a, v)   ((void)(PS3_AT(f64, a) = (v)))
#define i32_store8_default32(b, n, m, a, v)  ((void)(PS3_AT(u8, a) = (u8)(v)))
#define i32_store16_default32(b, n, m, a, v) ((void)(PS3_AT(u16, a) = (u16)(v)))
#define i64_store8_default32(b, n, m, a, v)  ((void)(PS3_AT(u8, a) = (u8)(v)))
#define i64_store16_default32(b, n, m, a, v) ((void)(PS3_AT(u16, a) = (u16)(v)))
#define i64_store32_default32(b, n, m, a, v) ((void)(PS3_AT(u32, a) = (u32)(v)))

/* ------------------------------------------------------------------------ fetching ahead
 * port_host_touch / _touch_w (host/port_host.h). An address that is not mapped is no error for these two. */
#define w2c_port_touch(p, a)   ((void)(p), ({ __asm__ volatile("dcbt 0,%0" : : "r"(g_mem_end - (u32)(a) - 1)); }))
#define w2c_port_touch_w(p, a) ((void)(p), ({ __asm__ volatile("dcbtst 0,%0" : : "r"(g_mem_end - (u32)(a) - 1)); }))

/* ------------------------------------------------------------------ function pointers */
#undef CALL_INDIRECT
#define CALL_INDIRECT(table, t, ft, x, ...) DO_CALL_INDIRECT(table, t, W2C_TABLE_INDEX(x), __VA_ARGS__)

/* ------------------------------------------------------------------- floats to integers
 * The processor's own conversions stop at the ends of the range, as wasm's do. A NaN becomes
 * the smallest integer here and 0 there. (The ones that trap are not used for anything but
 * values in range.) */
static inline s64 ps3_to_s64(double x) { return (s64)x; }   /* fctidz */
static inline s32 ps3_to_s32(double x) { return (s32)x; }   /* fctiwz */

static inline u32 ps3_sat_s32(double x)
{
  s32 r = ps3_to_s32(x);
  if (UNLIKELY(r == INT32_MIN) && x != x) r = 0;
  return (u32)r;
}

static inline u32 ps3_sat_u32(double x)
{
  s64 r = ps3_to_s64(x);
  return r < 0 ? 0 : r > 0xffffffffll ? 0xffffffffu : (u32)r;
}

static inline u64 ps3_sat_s64(double x)
{
  s64 r = ps3_to_s64(x);
  if (UNLIKELY(r == INT64_MIN) && x != x) r = 0;
  return (u64)r;
}

#undef I32_TRUNC_S_F32
#undef I32_TRUNC_S_F64
#undef I32_TRUNC_U_F32
#undef I32_TRUNC_U_F64
#undef I64_TRUNC_S_F32
#undef I64_TRUNC_S_F64
#define I32_TRUNC_S_F32(x) ((u32)ps3_to_s32(x))
#define I32_TRUNC_S_F64(x) ((u32)ps3_to_s32(x))
#define I32_TRUNC_U_F32(x) ((u32)ps3_to_s64(x))
#define I32_TRUNC_U_F64(x) ((u32)ps3_to_s64(x))
#define I64_TRUNC_S_F32(x) ((u64)ps3_to_s64(x))
#define I64_TRUNC_S_F64(x) ((u64)ps3_to_s64(x))
#undef I32_TRUNC_SAT_S_F32
#undef I32_TRUNC_SAT_S_F64
#undef I32_TRUNC_SAT_U_F32
#undef I32_TRUNC_SAT_U_F64
#undef I64_TRUNC_SAT_S_F32
#undef I64_TRUNC_SAT_S_F64
#define I32_TRUNC_SAT_S_F32(x) ps3_sat_s32(x)
#define I32_TRUNC_SAT_S_F64(x) ps3_sat_s32(x)
#define I32_TRUNC_SAT_U_F32(x) ps3_sat_u32(x)
#define I32_TRUNC_SAT_U_F64(x) ps3_sat_u32(x)
#define I64_TRUNC_SAT_S_F32(x) ps3_sat_s64(x)
#define I64_TRUNC_SAT_S_F64(x) ps3_sat_s64(x)

/* ------------------------------------------------------------------------- rounding
 * To an integer and back without leaving the float registers. From 2^23 (2^52) on a float
 * (double) has nothing behind the point and stays what it is, as does a NaN. A zero keeps
 * the sign of what it was rounded from. */
static inline double ps3_round(double x, int towards_zero)
{
  double n, r;
  if (towards_zero) __asm__("fctidz %0,%1" : "=d"(n) : "d"(x));
  else __asm__("fctid %0,%1" : "=d"(n) : "d"(x));
  __asm__("fcfid %0,%1" : "=d"(r) : "d"(n));
  return r == 0 ? x * 0.0 : r;
}

static inline float ps3_roundf(float x, int towards_zero)
{
  double n;
  float r;   /* below 2^23 a float holds it exactly */
  if (towards_zero) __asm__("fctidz %0,%1" : "=d"(n) : "f"(x));
  else __asm__("fctid %0,%1" : "=d"(n) : "f"(x));
  __asm__("fcfid %0,%1" : "=f"(r) : "d"(n));
  return r == 0 ? x * 0.0f : r;
}

static inline float ps3_truncf(float x) { return __builtin_fabsf(x) < 8388608.0f ? ps3_roundf(x, 1) : x + 0.0f; }
static inline float ps3_rintf(float x) { return __builtin_fabsf(x) < 8388608.0f ? ps3_roundf(x, 0) : x + 0.0f; }
static inline float ps3_floorf(float x) { float r = ps3_truncf(x); return r > x ? r - 1.0f : r; }
static inline float ps3_ceilf(float x) { float r = ps3_truncf(x); return r < x ? r + 1.0f : r; }
static inline double ps3_trunc(double x) { return __builtin_fabs(x) < 4503599627370496.0 ? ps3_round(x, 1) : x + 0.0; }
static inline double ps3_rint(double x) { return __builtin_fabs(x) < 4503599627370496.0 ? ps3_round(x, 0) : x + 0.0; }
static inline double ps3_floor(double x) { double r = ps3_trunc(x); return r > x ? r - 1.0 : r; }
static inline double ps3_ceil(double x) { double r = ps3_trunc(x); return r < x ? r + 1.0 : r; }

#define wasm_truncf ps3_truncf
#define wasm_floorf ps3_floorf
#define wasm_ceilf ps3_ceilf
#define wasm_nearbyintf ps3_rintf
#define wasm_trunc ps3_trunc
#define wasm_floor ps3_floor
#define wasm_ceil ps3_ceil
#define wasm_nearbyint ps3_rint
#define wasm_fabsf __builtin_fabsf
#define wasm_fabs __builtin_fabs
#define wasm_sqrtf __builtin_sqrtf   /* fsqrts: build.py says -fno-math-errno */
#define wasm_sqrt __builtin_sqrt
#define wasm_quietf(x) ((x) + 0.0f)
#define wasm_quiet(x) ((x) + 0.0)

#endif
