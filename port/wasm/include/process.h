/* MSVC <process.h> for the wasm32 build. */
#ifndef PORT_WASM_PROCESS_H
#define PORT_WASM_PROCESS_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
uintptr_t _beginthreadex(void *, unsigned, unsigned (*)(void *), void *, unsigned, unsigned *);
uintptr_t _beginthread(void (*)(void *), unsigned, void *);
void _endthreadex(unsigned);
int _getpid(void);
intptr_t _execl(const char *, const char *, ...);
intptr_t _execv(const char *, const char *const *);
intptr_t _spawnl(int, const char *, const char *, ...);
#define _P_NOWAIT 1
#define _P_WAIT 0
#ifdef __cplusplus
}
#endif
#endif
