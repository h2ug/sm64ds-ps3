/* SSE2 subset for the wasm32 build; see xmmintrin.h. */
#ifndef PORT_WASM_EMMINTRIN_H
#define PORT_WASM_EMMINTRIN_H
#include <xmmintrin.h>

typedef long long __m128i __attribute__((__vector_size__(16), __aligned__(16)));
typedef long long __m128i_u __attribute__((__vector_size__(16), __aligned__(1)));
typedef double __m128d __attribute__((__vector_size__(16), __aligned__(16)));
typedef long long __v2di __attribute__((__vector_size__(16)));
typedef short __v8hi __attribute__((__vector_size__(16)));
typedef unsigned short __v8hu __attribute__((__vector_size__(16)));
typedef char __v16qi __attribute__((__vector_size__(16)));
typedef signed char __v16qs __attribute__((__vector_size__(16)));
typedef unsigned char __v16qu __attribute__((__vector_size__(16)));

PW_SSE __m128i _mm_setzero_si128(void) { return (__m128i){0, 0}; }
PW_SSE __m128i _mm_set1_epi32(int i) { return (__m128i)(__v4si){i, i, i, i}; }
PW_SSE __m128i _mm_set1_epi16(short w)
{ return (__m128i)(__v8hi){w, w, w, w, w, w, w, w}; }
PW_SSE __m128i _mm_set1_epi8(char b)
{ return (__m128i)(__v16qi){b, b, b, b, b, b, b, b, b, b, b, b, b, b, b, b}; }
PW_SSE __m128i _mm_set_epi32(int i3, int i2, int i1, int i0) { return (__m128i)(__v4si){i0, i1, i2, i3}; }
PW_SSE __m128i _mm_setr_epi32(int i0, int i1, int i2, int i3) { return (__m128i)(__v4si){i0, i1, i2, i3}; }
PW_SSE __m128i _mm_loadu_si128(const void *p) { __m128i r; __builtin_memcpy(&r, p, 16); return r; }
PW_SSE __m128i _mm_load_si128(const void *p) { __m128i r; __builtin_memcpy(&r, p, 16); return r; }
PW_SSE void _mm_storeu_si128(void *p, __m128i a) { __builtin_memcpy(p, &a, 16); }
PW_SSE void _mm_store_si128(void *p, __m128i a) { __builtin_memcpy(p, &a, 16); }
PW_SSE __m128i _mm_and_si128(__m128i a, __m128i b) { return a & b; }
PW_SSE __m128i _mm_or_si128(__m128i a, __m128i b) { return a | b; }
PW_SSE __m128i _mm_xor_si128(__m128i a, __m128i b) { return a ^ b; }
PW_SSE __m128i _mm_andnot_si128(__m128i a, __m128i b) { return ~a & b; }
PW_SSE __m128i _mm_cmpeq_epi32(__m128i a, __m128i b) { return (__m128i)((__v4si)a == (__v4si)b); }
PW_SSE __m128i _mm_cmpeq_epi16(__m128i a, __m128i b) { return (__m128i)((__v8hi)a == (__v8hi)b); }
PW_SSE __m128i _mm_cmpeq_epi8(__m128i a, __m128i b) { return (__m128i)((__v16qs)a == (__v16qs)b); }
PW_SSE __m128i _mm_cmpgt_epi32(__m128i a, __m128i b) { return (__m128i)((__v4si)a > (__v4si)b); }
PW_SSE __m128i _mm_cmplt_epi32(__m128i a, __m128i b) { return (__m128i)((__v4si)a < (__v4si)b); }
PW_SSE __m128i _mm_add_epi32(__m128i a, __m128i b) { return (__m128i)((__v4su)a + (__v4su)b); }
PW_SSE __m128i _mm_sub_epi32(__m128i a, __m128i b) { return (__m128i)((__v4su)a - (__v4su)b); }
PW_SSE __m128i _mm_add_epi16(__m128i a, __m128i b) { return (__m128i)((__v8hu)a + (__v8hu)b); }
PW_SSE __m128i _mm_sub_epi16(__m128i a, __m128i b) { return (__m128i)((__v8hu)a - (__v8hu)b); }
PW_SSE __m128i _mm_add_epi8(__m128i a, __m128i b) { return (__m128i)((__v16qu)a + (__v16qu)b); }
/* shifts by immediate: a count past the lane width gives 0 (arithmetic: the sign) */
PW_SSE __m128i _mm_srli_epi32(__m128i a, int n)
{ return n > 31 ? _mm_setzero_si128() : (__m128i)((__v4su)a >> (unsigned)n); }
PW_SSE __m128i _mm_slli_epi32(__m128i a, int n)
{ return n > 31 ? _mm_setzero_si128() : (__m128i)((__v4su)a << (unsigned)n); }
PW_SSE __m128i _mm_srai_epi32(__m128i a, int n)
{ return (__m128i)((__v4si)a >> (n > 31 ? 31 : n)); }
PW_SSE __m128i _mm_srli_epi16(__m128i a, int n)
{ return n > 15 ? _mm_setzero_si128() : (__m128i)((__v8hu)a >> (unsigned short)n); }
PW_SSE __m128i _mm_slli_epi16(__m128i a, int n)
{ return n > 15 ? _mm_setzero_si128() : (__m128i)((__v8hu)a << (unsigned short)n); }
PW_SSE int _mm_movemask_epi8(__m128i a)
{ __v16qu v = (__v16qu)a; int r = 0; for (int i = 0; i < 16; ++i) r |= (v[i] >> 7) << i; return r; }
PW_SSE __m128 _mm_castsi128_ps(__m128i a) { return (__m128)a; }
PW_SSE __m128i _mm_castps_si128(__m128 a) { return (__m128i)a; }
PW_SSE int _mm_cvtsi128_si32(__m128i a) { return ((__v4si)a)[0]; }
PW_SSE __m128i _mm_cvtsi32_si128(int a) { return (__m128i)(__v4si){a, 0, 0, 0}; }
PW_SSE __m128 _mm_cvtepi32_ps(__m128i a)
{ __v4si v = (__v4si)a; return (__m128){(float)v[0], (float)v[1], (float)v[2], (float)v[3]}; }
/* cvttps: truncate; NaN or out of range -> 0x80000000 ("integer indefinite") */
PW_SSE int pw_cvtt1(float f)
{ return (f != f || f >= 2147483648.f || f < -2147483648.f) ? (int)0x80000000 : (int)f; }
PW_SSE __m128i _mm_cvttps_epi32(__m128 a)
{ return (__m128i)(__v4si){pw_cvtt1(a[0]), pw_cvtt1(a[1]), pw_cvtt1(a[2]), pw_cvtt1(a[3])}; }
/* cvtps: round to nearest even (the default MXCSR mode) */
PW_SSE int pw_cvtn1(float f)
{ return (f != f || f >= 2147483648.f || f < -2147483648.f) ? (int)0x80000000 : (int)__builtin_rintf(f); }
PW_SSE __m128i _mm_cvtps_epi32(__m128 a)
{ return (__m128i)(__v4si){pw_cvtn1(a[0]), pw_cvtn1(a[1]), pw_cvtn1(a[2]), pw_cvtn1(a[3])}; }
PW_SSE void _mm_lfence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }
PW_SSE void _mm_mfence(void) { __atomic_thread_fence(__ATOMIC_SEQ_CST); }

#endif
