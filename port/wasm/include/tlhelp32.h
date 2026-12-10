/* <tlhelp32.h> for the wasm32 build. The module has one thread and no loader, so a
 * snapshot is never available (port/wasm/host/win32_shim.cpp answers
 * INVALID_HANDLE_VALUE, as Windows does when the snapshot cannot be taken). */
#ifndef PORT_WASM_TLHELP32_H
#define PORT_WASM_TLHELP32_H
#include <windows.h>
#ifdef __cplusplus
extern "C" {
#endif
#define TH32CS_SNAPHEAPLIST 0x00000001
#define TH32CS_SNAPPROCESS 0x00000002
#define TH32CS_SNAPTHREAD 0x00000004
#define TH32CS_SNAPMODULE 0x00000008
#define TH32CS_SNAPMODULE32 0x00000010
#define TH32CS_SNAPALL (TH32CS_SNAPHEAPLIST | TH32CS_SNAPPROCESS | TH32CS_SNAPTHREAD | TH32CS_SNAPMODULE)
#define MAX_MODULE_NAME32 255
typedef struct tagTHREADENTRY32 {
    DWORD dwSize, cntUsage, th32ThreadID, th32OwnerProcessID;
    LONG tpBasePri, tpDeltaPri;
    DWORD dwFlags;
} THREADENTRY32, *PTHREADENTRY32, *LPTHREADENTRY32;
typedef struct tagMODULEENTRY32 {
    DWORD dwSize, th32ModuleID, th32ProcessID, GlblcntUsage, ProccntUsage;
    BYTE *modBaseAddr;
    DWORD modBaseSize;
    HMODULE hModule;
    char szModule[MAX_MODULE_NAME32 + 1];
    char szExePath[MAX_PATH];
} MODULEENTRY32, *PMODULEENTRY32, *LPMODULEENTRY32;
HANDLE WINAPI CreateToolhelp32Snapshot(DWORD flags, DWORD pid);
BOOL WINAPI Thread32First(HANDLE snap, LPTHREADENTRY32 te);
BOOL WINAPI Thread32Next(HANDLE snap, LPTHREADENTRY32 te);
BOOL WINAPI Module32First(HANDLE snap, LPMODULEENTRY32 me);
BOOL WINAPI Module32Next(HANDLE snap, LPMODULEENTRY32 me);
#ifdef __cplusplus
}
#endif
#endif
