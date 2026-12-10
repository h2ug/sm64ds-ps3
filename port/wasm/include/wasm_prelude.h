/* Forced into every translation unit of the wasm32 build (port/wasm/tools/wcc.py).
 * MACROS ONLY: no #include. The decomp defines its own memcpy/strlen/... and a system
 * header pulled in here would collide with them. MSVC spellings the port uses outside
 * its _WIN32 guards are mapped onto their portable equivalents. */
#ifndef PORT_WASM_PRELUDE_H
#define PORT_WASM_PRELUDE_H

#define PORT_PLATFORM_WASM 1

#ifndef _countof
#define _countof(a) (sizeof(a) / sizeof((a)[0]))
#endif
/* size_t without a header: cl predeclares it, and the port's include-nothing files
   (the generated faces, the dtor faces) rely on that. */
typedef __SIZE_TYPE__ size_t;

/* __debugbreak, __assume, _alloca, _byteswap_*, _Interlocked*, _BitScan*, __popcnt,
   _rotl/_rotr are clang builtins under -fms-extensions on every target.
   _ReturnAddress / _AddressOfReturnAddress are builtins too, but wasm has no
   return addresses (the backend refuses them), so they are renamed to functions
   (port/wasm/host/win32_shim.cpp). Object-like macros, because the port declares
   them itself (`extern "C" void *_ReturnAddress(void);` + #pragma intrinsic). */
#ifdef __cplusplus
extern "C" {
#endif
void *port_wasm_ReturnAddress(void);
void *port_wasm_AddressOfReturnAddress(void);
#ifdef __cplusplus
}
#endif
#define _ReturnAddress port_wasm_ReturnAddress
#define _AddressOfReturnAddress port_wasm_AddressOfReturnAddress
#define _stricmp strcasecmp
#define _strnicmp strncasecmp
#define _strdup strdup
#define _snprintf snprintf
#define _vsnprintf vsnprintf
#define _alloca __builtin_alloca
#define _fileno fileno
#define _byteswap_ulong __builtin_bswap32
#define _byteswap_ushort __builtin_bswap16
#define _byteswap_uint64 __builtin_bswap64

/* MSVC CRT names with no POSIX twin: declared here under port_wasm_ names (so no
   system header is needed) and implemented in port/wasm/host/win32_shim.cpp. */
#ifdef __cplusplus
extern "C" {
#endif
void *port_wasm_aligned_malloc(unsigned long size, unsigned long align);
void port_wasm_aligned_free(void *p);
extern char **environ;
#ifdef __cplusplus
}
#endif
#define _aligned_malloc(size, align) port_wasm_aligned_malloc((size), (align))
#define _aligned_free(p) port_wasm_aligned_free(p)
#define _environ environ

#endif
