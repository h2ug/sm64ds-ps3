/* SSE subset for the wasm32 build, in clang vector extensions. Built without
 * -msimd128, so LLVM scalarises every operation: the wasm module (and the C that
 * wasm2c makes of it for the PS3) holds only plain arithmetic. Semantics follow the
 * Intel definitions for the intrinsics the port uses (see port/wasm/README). */
#ifndef PORT_WASM_XMMINTRIN_H
#define PORT_WASM_XMMINTRIN_H

typedef float __m128 __attribute__((__vector_size__(16), __aligned__(16)));
typedef float __m128_u __attribute__((__vector_size__(16), __aligned__(1)));
typedef float __v4sf __attribute__((__vector_size__(16)));
typedef int __v4si __attribute__((__vector_size__(16)));
typedef unsigned int __v4su __attribute__((__vector_size__(16)));

#define PW_SSE static __inline__ __attribute__((__always_inline__, __nodebug__))

#define _MM_SHUFFLE(z, y, x, w) (((z) << 6) | ((y) << 4) | ((x) << 2) | (w))

PW_SSE __m128 _mm_setzero_ps(void) { return (__m128){0.f, 0.f, 0.f, 0.f}; }
PW_SSE __m128 _mm_set1_ps(float w) { return (__m128){w, w, w, w}; }
PW_SSE __m128 _mm_set_ps1(float w) { return (__m128){w, w, w, w}; }
PW_SSE __m128 _mm_set_ps(float z, float y, float x, float w) { return (__m128){w, x, y, z}; }
PW_SSE __m128 _mm_setr_ps(float z, float y, float x, float w) { return (__m128){z, y, x, w}; }
PW_SSE __m128 _mm_set_ss(float w) { return (__m128){w, 0.f, 0.f, 0.f}; }
PW_SSE __m128 _mm_add_ps(__m128 a, __m128 b) { return a + b; }
PW_SSE __m128 _mm_sub_ps(__m128 a, __m128 b) { return a - b; }
PW_SSE __m128 _mm_mul_ps(__m128 a, __m128 b) { return a * b; }
PW_SSE __m128 _mm_div_ps(__m128 a, __m128 b) { return a / b; }
PW_SSE __m128 _mm_add_ss(__m128 a, __m128 b) { a[0] += b[0]; return a; }
PW_SSE __m128 _mm_sub_ss(__m128 a, __m128 b) { a[0] -= b[0]; return a; }
PW_SSE __m128 _mm_mul_ss(__m128 a, __m128 b) { a[0] *= b[0]; return a; }
PW_SSE __m128 _mm_div_ss(__m128 a, __m128 b) { a[0] /= b[0]; return a; }
PW_SSE __m128 _mm_and_ps(__m128 a, __m128 b) { return (__m128)((__v4su)a & (__v4su)b); }
PW_SSE __m128 _mm_or_ps(__m128 a, __m128 b) { return (__m128)((__v4su)a | (__v4su)b); }
PW_SSE __m128 _mm_xor_ps(__m128 a, __m128 b) { return (__m128)((__v4su)a ^ (__v4su)b); }
PW_SSE __m128 _mm_andnot_ps(__m128 a, __m128 b) { return (__m128)(~(__v4su)a & (__v4su)b); }
/* comparisons: all-ones lanes where true (ordered compares are false on NaN) */
PW_SSE __m128 _mm_cmpeq_ps(__m128 a, __m128 b) { return (__m128)(a == b); }
PW_SSE __m128 _mm_cmpneq_ps(__m128 a, __m128 b) { return (__m128)(a != b); }
PW_SSE __m128 _mm_cmplt_ps(__m128 a, __m128 b) { return (__m128)(a < b); }
PW_SSE __m128 _mm_cmple_ps(__m128 a, __m128 b) { return (__m128)(a <= b); }
PW_SSE __m128 _mm_cmpgt_ps(__m128 a, __m128 b) { return (__m128)(a > b); }
PW_SSE __m128 _mm_cmpge_ps(__m128 a, __m128 b) { return (__m128)(a >= b); }
/* minps/maxps: the second operand when either is NaN or both are zero */
PW_SSE __m128 _mm_min_ps(__m128 a, __m128 b)
{ __m128 r; for (int i = 0; i < 4; ++i) r[i] = a[i] < b[i] ? a[i] : b[i]; return r; }
PW_SSE __m128 _mm_max_ps(__m128 a, __m128 b)
{ __m128 r; for (int i = 0; i < 4; ++i) r[i] = a[i] > b[i] ? a[i] : b[i]; return r; }
PW_SSE __m128 _mm_sqrt_ps(__m128 a)
{ __m128 r; for (int i = 0; i < 4; ++i) r[i] = __builtin_sqrtf(a[i]); return r; }
PW_SSE __m128 _mm_rcp_ps(__m128 a) { return (__m128){1.f, 1.f, 1.f, 1.f} / a; }
PW_SSE __m128 _mm_rsqrt_ps(__m128 a) { return (__m128){1.f, 1.f, 1.f, 1.f} / _mm_sqrt_ps(a); }
PW_SSE int _mm_movemask_ps(__m128 a)
{ __v4su v = (__v4su)a; return (int)((v[0] >> 31) | ((v[1] >> 31) << 1) | ((v[2] >> 31) << 2) | ((v[3] >> 31) << 3)); }
PW_SSE float _mm_cvtss_f32(__m128 a) { return a[0]; }
PW_SSE __m128 _mm_loadu_ps(const float *p) { __m128 r; __builtin_memcpy(&r, p, 16); return r; }
PW_SSE __m128 _mm_load_ps(const float *p) { __m128 r; __builtin_memcpy(&r, p, 16); return r; }
PW_SSE __m128 _mm_load_ss(const float *p) { return (__m128){*p, 0.f, 0.f, 0.f}; }
PW_SSE __m128 _mm_load1_ps(const float *p) { return _mm_set1_ps(*p); }
PW_SSE void _mm_storeu_ps(float *p, __m128 a) { __builtin_memcpy(p, &a, 16); }
PW_SSE void _mm_store_ps(float *p, __m128 a) { __builtin_memcpy(p, &a, 16); }
PW_SSE void _mm_store_ss(float *p, __m128 a) { *p = a[0]; }
PW_SSE __m128 _mm_unpacklo_ps(__m128 a, __m128 b) { return __builtin_shufflevector(a, b, 0, 4, 1, 5); }
PW_SSE __m128 _mm_unpackhi_ps(__m128 a, __m128 b) { return __builtin_shufflevector(a, b, 2, 6, 3, 7); }
PW_SSE __m128 _mm_movehl_ps(__m128 a, __m128 b) { return __builtin_shufflevector(a, b, 6, 7, 2, 3); }
PW_SSE __m128 _mm_movelh_ps(__m128 a, __m128 b) { return __builtin_shufflevector(a, b, 0, 1, 4, 5); }
#define _mm_shuffle_ps(a, b, imm) \
    ((__m128)__builtin_shufflevector((__v4sf)(__m128)(a), (__v4sf)(__m128)(b), \
        (imm) & 3, ((imm) >> 2) & 3, 4 + (((imm) >> 4) & 3), 4 + (((imm) >> 6) & 3)))
PW_SSE void _mm_pause(void) {}
PW_SSE void _mm_sfence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
#define _MM_HINT_T0 1
#define _MM_HINT_T1 2
#define _MM_HINT_T2 3
#define _MM_HINT_NTA 0
#define _mm_prefetch(p, hint) ((void)(p))
#define _MM_TRANSPOSE4_PS(r0, r1, r2, r3) do { \
    __m128 _t0 = _mm_unpacklo_ps((r0), (r1)), _t1 = _mm_unpacklo_ps((r2), (r3)); \
    __m128 _t2 = _mm_unpackhi_ps((r0), (r1)), _t3 = _mm_unpackhi_ps((r2), (r3)); \
    (r0) = _mm_movelh_ps(_t0, _t1); (r1) = _mm_movehl_ps(_t1, _t0); \
    (r2) = _mm_movelh_ps(_t2, _t3); (r3) = _mm_movehl_ps(_t3, _t2); } while (0)

#endif
