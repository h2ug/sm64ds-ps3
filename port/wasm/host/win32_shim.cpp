/* port/wasm/host/win32_shim.cpp -- the Win32 API surface the PC port uses, inside
 * the wasm32 module.
 *
 * The port keeps its Windows code; this file gives that code a Windows to talk to,
 * built on WASI (files, clocks, environment) and on the host imports in port_host.h
 * (window, picture, events, pad, sound, coroutines). One thread: synchronisation
 * objects only keep their bookkeeping, and the port's fibers are host coroutines.
 *
 * What each group promises, briefly:
 *   time      QueryPerformanceCounter at 10 MHz off CLOCK_MONOTONIC; Sleep sleeps;
 *             a waitable timer's wait sleeps until its due time (the frame pacer).
 *   memory    linear memory is all present; VirtualAlloc at a fixed address hands the
 *             range back (zeroed on first commit) when it lies in the low region the
 *             link keeps free (below the data at 0x08000000); VirtualQuery and
 *             IsBadReadPtr answer from the same bookkeeping.
 *   window    one window, sized by the host; messages come from host events;
 *             StretchDIBits on the window's DC is the picture (port_host_present).
 *   sound     waveOut headers go to the host's queue and come back WHDR_DONE once the
 *             host reports their bytes played (checked whenever the port calls in).
 *   modules   LoadLibrary / GetProcAddress resolve by name to the functions here, so
 *             the port's dynamically loaded Win32 entry points land on this file;
 *             Direct3D, DirectInput and XInput DLLs are "not installed".
 * Anything the port can only use on a real PC answers the way Windows answers when
 * the feature is unavailable. */
#include <windows.h>
#include <tlhelp32.h>
#include <psapi.h>
#include <dwmapi.h>
#include <process.h>

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "wasm/host/port_host.h"

extern "C" {
extern unsigned char __heap_base;
extern unsigned char __data_end;
extern char **environ;
}

namespace {

/* ------------------------------------------------------------------ errors */
DWORD g_last_error;

/* ------------------------------------------------------------------ time */
const LONGLONG kQpcHz = 10000000;   /* 100 ns ticks, as most Windows machines report */

unsigned long long mono_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec;
}

unsigned long long g_t0_ns;
unsigned long long since_start_ns(void)
{
    unsigned long long n = mono_ns();
    if (!g_t0_ns) g_t0_ns = n;
    return n - g_t0_ns;
}

void sleep_ns(unsigned long long ns)
{
    if (!ns) return;
    struct timespec ts;
    ts.tv_sec = (time_t)(ns / 1000000000ull);
    ts.tv_nsec = (long)(ns % 1000000000ull);
    nanosleep(&ts, 0);
}

void filetime_from_unix_ns(unsigned long long ns, FILETIME *ft)
{
    /* FILETIME: 100 ns units since 1601-01-01; Unix epoch is 11644473600 s later */
    unsigned long long t = ns / 100ull + 116444736000000000ull;
    ft->dwLowDateTime = (DWORD)(t & 0xffffffffu);
    ft->dwHighDateTime = (DWORD)(t >> 32);
}

/* ------------------------------------------------------------------ handles */
enum HKind { HK_FREE, HK_EVENT, HK_MUTEX, HK_SEMAPHORE, HK_TIMER, HK_FILE, HK_WAVE, HK_FIND };
struct HObj {
    HKind kind;
    int manual_reset;
    int signaled;
    LONG count, max_count;
    unsigned long long due_ns;     /* timer: absolute due time on mono_ns(); 0 = not set */
    LONG period_ms;
    int fd;
    void *aux;                     /* HK_FIND: the directory walk */
};
const int kMaxHandles = 256;
HObj g_h[kMaxHandles];
/* Handles are small odd-looking constants so a zero test or a stray dereference of one
   stays harmless: 0x4000 + 4 * index. */
HANDLE h_new(HKind k)
{
    for (int i = 1; i < kMaxHandles; ++i) {
        if (g_h[i].kind == HK_FREE) {
            memset(&g_h[i], 0, sizeof g_h[i]);
            g_h[i].kind = k;
            g_h[i].fd = -1;
            return (HANDLE)(uintptr_t)(0x4000 + 4 * i);
        }
    }
    g_last_error = ERROR_NOT_ENOUGH_MEMORY;
    return 0;
}
HObj *h_get(HANDLE h)
{
    uintptr_t v = (uintptr_t)h;
    if (v < 0x4000 || v >= 0x4000 + 4 * kMaxHandles || (v & 3)) return 0;
    HObj *o = &g_h[(v - 0x4000) / 4];
    return o->kind == HK_FREE ? 0 : o;
}

/* ------------------------------------------------------------------ paths */
/* The port builds paths Windows-style; WASI wants '/'. */
void path_fix(const char *in, char *out, size_t cap)
{
    size_t n = 0;
    if (!in) in = "";
    for (; *in && n + 1 < cap; ++in)
        out[n++] = (*in == '\\') ? '/' : *in;
    out[n] = 0;
}

/* ------------------------------------------------------------------ memory map */
/* The low region below the linked data (0x08000000) is where the port's fixed-address
   reservations live: the DS ranges ntr/io.cpp maps (0x02000000..0x07900000) and any
   other fixed base. Bookkeeping per 64 KiB granule: 0 free, 1 reserved, 2 committed. */
const uint32_t kGran = 0x10000;
const uint32_t kLowTop = 0x08000000u;
const uint32_t kStackTop = 0x00100000u;   /* --stack-first, 1 MiB (port/wasm/tools/wlink.py) */
unsigned char g_gran[kLowTop / kGran];
uint32_t g_res_base[kLowTop / kGran];     /* allocation base of each reserved granule */

uint32_t mem_size(void) { return (uint32_t)__builtin_wasm_memory_size(0) * 65536u; }

struct HeapRes { void *base; SIZE_T size; };
HeapRes g_heapres[256];

/* ------------------------------------------------------------------ window */
struct Window {
    int used;
    WNDPROC proc;
    LONG style, exstyle;
    LONG_PTR userdata;
    int w, h;
    char cls[64];
};
Window g_win;
const HWND kHwnd = (HWND)(uintptr_t)0x5100;
const HDC kWinDC = (HDC)(uintptr_t)0x5200;
const HMONITOR kMonitor = (HMONITOR)(uintptr_t)0x5300;
const HWND kDesktop = (HWND)(uintptr_t)0x5400;

struct WndClass { char name[64]; WNDPROC proc; };
WndClass g_cls[16];

struct Posted { MSG m; };
Posted g_q[64];
int g_qh, g_qn;
int g_quit_posted;

int g_show_cursor = 0;
POINT g_cursor;
HWND g_capture;

/* memory DCs and DIB sections (the port scales pictures into them) */
struct Dib { int used; void *bits; int w, h; int stride; };
Dib g_dib[16];
struct MemDC { int used; int bmp; int stretch_mode; };
MemDC g_mdc[16];
const uintptr_t kMemDCBase = 0x5600, kDibBase = 0x5800;

/* ------------------------------------------------------------------ sound */
struct WaveQ { LPWAVEHDR hdr; unsigned long long end; };
WaveQ g_wq[64];
int g_wq_h, g_wq_n;
unsigned long long g_wave_written;
int g_wave_open;
int g_wave_block = 4;
DWORD g_wave_cbflags;
DWORD_PTR g_wave_cb, g_wave_inst;
const HWAVEOUT kWave = (HWAVEOUT)(uintptr_t)0x5a00;

void wave_pump(void)
{
    if (!g_wave_open || !g_wq_n) return;
    unsigned long long played = port_host_audio_played();
    while (g_wq_n && g_wq[g_wq_h].end <= played) {
        LPWAVEHDR h = g_wq[g_wq_h].hdr;
        g_wq_h = (g_wq_h + 1) % 64;
        --g_wq_n;
        h->dwFlags = (h->dwFlags & ~(DWORD)WHDR_INQUEUE) | WHDR_DONE;
        if ((g_wave_cbflags & 0x00070000) == CALLBACK_FUNCTION && g_wave_cb)
            ((LPWAVECALLBACK)g_wave_cb)(kWave, WOM_DONE, g_wave_inst, (DWORD_PTR)h, 0);
        else if ((g_wave_cbflags & 0x00070000) == CALLBACK_EVENT && g_wave_cb)
            SetEvent((HANDLE)g_wave_cb);
    }
}

/* ------------------------------------------------------------------ fibers */
struct Fiber {
    uint32_t magic;
    int32_t host_id;
    LPFIBER_START_ROUTINE start;
    LPVOID param;
    void *stack;
    uint32_t stack_size;
};
const uint32_t kFiberMagic = 0x46494252;   /* 'FIBR' */
Fiber g_thread_fiber;
Fiber *g_cur_fiber;

void fiber_entry(void *arg)
{
    Fiber *f = (Fiber *)arg;
    f->start(f->param);
    port_host_fatal("a fiber's start routine returned (on Windows that ends its thread)");
}

}  // namespace

extern "C" {

/* ============================================================== kernel32: misc */
DWORD WINAPI GetLastError(void) { return g_last_error; }
void WINAPI SetLastError(DWORD e) { g_last_error = e; }

void WINAPI Sleep(DWORD ms)
{
    wave_pump();
    sleep_ns((unsigned long long)ms * 1000000ull);
    wave_pump();
}
DWORD WINAPI SleepEx(DWORD ms, BOOL) { Sleep(ms); return 0; }
BOOL WINAPI SwitchToThread(void) { return FALSE; }

DWORD WINAPI GetTickCount(void) { return (DWORD)(since_start_ns() / 1000000ull); }
ULONGLONG WINAPI GetTickCount64(void) { return since_start_ns() / 1000000ull; }
DWORD WINAPI timeGetTime(void) { return GetTickCount(); }
MMRESULT WINAPI timeBeginPeriod(UINT) { return TIMERR_NOERROR; }
MMRESULT WINAPI timeEndPeriod(UINT) { return TIMERR_NOERROR; }

BOOL WINAPI QueryPerformanceCounter(LARGE_INTEGER *c)
{
    wave_pump();
    c->QuadPart = (LONGLONG)(mono_ns() / 100ull);
    return TRUE;
}
BOOL WINAPI QueryPerformanceFrequency(LARGE_INTEGER *f)
{
    f->QuadPart = kQpcHz;
    return TRUE;
}

void WINAPI GetSystemTimeAsFileTime(LPFILETIME ft)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    filetime_from_unix_ns((unsigned long long)ts.tv_sec * 1000000000ull + (unsigned long long)ts.tv_nsec, ft);
}
void WINAPI GetSystemTimePreciseAsFileTime(LPFILETIME ft) { GetSystemTimeAsFileTime(ft); }

static void systemtime_from(const struct tm *t, long ms, LPSYSTEMTIME st)
{
    st->wYear = (WORD)(t->tm_year + 1900);
    st->wMonth = (WORD)(t->tm_mon + 1);
    st->wDayOfWeek = (WORD)t->tm_wday;
    st->wDay = (WORD)t->tm_mday;
    st->wHour = (WORD)t->tm_hour;
    st->wMinute = (WORD)t->tm_min;
    st->wSecond = (WORD)t->tm_sec;
    st->wMilliseconds = (WORD)ms;
}
void WINAPI GetLocalTime(LPSYSTEMTIME st)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    time_t s = ts.tv_sec;
    struct tm t;
    localtime_r(&s, &t);
    systemtime_from(&t, ts.tv_nsec / 1000000, st);
}
void WINAPI GetSystemTime(LPSYSTEMTIME st)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    time_t s = ts.tv_sec;
    struct tm t;
    gmtime_r(&s, &t);
    systemtime_from(&t, ts.tv_nsec / 1000000, st);
}
BOOL WINAPI FileTimeToSystemTime(const FILETIME *ft, LPSYSTEMTIME st)
{
    unsigned long long t = ((unsigned long long)ft->dwHighDateTime << 32) | ft->dwLowDateTime;
    if (t < 116444736000000000ull) return FALSE;
    unsigned long long u = (t - 116444736000000000ull) / 10000000ull;
    time_t s = (time_t)u;
    struct tm tm;
    gmtime_r(&s, &tm);
    systemtime_from(&tm, (long)((t / 10000ull) % 1000ull), st);
    return TRUE;
}
static void cpu_times(LPFILETIME c, LPFILETIME e, LPFILETIME k, LPFILETIME u)
{
    if (c) c->dwLowDateTime = c->dwHighDateTime = 0;
    if (e) e->dwLowDateTime = e->dwHighDateTime = 0;
    if (k) k->dwLowDateTime = k->dwHighDateTime = 0;
    if (u) {
        unsigned long long t = since_start_ns() / 100ull;   /* one thread: busy the whole time */
        u->dwLowDateTime = (DWORD)t;
        u->dwHighDateTime = (DWORD)(t >> 32);
    }
}
BOOL WINAPI GetProcessTimes(HANDLE, LPFILETIME c, LPFILETIME e, LPFILETIME k, LPFILETIME u)
{ cpu_times(c, e, k, u); return TRUE; }
BOOL WINAPI GetThreadTimes(HANDLE, LPFILETIME c, LPFILETIME e, LPFILETIME k, LPFILETIME u)
{ cpu_times(c, e, k, u); return TRUE; }
BOOL WINAPI QueryThreadCycleTime(HANDLE, PULONG64 cycles) { *cycles = since_start_ns(); return TRUE; }

unsigned long long port_wasm_rdtsc(void) { return mono_ns(); }

/* _ReturnAddress / _AddressOfReturnAddress (see wasm_prelude.h): no frames to look
   at on wasm. The address-of form answers with a zeroed scratch frame, so code that
   peeks at [0] / [1] reads "no caller, no argument" instead of faulting. */
static void *g_no_frame[8];
void *port_wasm_ReturnAddress(void) { return 0; }
void *port_wasm_AddressOfReturnAddress(void)
{
    memset(g_no_frame, 0, sizeof g_no_frame);
    return g_no_frame;
}

/* ============================================================== modules */
struct ProcEntry { const char *name; FARPROC fn; };
static const ProcEntry *proc_table(void);

static const char *const kModules[] = {
    "kernel32", "kernelbase", "user32", "gdi32", "winmm", "ntdll", "psapi", "dwmapi",
    "avrt", "shcore", "advapi32", "powrprof", 0};

static int module_known(const char *name)
{
    if (!name) return 1;
    const char *b = name;
    for (const char *p = name; *p; ++p)
        if (*p == '\\' || *p == '/') b = p + 1;
    for (int i = 0; kModules[i]; ++i) {
        size_t n = strlen(kModules[i]);
        if (!strncasecmp(b, kModules[i], n) && (b[n] == 0 || b[n] == '.'))
            return 1;
    }
    return 0;
}
/* Every module handle is this header-only image: a DOS stub and NT headers with no
   sections, so code that walks its own PE headers finds nothing to walk. */
static struct FakeImage {
    IMAGE_DOS_HEADER dos;
    IMAGE_NT_HEADERS nt;
} g_image = [] {
    FakeImage f;
    memset(&f, 0, sizeof f);
    f.dos.e_magic = IMAGE_DOS_SIGNATURE;
    f.dos.e_lfanew = (LONG)offsetof(FakeImage, nt);
    f.nt.Signature = IMAGE_NT_SIGNATURE;
    f.nt.FileHeader.Machine = 0x14c;
    f.nt.FileHeader.SizeOfOptionalHeader = sizeof(IMAGE_OPTIONAL_HEADER32);
    f.nt.OptionalHeader.Magic = IMAGE_NT_OPTIONAL_HDR32_MAGIC;
    f.nt.OptionalHeader.SizeOfImage = sizeof(FakeImage);
    f.nt.OptionalHeader.SizeOfHeaders = sizeof(FakeImage);
    return f;
}();
#define kModule ((HMODULE)&g_image)

HMODULE WINAPI GetModuleHandleA(LPCSTR name)
{
    if (module_known(name)) return kModule;
    g_last_error = ERROR_FILE_NOT_FOUND;   /* ERROR_MOD_NOT_FOUND in spirit */
    return 0;
}
HMODULE WINAPI GetModuleHandleW(LPCWSTR name)
{
    if (!name) return kModule;
    char b[128];
    size_t i = 0;
    for (; name[i] && i + 1 < sizeof b; ++i) b[i] = (char)name[i];
    b[i] = 0;
    return GetModuleHandleA(b);
}
HMODULE WINAPI LoadLibraryA(LPCSTR name) { return GetModuleHandleA(name); }
HMODULE WINAPI LoadLibraryW(LPCWSTR name) { return GetModuleHandleW(name); }
HMODULE WINAPI LoadLibraryExA(LPCSTR name, HANDLE, DWORD) { return GetModuleHandleA(name); }
BOOL WINAPI FreeLibrary(HMODULE) { return TRUE; }

FARPROC WINAPI GetProcAddress(HMODULE m, LPCSTR name)
{
    if (m != kModule || !name || (uintptr_t)name < 0x10000) return 0;
    for (const ProcEntry *e = proc_table(); e->name; ++e)
        if (!strcmp(e->name, name)) return e->fn;
    g_last_error = 127;   /* ERROR_PROC_NOT_FOUND */
    return 0;
}

/* The port finds its files beside the exe. The host preopens the game directory as
   /game, so the exe "is" /game/walk_window.exe. */
DWORD WINAPI GetModuleFileNameA(HMODULE, LPSTR buf, DWORD cap)
{
    const char *exe = getenv("PORT_WASM_EXE_PATH");
    if (!exe) exe = "/game/walk_window.exe";
    DWORD n = (DWORD)strlen(exe);
    if (!cap) return 0;
    if (n >= cap) { memcpy(buf, exe, cap - 1); buf[cap - 1] = 0; g_last_error = ERROR_INSUFFICIENT_BUFFER; return cap; }
    memcpy(buf, exe, n + 1);
    return n;
}
DWORD WINAPI GetModuleFileNameW(HMODULE m, LPWSTR buf, DWORD cap)
{
    char tmp[MAX_PATH];
    DWORD n = GetModuleFileNameA(m, tmp, sizeof tmp);
    if (!cap) return 0;
    DWORD i = 0;
    for (; i < n && i + 1 < cap; ++i) buf[i] = (WCHAR)(unsigned char)tmp[i];
    buf[i] = 0;
    return i;
}

/* ============================================================== environment */
DWORD WINAPI GetEnvironmentVariableA(LPCSTR name, LPSTR buf, DWORD cap)
{
    const char *v = getenv(name);
    if (!v) { g_last_error = 203; return 0; }   /* ERROR_ENVVAR_NOT_FOUND */
    DWORD n = (DWORD)strlen(v);
    if (!buf || n + 1 > cap) return n + 1;
    memcpy(buf, v, n + 1);
    return n;
}
BOOL WINAPI SetEnvironmentVariableA(LPCSTR name, LPCSTR value)
{
    if (value) return setenv(name, value, 1) == 0;
    unsetenv(name);
    return TRUE;
}
LPSTR WINAPI GetEnvironmentStringsA(void)
{
    size_t total = 1;
    for (char **e = environ; e && *e; ++e) total += strlen(*e) + 1;
    char *blk = (char *)malloc(total + 1);
    if (!blk) return 0;
    char *p = blk;
    for (char **e = environ; e && *e; ++e) {
        size_t n = strlen(*e);
        memcpy(p, *e, n + 1);
        p += n + 1;
    }
    *p++ = 0;
    *p = 0;
    return blk;
}
BOOL WINAPI FreeEnvironmentStringsA(LPSTR p) { free(p); return TRUE; }
LPSTR WINAPI GetCommandLineA(void)
{
    static char line[] = "walk_window.exe";
    return line;
}
void WINAPI GetStartupInfoA(LPSTARTUPINFOA si)
{
    memset(si, 0, sizeof *si);
    si->cb = sizeof *si;
}

/* ============================================================== process / thread */
HANDLE WINAPI GetCurrentProcess(void) { return (HANDLE)(LONG_PTR)-1; }
HANDLE WINAPI GetCurrentThread(void) { return (HANDLE)(LONG_PTR)-2; }
DWORD WINAPI GetCurrentProcessId(void) { return 4242; }
DWORD WINAPI GetCurrentThreadId(void) { return 1; }
BOOL WINAPI GetProcessAffinityMask(HANDLE, PDWORD_PTR p, PDWORD_PTR s)
{
    if (p) *p = 1;
    if (s) *s = 1;
    return TRUE;
}
DWORD_PTR WINAPI SetThreadAffinityMask(HANDLE, DWORD_PTR) { return 1; }
BOOL WINAPI SetPriorityClass(HANDLE, DWORD) { return TRUE; }
BOOL WINAPI SetThreadPriority(HANDLE, int) { return TRUE; }
int WINAPI GetThreadPriority(HANDLE) { return THREAD_PRIORITY_NORMAL; }
BOOL WINAPI SetProcessInformation(HANDLE, PROCESS_INFORMATION_CLASS, LPVOID, DWORD) { return TRUE; }
BOOL WINAPI SetThreadInformation(HANDLE, THREAD_INFORMATION_CLASS, LPVOID, DWORD) { return TRUE; }
BOOL WINAPI GetSystemCpuSetInformation(PSYSTEM_CPU_SET_INFORMATION, ULONG, PULONG ret, HANDLE, ULONG)
{
    if (ret) *ret = 0;
    g_last_error = ERROR_NOT_SUPPORTED;
    return FALSE;
}
BOOL WINAPI SetThreadSelectedCpuSets(HANDLE, const ULONG *, ULONG) { return TRUE; }
HRESULT WINAPI SetThreadDescription(HANDLE, PCWSTR) { return S_OK; }
EXECUTION_STATE WINAPI SetThreadExecutionState(EXECUTION_STATE) { return ES_CONTINUOUS; }
BOOL WINAPI IsDebuggerPresent(void) { return FALSE; }
void WINAPI OutputDebugStringA(LPCSTR s) { if (s) port_host_log(s); }
void WINAPI DebugBreak(void) { __builtin_trap(); }
void WINAPI ExitProcess(UINT code) { fflush(0); exit((int)code); }
BOOL WINAPI TerminateProcess(HANDLE h, UINT code)
{
    if (h == GetCurrentProcess()) ExitProcess(code);
    g_last_error = ERROR_ACCESS_DENIED;
    return FALSE;
}
void NTAPI RtlExitUserProcess(NTSTATUS code) { ExitProcess((UINT)code); }
NTSTATUS NTAPI NtTerminateProcess(HANDLE h, NTSTATUS code)
{
    if (!h || h == GetCurrentProcess()) ExitProcess((UINT)code);
    return (NTSTATUS)0xC0000022;   /* STATUS_ACCESS_DENIED */
}
NTSTATUS NTAPI RtlGetVersion(PRTL_OSVERSIONINFOW v)
{
    v->dwMajorVersion = 10;
    v->dwMinorVersion = 0;
    v->dwBuildNumber = 19045;
    v->dwPlatformId = 2;
    v->szCSDVersion[0] = 0;
    return 0;
}
WORD NTAPI RtlCaptureStackBackTrace(DWORD, DWORD, PVOID *, PDWORD hash)
{
    if (hash) *hash = 0;
    return 0;
}
BOOL WINAPI CreateProcessA(LPCSTR, LPSTR, LPSECURITY_ATTRIBUTES, LPSECURITY_ATTRIBUTES, BOOL, DWORD,
                           LPVOID, LPCSTR, LPSTARTUPINFOA, LPPROCESS_INFORMATION)
{
    g_last_error = ERROR_NOT_SUPPORTED;
    return FALSE;
}
BOOL WINAPI GetExitCodeProcess(HANDLE, LPDWORD c) { if (c) *c = 0; return FALSE; }
BOOL WINAPI GetExitCodeThread(HANDLE, LPDWORD c) { if (c) *c = 0; return FALSE; }

/* No OS threads in the module; callers fall back to running on their own thread. */
HANDLE WINAPI CreateThread(LPSECURITY_ATTRIBUTES, SIZE_T, LPTHREAD_START_ROUTINE, LPVOID, DWORD, LPDWORD)
{
    g_last_error = ERROR_NOT_SUPPORTED;
    return 0;
}

/* wasm32-wasip1 cannot start a thread, and std::thread aborts here rather than
   throwing (no exceptions). The try-a-thread sites with a fallback are compiled to the
   fallback by wcc.py; the raster's pool runs on the host's threads (ntr/gx.cpp). */
HANDLE WINAPI OpenThread(DWORD, BOOL, DWORD) { g_last_error = ERROR_ACCESS_DENIED; return 0; }
HANDLE WINAPI OpenProcess(DWORD, BOOL, DWORD) { g_last_error = ERROR_ACCESS_DENIED; return 0; }
HANDLE WINAPI CreateToolhelp32Snapshot(DWORD, DWORD) { g_last_error = ERROR_NOT_SUPPORTED; return INVALID_HANDLE_VALUE; }
BOOL WINAPI Thread32First(HANDLE, LPTHREADENTRY32) { g_last_error = 18; return FALSE; }   /* ERROR_NO_MORE_FILES */
BOOL WINAPI Thread32Next(HANDLE, LPTHREADENTRY32) { g_last_error = 18; return FALSE; }
BOOL WINAPI Module32First(HANDLE, LPMODULEENTRY32) { g_last_error = 18; return FALSE; }
BOOL WINAPI Module32Next(HANDLE, LPMODULEENTRY32) { g_last_error = 18; return FALSE; }
DWORD WINAPI ResumeThread(HANDLE) { return (DWORD)-1; }
DWORD WINAPI SuspendThread(HANDLE) { return (DWORD)-1; }
BOOL WINAPI GetThreadContext(HANDLE, LPCONTEXT) { g_last_error = ERROR_NOT_SUPPORTED; return FALSE; }
BOOL WINAPI SetThreadContext(HANDLE, const CONTEXT *) { g_last_error = ERROR_NOT_SUPPORTED; return FALSE; }

/* ============================================================== sync objects */
BOOL WINAPI CloseHandle(HANDLE h)
{
    HObj *o = h_get(h);
    if (!o) return TRUE;   /* pseudo handles and foreign values: nothing to release */
    if (o->kind == HK_FILE && o->fd > 2) close(o->fd);
    if (o->kind == HK_FIND && o->aux) {
        closedir((DIR *)((void **)o->aux)[0]);
        free(o->aux);
    }
    o->kind = HK_FREE;
    return TRUE;
}
BOOL WINAPI DuplicateHandle(HANDLE, HANDLE src, HANDLE, LPHANDLE dst, DWORD, BOOL, DWORD)
{
    if (dst) *dst = src;
    return TRUE;
}
HANDLE WINAPI CreateEventA(LPSECURITY_ATTRIBUTES, BOOL manual, BOOL initial, LPCSTR)
{
    HANDLE h = h_new(HK_EVENT);
    if (HObj *o = h_get(h)) { o->manual_reset = manual; o->signaled = initial; }
    return h;
}
HANDLE WINAPI OpenEventA(DWORD, BOOL, LPCSTR) { g_last_error = ERROR_FILE_NOT_FOUND; return 0; }
BOOL WINAPI SetEvent(HANDLE h) { if (HObj *o = h_get(h)) o->signaled = 1; return TRUE; }
BOOL WINAPI ResetEvent(HANDLE h) { if (HObj *o = h_get(h)) o->signaled = 0; return TRUE; }
HANDLE WINAPI CreateMutexA(LPSECURITY_ATTRIBUTES, BOOL, LPCSTR) { return h_new(HK_MUTEX); }
BOOL WINAPI ReleaseMutex(HANDLE) { return TRUE; }
HANDLE WINAPI CreateSemaphoreA(LPSECURITY_ATTRIBUTES, LONG initial, LONG maxc, LPCSTR)
{
    HANDLE h = h_new(HK_SEMAPHORE);
    if (HObj *o = h_get(h)) { o->count = initial; o->max_count = maxc; }
    return h;
}
BOOL WINAPI ReleaseSemaphore(HANDLE h, LONG n, LPLONG prev)
{
    HObj *o = h_get(h);
    if (!o) return FALSE;
    if (prev) *prev = o->count;
    o->count += n;
    if (o->count > o->max_count) o->count = o->max_count;
    return TRUE;
}
HANDLE WINAPI CreateWaitableTimerExW(LPSECURITY_ATTRIBUTES, LPCWSTR, DWORD flags, DWORD)
{
    HANDLE h = h_new(HK_TIMER);
    if (HObj *o = h_get(h)) o->manual_reset = (flags & CREATE_WAITABLE_TIMER_MANUAL_RESET) != 0;
    return h;
}
HANDLE WINAPI CreateWaitableTimerA(LPSECURITY_ATTRIBUTES, BOOL manual, LPCSTR)
{
    HANDLE h = h_new(HK_TIMER);
    if (HObj *o = h_get(h)) o->manual_reset = manual;
    return h;
}
BOOL WINAPI SetWaitableTimer(HANDLE h, const LARGE_INTEGER *due, LONG period, PTIMERAPCROUTINE, LPVOID, BOOL)
{
    HObj *o = h_get(h);
    if (!o || o->kind != HK_TIMER) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    LONGLONG d = due->QuadPart;
    unsigned long long now = mono_ns();
    if (d < 0) {
        o->due_ns = now + (unsigned long long)(-d) * 100ull;      /* relative, 100 ns units */
    } else {
        /* absolute FILETIME: convert against the wall clock */
        FILETIME ft;
        GetSystemTimeAsFileTime(&ft);
        LONGLONG wall = (LONGLONG)(((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime);
        o->due_ns = now + (d > wall ? (unsigned long long)(d - wall) * 100ull : 0ull);
    }
    o->period_ms = period;
    o->signaled = 0;
    return TRUE;
}
BOOL WINAPI CancelWaitableTimer(HANDLE h) { if (HObj *o = h_get(h)) o->due_ns = 0; return TRUE; }

DWORD WINAPI WaitForSingleObject(HANDLE h, DWORD ms)
{
    HObj *o = h_get(h);
    if (!o) {
        /* a pseudo handle or a thread we never made: nothing will signal it */
        if (ms && ms != INFINITE) Sleep(ms);
        return ms == INFINITE ? WAIT_FAILED : WAIT_TIMEOUT;
    }
    switch (o->kind) {
    case HK_TIMER: {
        if (!o->due_ns) {
            if (ms != INFINITE) Sleep(ms);
            return WAIT_TIMEOUT;
        }
        unsigned long long now = mono_ns();
        unsigned long long limit = ms == INFINITE ? ~0ull : now + (unsigned long long)ms * 1000000ull;
        unsigned long long target = o->due_ns < limit ? o->due_ns : limit;
        if (target > now) sleep_ns(target - now);
        wave_pump();
        if (o->due_ns > limit) return WAIT_TIMEOUT;
        if (o->period_ms > 0) o->due_ns += (unsigned long long)o->period_ms * 1000000ull;
        else if (!o->manual_reset) o->due_ns = 0;
        return WAIT_OBJECT_0;
    }
    case HK_EVENT:
        if (o->signaled) {
            if (!o->manual_reset) o->signaled = 0;
            return WAIT_OBJECT_0;
        }
        if (ms == INFINITE) {
            /* one thread: nobody else can set it. Say so once and carry on. */
            static int said;
            if (!said++) port_host_log("win32_shim: WaitForSingleObject(INFINITE) on an unset event; continuing");
            return WAIT_OBJECT_0;
        }
        if (ms) Sleep(ms);
        return WAIT_TIMEOUT;
    case HK_SEMAPHORE:
        if (o->count > 0) { --o->count; return WAIT_OBJECT_0; }
        if (ms && ms != INFINITE) Sleep(ms);
        return ms == INFINITE ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
    default:
        return WAIT_OBJECT_0;
    }
}
DWORD WINAPI WaitForSingleObjectEx(HANDLE h, DWORD ms, BOOL) { return WaitForSingleObject(h, ms); }
DWORD WINAPI WaitForMultipleObjects(DWORD n, const HANDLE *hs, BOOL all, DWORD ms)
{
    for (DWORD i = 0; i < n; ++i) {
        HObj *o = h_get(hs[i]);
        if (o && (o->kind != HK_EVENT || o->signaled)) {
            DWORD r = WaitForSingleObject(hs[i], 0);
            if (r == WAIT_OBJECT_0 && !all) return WAIT_OBJECT_0 + i;
        }
    }
    if (ms && ms != INFINITE) Sleep(ms);
    return all ? WAIT_OBJECT_0 : WAIT_TIMEOUT;
}

void WINAPI InitializeCriticalSection(LPCRITICAL_SECTION cs) { memset(cs, 0, sizeof *cs); }
BOOL WINAPI InitializeCriticalSectionAndSpinCount(LPCRITICAL_SECTION cs, DWORD) { memset(cs, 0, sizeof *cs); return TRUE; }
void WINAPI EnterCriticalSection(LPCRITICAL_SECTION cs) { ++cs->RecursionCount; }
BOOL WINAPI TryEnterCriticalSection(LPCRITICAL_SECTION cs) { ++cs->RecursionCount; return TRUE; }
void WINAPI LeaveCriticalSection(LPCRITICAL_SECTION cs) { if (cs->RecursionCount > 0) --cs->RecursionCount; }
void WINAPI DeleteCriticalSection(LPCRITICAL_SECTION) {}
void WINAPI InitializeSRWLock(PSRWLOCK l) { l->Ptr = 0; }
void WINAPI AcquireSRWLockExclusive(PSRWLOCK) {}
void WINAPI ReleaseSRWLockExclusive(PSRWLOCK) {}
void WINAPI AcquireSRWLockShared(PSRWLOCK) {}
void WINAPI ReleaseSRWLockShared(PSRWLOCK) {}

/* ============================================================== fibers */
LPVOID WINAPI ConvertThreadToFiber(LPVOID param)
{
    if (g_cur_fiber) { g_last_error = ERROR_ALREADY_FIBER; return 0; }
    g_thread_fiber.magic = kFiberMagic;
    g_thread_fiber.host_id = 0;
    g_thread_fiber.start = 0;
    g_thread_fiber.param = param;
    g_thread_fiber.stack = 0;
    g_cur_fiber = &g_thread_fiber;
    return g_cur_fiber;
}
LPVOID WINAPI ConvertThreadToFiberEx(LPVOID param, DWORD) { return ConvertThreadToFiber(param); }
BOOL WINAPI ConvertFiberToThread(void)
{
    if (g_cur_fiber != &g_thread_fiber) { g_last_error = 1282; return FALSE; }   /* ERROR_ALREADY_THREAD */
    g_cur_fiber = 0;
    return TRUE;
}
LPVOID WINAPI CreateFiber(SIZE_T size, LPFIBER_START_ROUTINE start, LPVOID param)
{
    if (!size) size = 1u << 20;
    size = (size + 15) & ~(SIZE_T)15;
    Fiber *f = (Fiber *)calloc(1, sizeof *f);
    void *stack = f ? aligned_alloc(16, size) : 0;
    if (!f || !stack) {
        free(f);
        g_last_error = ERROR_NOT_ENOUGH_MEMORY;
        return 0;
    }
    f->magic = kFiberMagic;
    f->start = start;
    f->param = param;
    f->stack = stack;
    f->stack_size = (uint32_t)size;
    f->host_id = port_host_fiber_create(fiber_entry, f, (uint32_t)(uintptr_t)stack + (uint32_t)size);
    if (f->host_id <= 0) {
        free(stack);
        free(f);
        g_last_error = ERROR_NOT_ENOUGH_MEMORY;
        return 0;
    }
    return f;
}
LPVOID WINAPI CreateFiberEx(SIZE_T, SIZE_T reserve, DWORD, LPFIBER_START_ROUTINE start, LPVOID param)
{
    return CreateFiber(reserve, start, param);
}
void WINAPI SwitchToFiber(LPVOID p)
{
    Fiber *f = (Fiber *)p;
    if (!f || f->magic != kFiberMagic) port_host_fatal("SwitchToFiber: not a fiber");
    if (f == g_cur_fiber) return;
    g_cur_fiber = f;
    port_host_fiber_switch(f->host_id);
}
void WINAPI DeleteFiber(LPVOID p)
{
    Fiber *f = (Fiber *)p;
    if (!f || f->magic != kFiberMagic || f == &g_thread_fiber) return;
    if (f == g_cur_fiber) port_host_fatal("DeleteFiber on the running fiber (ends the thread on Windows)");
    port_host_fiber_delete(f->host_id);
    f->magic = 0;
    free(f->stack);
    free(f);
}
BOOL WINAPI IsThreadAFiber(void) { return g_cur_fiber != 0; }
PVOID WINAPI port_wasm_GetCurrentFiber(void) { return g_cur_fiber; }
PVOID WINAPI port_wasm_GetFiberData(void) { return g_cur_fiber ? g_cur_fiber->param : 0; }

/* ============================================================== virtual memory */
LPVOID WINAPI VirtualAlloc(LPVOID addr, SIZE_T size, DWORD type, DWORD)
{
    if (!size) { g_last_error = ERROR_INVALID_PARAMETER; return 0; }
    uint32_t a = (uint32_t)(uintptr_t)addr;
    if (!addr) {
        if (!(type & (MEM_RESERVE | MEM_COMMIT))) { g_last_error = ERROR_INVALID_PARAMETER; return 0; }
        SIZE_T sz = (size + kGran - 1) & ~(SIZE_T)(kGran - 1);
        void *p = aligned_alloc(kGran, sz);
        if (!p) { g_last_error = ERROR_NOT_ENOUGH_MEMORY; return 0; }
        memset(p, 0, sz);
        for (int i = 0; i < 256; ++i)
            if (!g_heapres[i].base) { g_heapres[i].base = p; g_heapres[i].size = sz; break; }
        return p;
    }
    /* a fixed address: only the low region the link keeps free */
    uint32_t lo = (type & MEM_RESERVE) ? (a & ~(kGran - 1)) : (a & ~0xfffu);
    uint64_t hi64 = (uint64_t)a + size;
    if (lo < kStackTop || hi64 > kLowTop) {
        /* inside the module's stack or data, or past the low region: taken */
        for (int i = 0; i < 256; ++i) {
            HeapRes &r = g_heapres[i];
            if (r.base && a >= (uint32_t)(uintptr_t)r.base && hi64 <= (uint64_t)(uintptr_t)r.base + r.size)
                return addr;   /* committing inside a block VirtualAlloc(NULL) gave out */
        }
        g_last_error = ERROR_INVALID_ADDRESS;
        return 0;
    }
    uint32_t g0 = lo / kGran, g1 = (uint32_t)((hi64 + kGran - 1) / kGran);
    if (type & MEM_RESERVE) {
        for (uint32_t g = g0; g < g1; ++g)
            if (g_gran[g]) { g_last_error = ERROR_INVALID_ADDRESS; return 0; }
        for (uint32_t g = g0; g < g1; ++g) { g_gran[g] = 1; g_res_base[g] = lo; }
    }
    if (type & MEM_COMMIT) {
        for (uint32_t g = g0; g < g1; ++g)
            if (!g_gran[g]) { g_last_error = ERROR_INVALID_ADDRESS; return 0; }
        for (uint32_t g = g0; g < g1; ++g) {
            if (g_gran[g] == 1) {
                memset((void *)(uintptr_t)(g * kGran), 0, kGran);   /* Windows commits zeroed pages */
                g_gran[g] = 2;
            }
        }
    }
    return (LPVOID)(uintptr_t)lo;
}
BOOL WINAPI VirtualFree(LPVOID addr, SIZE_T size, DWORD type)
{
    uint32_t a = (uint32_t)(uintptr_t)addr;
    for (int i = 0; i < 256; ++i) {
        if (g_heapres[i].base == addr) {
            if (type & MEM_RELEASE) { free(addr); g_heapres[i].base = 0; }
            return TRUE;
        }
    }
    if (a >= kLowTop) return TRUE;
    uint32_t g0 = a / kGran;
    if (type & MEM_RELEASE) {
        uint32_t base = g_res_base[g0];
        for (uint32_t g = g0; g < kLowTop / kGran && g_gran[g] && g_res_base[g] == base; ++g) g_gran[g] = 0;
    } else if (type & MEM_DECOMMIT) {
        uint32_t g1 = (uint32_t)(((uint64_t)a + size + kGran - 1) / kGran);
        for (uint32_t g = g0; g < g1 && g < kLowTop / kGran; ++g) if (g_gran[g] == 2) g_gran[g] = 1;
    }
    return TRUE;
}
/* Linear memory is always read-write. Code is not addressable on wasm: a function
   pointer is a table slot (biased to 0x10000000 up, wlink.py), past the end of
   memory, so a request to unprotect "code" fails the way an unmapped page does.
   hal/fault_probe.h's exit probe asks for RtlExitUserProcess's first bytes to write
   a jmp; it gives up when this fails, as it would on a locked-down Windows. */
BOOL WINAPI VirtualProtect(LPVOID p, SIZE_T n, DWORD, PDWORD old)
{
    uintptr_t a = (uintptr_t)p, end = (uintptr_t)__builtin_wasm_memory_size(0) * 65536u;
    if (a >= end || n > end - a) {
        g_last_error = 487;   /* ERROR_INVALID_ADDRESS */
        return FALSE;
    }
    if (old) *old = PAGE_READWRITE;
    return TRUE;
}
BOOL WINAPI VirtualLock(LPVOID, SIZE_T) { return TRUE; }
SIZE_T WINAPI VirtualQuery(LPCVOID p, PMEMORY_BASIC_INFORMATION mbi, SIZE_T len)
{
    if (len < sizeof *mbi) { g_last_error = ERROR_INSUFFICIENT_BUFFER; return 0; }
    memset(mbi, 0, sizeof *mbi);
    uint32_t a = (uint32_t)(uintptr_t)p;
    uint32_t top = mem_size();
    if (a >= top) { g_last_error = ERROR_INVALID_PARAMETER; return 0; }
    mbi->AllocationProtect = PAGE_READWRITE;
    mbi->Type = MEM_PRIVATE;
    if (a < kStackTop || a >= kLowTop) {
        /* the stack below 1 MiB, or the module's data and heap: all committed */
        uint32_t base = a < kStackTop ? 0 : kLowTop;
        uint32_t end = a < kStackTop ? kStackTop : top;
        mbi->BaseAddress = (PVOID)(uintptr_t)(a & ~0xfffu);
        mbi->AllocationBase = (PVOID)(uintptr_t)base;
        mbi->RegionSize = end - (a & ~0xfffu);
        mbi->State = MEM_COMMIT;
        mbi->Protect = PAGE_READWRITE;
        return sizeof *mbi;
    }
    uint32_t g = a / kGran;
    unsigned char st = g_gran[g];
    uint32_t e = g;
    while (e < kLowTop / kGran && g_gran[e] == st && (!st || g_res_base[e] == g_res_base[g])) ++e;
    mbi->BaseAddress = (PVOID)(uintptr_t)(a & ~0xfffu);
    mbi->AllocationBase = st ? (PVOID)(uintptr_t)g_res_base[g] : 0;
    mbi->RegionSize = e * kGran - (a & ~0xfffu);
    mbi->State = st == 2 ? MEM_COMMIT : st == 1 ? MEM_RESERVE : MEM_FREE;
    mbi->Protect = st == 2 ? PAGE_READWRITE : st == 1 ? 0 : PAGE_NOACCESS;
    if (!st) { mbi->Type = 0; mbi->AllocationProtect = 0; }
    return sizeof *mbi;
}
static BOOL bad_range(const void *p, UINT_PTR n)
{
    uint32_t a = (uint32_t)(uintptr_t)p;
    if (!n) return FALSE;
    if (a < 0x1000) return TRUE;                       /* the null page, as on Windows */
    if ((uint64_t)a + n > mem_size()) return TRUE;
    if (a >= kStackTop && a < kLowTop) {
        for (uint32_t g = a / kGran; g <= (uint32_t)(((uint64_t)a + n - 1) / kGran); ++g)
            if (g >= kLowTop / kGran || g_gran[g] != 2) return a + n <= kLowTop ? TRUE : FALSE;
    }
    return FALSE;
}
BOOL WINAPI IsBadReadPtr(const void *p, UINT_PTR n) { return bad_range(p, n); }
BOOL WINAPI IsBadWritePtr(LPVOID p, UINT_PTR n) { return bad_range(p, n); }
BOOL WINAPI IsBadCodePtr(FARPROC) { return FALSE; }
BOOL WINAPI FlushInstructionCache(HANDLE, LPCVOID, SIZE_T) { return TRUE; }
void WINAPI GetSystemInfo(LPSYSTEM_INFO si)
{
    memset(si, 0, sizeof *si);
    si->wProcessorArchitecture = PROCESSOR_ARCHITECTURE_INTEL;
    si->dwPageSize = 4096;
    si->lpMinimumApplicationAddress = (LPVOID)(uintptr_t)0x10000;
    si->lpMaximumApplicationAddress = (LPVOID)(uintptr_t)(mem_size() - 1);
    si->dwActiveProcessorMask = 1;
    si->dwNumberOfProcessors = 1;
    si->dwProcessorType = 586;
    si->dwAllocationGranularity = kGran;
}
void WINAPI GetNativeSystemInfo(LPSYSTEM_INFO si) { GetSystemInfo(si); }
BOOL WINAPI GlobalMemoryStatusEx(LPMEMORYSTATUSEX m)
{
    unsigned long long total = mem_size();
    m->dwMemoryLoad = 50;
    m->ullTotalPhys = total;
    m->ullAvailPhys = total / 2;
    m->ullTotalPageFile = total;
    m->ullAvailPageFile = total / 2;
    m->ullTotalVirtual = total;
    m->ullAvailVirtual = total / 2;
    m->ullAvailExtendedVirtual = 0;
    return TRUE;
}
BOOL WINAPI GetSystemPowerStatus(LPSYSTEM_POWER_STATUS s)
{
    memset(s, 0, sizeof *s);
    s->ACLineStatus = AC_LINE_ONLINE;
    s->BatteryFlag = 128;            /* no system battery */
    s->BatteryLifePercent = 255;
    s->BatteryLifeTime = (DWORD)-1;
    s->BatteryFullLifeTime = (DWORD)-1;
    return TRUE;
}
HANDLE WINAPI GetProcessHeap(void) { return (HANDLE)(uintptr_t)0x5e00; }
LPVOID WINAPI HeapAlloc(HANDLE, DWORD flags, SIZE_T n)
{
    return (flags & HEAP_ZERO_MEMORY) ? calloc(1, n ? n : 1) : malloc(n ? n : 1);
}
BOOL WINAPI HeapFree(HANDLE, DWORD, LPVOID p) { free(p); return TRUE; }
HLOCAL WINAPI LocalFree(HLOCAL p) { free(p); return 0; }
HGLOBAL WINAPI GlobalAlloc(UINT, SIZE_T n) { return calloc(1, n ? n : 1); }
HGLOBAL WINAPI GlobalFree(HGLOBAL p) { free(p); return 0; }

BOOL WINAPI GetProcessMemoryInfo(HANDLE, PROCESS_MEMORY_COUNTERS *c, DWORD cb)
{
    if (cb < sizeof *c) return FALSE;
    memset(c, 0, sizeof *c);
    c->cb = sizeof *c;
    c->WorkingSetSize = c->PeakWorkingSetSize = mem_size();
    c->PagefileUsage = c->PeakPagefileUsage = mem_size();
    return TRUE;
}

/* ============================================================== exceptions */
PVOID WINAPI AddVectoredExceptionHandler(ULONG, PVECTORED_EXCEPTION_HANDLER h) { return (PVOID)h; }
ULONG WINAPI RemoveVectoredExceptionHandler(PVOID) { return 1; }
LPTOP_LEVEL_EXCEPTION_FILTER WINAPI SetUnhandledExceptionFilter(LPTOP_LEVEL_EXCEPTION_FILTER) { return 0; }
void WINAPI RaiseException(DWORD code, DWORD, DWORD, const ULONG_PTR *)
{
    char b[96];
    snprintf(b, sizeof b, "RaiseException(0x%08lx): no handler can run on wasm", (unsigned long)code);
    port_host_fatal(b);
    __builtin_unreachable();
}
UINT WINAPI SetErrorMode(UINT) { return 0; }

/* ============================================================== files */
static int access_ok(const char *path)
{
    struct stat st;
    return stat(path, &st) == 0;
}
HANDLE WINAPI CreateFileA(LPCSTR name, DWORD access, DWORD, LPSECURITY_ATTRIBUTES, DWORD disp, DWORD, HANDLE)
{
    char path[MAX_PATH * 2];
    path_fix(name, path, sizeof path);
    int fl = 0;
    if ((access & GENERIC_READ) && (access & GENERIC_WRITE)) fl = O_RDWR;
    else if (access & GENERIC_WRITE) fl = O_WRONLY;
    else fl = O_RDONLY;
    switch (disp) {
    case CREATE_NEW: fl |= O_CREAT | O_EXCL; break;
    case CREATE_ALWAYS: fl |= O_CREAT | O_TRUNC; break;
    case OPEN_ALWAYS: fl |= O_CREAT; break;
    case TRUNCATE_EXISTING: fl |= O_TRUNC; break;
    default: break;
    }
    int existed = access_ok(path);
    int fd = open(path, fl, 0666);
    if (fd < 0) {
        g_last_error = errno == ENOENT ? ERROR_FILE_NOT_FOUND : errno == EEXIST ? 80 /* ERROR_FILE_EXISTS */
                     : ERROR_ACCESS_DENIED;
        return INVALID_HANDLE_VALUE;
    }
    HANDLE h = h_new(HK_FILE);
    HObj *o = h_get(h);
    if (!o) { close(fd); return INVALID_HANDLE_VALUE; }
    o->fd = fd;
    g_last_error = ((disp == CREATE_ALWAYS || disp == OPEN_ALWAYS) && existed) ? ERROR_ALREADY_EXISTS : 0;
    return h;
}
BOOL WINAPI ReadFile(HANDLE h, LPVOID buf, DWORD n, LPDWORD got, LPOVERLAPPED)
{
    HObj *o = h_get(h);
    if (!o || o->kind != HK_FILE) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    size_t done = 0;
    while (done < n) {
        ssize_t r = read(o->fd, (char *)buf + done, n - done);
        if (r < 0) { if (got) *got = (DWORD)done; g_last_error = ERROR_ACCESS_DENIED; return FALSE; }
        if (!r) break;
        done += (size_t)r;
    }
    if (got) *got = (DWORD)done;
    return TRUE;
}
BOOL WINAPI WriteFile(HANDLE h, LPCVOID buf, DWORD n, LPDWORD put, LPOVERLAPPED)
{
    HObj *o = h_get(h);
    int fd = -1;
    if (o && o->kind == HK_FILE) fd = o->fd;
    if (fd < 0) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    size_t done = 0;
    while (done < n) {
        ssize_t r = write(fd, (const char *)buf + done, n - done);
        if (r <= 0) { if (put) *put = (DWORD)done; g_last_error = ERROR_ACCESS_DENIED; return FALSE; }
        done += (size_t)r;
    }
    if (put) *put = (DWORD)done;
    return TRUE;
}
BOOL WINAPI FlushFileBuffers(HANDLE h)
{
    HObj *o = h_get(h);
    if (o && o->kind == HK_FILE) fsync(o->fd);
    return TRUE;
}
DWORD WINAPI GetFileSize(HANDLE h, LPDWORD hi)
{
    HObj *o = h_get(h);
    struct stat st;
    if (!o || o->kind != HK_FILE || fstat(o->fd, &st)) { g_last_error = ERROR_INVALID_HANDLE; return INVALID_FILE_SIZE; }
    if (hi) *hi = (DWORD)((unsigned long long)st.st_size >> 32);
    return (DWORD)st.st_size;
}
BOOL WINAPI GetFileSizeEx(HANDLE h, PLARGE_INTEGER sz)
{
    HObj *o = h_get(h);
    struct stat st;
    if (!o || o->kind != HK_FILE || fstat(o->fd, &st)) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    sz->QuadPart = st.st_size;
    return TRUE;
}
DWORD WINAPI SetFilePointer(HANDLE h, LONG lo, PLONG hi, DWORD how)
{
    HObj *o = h_get(h);
    if (!o || o->kind != HK_FILE) { g_last_error = ERROR_INVALID_HANDLE; return (DWORD)-1; }
    long long off = hi ? (((long long)*hi << 32) | (unsigned long)lo) : (long long)lo;
    off_t r = lseek(o->fd, (off_t)off, how == FILE_END ? SEEK_END : how == FILE_CURRENT ? SEEK_CUR : SEEK_SET);
    if (r < 0) { g_last_error = ERROR_INVALID_PARAMETER; return (DWORD)-1; }
    if (hi) *hi = (LONG)((long long)r >> 32);
    return (DWORD)r;
}
BOOL WINAPI SetFilePointerEx(HANDLE h, LARGE_INTEGER d, PLARGE_INTEGER np, DWORD how)
{
    HObj *o = h_get(h);
    if (!o || o->kind != HK_FILE) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    off_t r = lseek(o->fd, (off_t)d.QuadPart, how == FILE_END ? SEEK_END : how == FILE_CURRENT ? SEEK_CUR : SEEK_SET);
    if (r < 0) return FALSE;
    if (np) np->QuadPart = r;
    return TRUE;
}
BOOL WINAPI SetEndOfFile(HANDLE h)
{
    HObj *o = h_get(h);
    if (!o || o->kind != HK_FILE) return FALSE;
    off_t cur = lseek(o->fd, 0, SEEK_CUR);
    return cur >= 0 && ftruncate(o->fd, cur) == 0;
}
BOOL WINAPI DeleteFileA(LPCSTR name)
{
    char p[MAX_PATH * 2];
    path_fix(name, p, sizeof p);
    if (unlink(p)) { g_last_error = ERROR_FILE_NOT_FOUND; return FALSE; }
    return TRUE;
}
BOOL WINAPI CopyFileA(LPCSTR from, LPCSTR to, BOOL fail_if_exists)
{
    char a[MAX_PATH * 2], b[MAX_PATH * 2];
    path_fix(from, a, sizeof a);
    path_fix(to, b, sizeof b);
    if (fail_if_exists && access_ok(b)) { g_last_error = 80; return FALSE; }
    FILE *in = fopen(a, "rb");
    if (!in) { g_last_error = ERROR_FILE_NOT_FOUND; return FALSE; }
    FILE *out = fopen(b, "wb");
    if (!out) { fclose(in); g_last_error = ERROR_ACCESS_DENIED; return FALSE; }
    char buf[16384];
    size_t n;
    BOOL ok = TRUE;
    while ((n = fread(buf, 1, sizeof buf, in)) > 0)
        if (fwrite(buf, 1, n, out) != n) { ok = FALSE; break; }
    fclose(in);
    if (fclose(out)) ok = FALSE;
    return ok;
}
BOOL WINAPI MoveFileExA(LPCSTR from, LPCSTR to, DWORD flags)
{
    char a[MAX_PATH * 2], b[MAX_PATH * 2];
    path_fix(from, a, sizeof a);
    path_fix(to, b, sizeof b);
    if (!(flags & MOVEFILE_REPLACE_EXISTING) && access_ok(b)) { g_last_error = 183; return FALSE; }
    if (rename(a, b) == 0) return TRUE;
    if ((flags & MOVEFILE_COPY_ALLOWED) && CopyFileA(from, to, FALSE)) { unlink(a); return TRUE; }
    g_last_error = ERROR_ACCESS_DENIED;
    return FALSE;
}
BOOL WINAPI MoveFileA(LPCSTR from, LPCSTR to) { return MoveFileExA(from, to, 0); }
BOOL WINAPI ReplaceFileA(LPCSTR replaced, LPCSTR replacement, LPCSTR, DWORD, LPVOID, LPVOID)
{
    return MoveFileExA(replacement, replaced, MOVEFILE_REPLACE_EXISTING);
}
BOOL WINAPI CreateDirectoryA(LPCSTR name, LPSECURITY_ATTRIBUTES)
{
    char p[MAX_PATH * 2];
    path_fix(name, p, sizeof p);
    if (mkdir(p, 0777)) {
        g_last_error = errno == EEXIST ? ERROR_ALREADY_EXISTS : ERROR_PATH_NOT_FOUND;
        return FALSE;
    }
    return TRUE;
}
BOOL WINAPI RemoveDirectoryA(LPCSTR name)
{
    char p[MAX_PATH * 2];
    path_fix(name, p, sizeof p);
    return rmdir(p) == 0;
}
DWORD WINAPI GetFileAttributesA(LPCSTR name)
{
    char p[MAX_PATH * 2];
    path_fix(name, p, sizeof p);
    struct stat st;
    if (stat(p, &st)) { g_last_error = ERROR_FILE_NOT_FOUND; return INVALID_FILE_ATTRIBUTES; }
    return S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
}
BOOL WINAPI GetFileAttributesExA(LPCSTR name, GET_FILEEX_INFO_LEVELS, LPVOID out)
{
    char p[MAX_PATH * 2];
    path_fix(name, p, sizeof p);
    struct stat st;
    if (stat(p, &st)) { g_last_error = ERROR_FILE_NOT_FOUND; return FALSE; }
    WIN32_FILE_ATTRIBUTE_DATA *d = (WIN32_FILE_ATTRIBUTE_DATA *)out;
    memset(d, 0, sizeof *d);
    d->dwFileAttributes = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
    d->nFileSizeLow = (DWORD)st.st_size;
    d->nFileSizeHigh = (DWORD)((unsigned long long)st.st_size >> 32);
    unsigned long long mt = (unsigned long long)st.st_mtim.tv_sec * 1000000000ull + (unsigned long long)st.st_mtim.tv_nsec;
    filetime_from_unix_ns(mt, &d->ftLastWriteTime);
    d->ftCreationTime = d->ftLastAccessTime = d->ftLastWriteTime;
    return TRUE;
}
DWORD WINAPI GetFullPathNameA(LPCSTR name, DWORD cap, LPSTR buf, LPSTR *file_part)
{
    char p[MAX_PATH * 2];
    path_fix(name, p, sizeof p);
    char full[MAX_PATH * 2];
    if (p[0] == '/') snprintf(full, sizeof full, "%s", p);
    else {
        char cwd[MAX_PATH];
        if (!getcwd(cwd, sizeof cwd)) strcpy(cwd, "/game");
        snprintf(full, sizeof full, "%s/%s", cwd, p);
    }
    DWORD n = (DWORD)strlen(full);
    if (n + 1 > cap) return n + 1;
    memcpy(buf, full, n + 1);
    if (file_part) {
        char *s = strrchr(buf, '/');
        *file_part = s ? s + 1 : buf;
    }
    return n;
}
DWORD WINAPI GetFullPathNameW(LPCWSTR name, DWORD cap, LPWSTR buf, LPWSTR *file_part)
{
    char a[MAX_PATH * 2], b[MAX_PATH * 2];
    size_t i = 0;
    for (; name[i] && i + 1 < sizeof a; ++i) a[i] = (char)name[i];
    a[i] = 0;
    DWORD n = GetFullPathNameA(a, sizeof b, b, 0);
    if (n + 1 > cap) return n + 1;
    for (DWORD k = 0; k <= n; ++k) buf[k] = (WCHAR)(unsigned char)b[k];
    if (file_part) {
        WCHAR *s = 0;
        for (DWORD k = 0; k < n; ++k) if (buf[k] == '/') s = buf + k;
        *file_part = s ? s + 1 : buf;
    }
    return n;
}
DWORD WINAPI GetCurrentDirectoryA(DWORD cap, LPSTR buf)
{
    char cwd[MAX_PATH];
    if (!getcwd(cwd, sizeof cwd)) strcpy(cwd, "/game");
    DWORD n = (DWORD)strlen(cwd);
    if (n + 1 > cap) return n + 1;
    memcpy(buf, cwd, n + 1);
    return n;
}
BOOL WINAPI SetCurrentDirectoryA(LPCSTR name)
{
    char p[MAX_PATH * 2];
    path_fix(name, p, sizeof p);
    return chdir(p) == 0;
}
DWORD WINAPI GetTempPathA(DWORD cap, LPSTR buf)
{
    const char *t = "/game/tmp/";
    DWORD n = (DWORD)strlen(t);
    if (n + 1 > cap) return n + 1;
    memcpy(buf, t, n + 1);
    return n;
}
int WINAPI MultiByteToWideChar(UINT, DWORD, LPCSTR s, int n, LPWSTR out, int cap)
{
    /* UTF-8 (and ASCII) in, UTF-32 wchar_t out */
    if (n < 0) n = (int)strlen(s) + 1;
    int w = 0;
    for (int i = 0; i < n;) {
        unsigned c = (unsigned char)s[i];
        unsigned cp;
        int len = c < 0x80 ? 1 : (c >> 5) == 6 ? 2 : (c >> 4) == 14 ? 3 : (c >> 3) == 30 ? 4 : 1;
        if (len == 1) cp = c;
        else {
            cp = c & (0x3f >> (len - 1));
            for (int k = 1; k < len && i + k < n; ++k) cp = (cp << 6) | ((unsigned char)s[i + k] & 0x3f);
        }
        i += len;
        if (cap) {
            if (w >= cap) { g_last_error = ERROR_INSUFFICIENT_BUFFER; return 0; }
            out[w] = (WCHAR)cp;
        }
        ++w;
    }
    return w;
}
int WINAPI WideCharToMultiByte(UINT, DWORD, LPCWSTR s, int n, LPSTR out, int cap, LPCSTR, LPBOOL used_default)
{
    if (used_default) *used_default = FALSE;
    if (n < 0) { n = 0; while (s[n]) ++n; ++n; }
    int b = 0;
    for (int i = 0; i < n; ++i) {
        unsigned cp = (unsigned)s[i];
        char enc[4];
        int len;
        if (cp < 0x80) { enc[0] = (char)cp; len = 1; }
        else if (cp < 0x800) { enc[0] = (char)(0xc0 | (cp >> 6)); enc[1] = (char)(0x80 | (cp & 0x3f)); len = 2; }
        else if (cp < 0x10000) { enc[0] = (char)(0xe0 | (cp >> 12)); enc[1] = (char)(0x80 | ((cp >> 6) & 0x3f)); enc[2] = (char)(0x80 | (cp & 0x3f)); len = 3; }
        else { enc[0] = (char)(0xf0 | (cp >> 18)); enc[1] = (char)(0x80 | ((cp >> 12) & 0x3f)); enc[2] = (char)(0x80 | ((cp >> 6) & 0x3f)); enc[3] = (char)(0x80 | (cp & 0x3f)); len = 4; }
        if (cap) {
            if (b + len > cap) { g_last_error = ERROR_INSUFFICIENT_BUFFER; return 0; }
            memcpy(out + b, enc, (size_t)len);
        }
        b += len;
    }
    return b;
}
int WINAPI lstrlenA(LPCSTR s) { return s ? (int)strlen(s) : 0; }

/* ============================================================== user32: window */
ATOM WINAPI RegisterClassA(const WNDCLASSA *wc)
{
    for (int i = 0; i < 16; ++i) {
        if (!g_cls[i].name[0] || !strcmp(g_cls[i].name, wc->lpszClassName)) {
            snprintf(g_cls[i].name, sizeof g_cls[i].name, "%s", wc->lpszClassName);
            g_cls[i].proc = wc->lpfnWndProc;
            return (ATOM)(0xc000 + i);
        }
    }
    return 0;
}
ATOM WINAPI RegisterClassExA(const WNDCLASSEXA *wc)
{
    WNDCLASSA a;
    memset(&a, 0, sizeof a);
    a.lpfnWndProc = wc->lpfnWndProc;
    a.lpszClassName = wc->lpszClassName;
    return RegisterClassA(&a);
}
BOOL WINAPI UnregisterClassA(LPCSTR, HINSTANCE) { return TRUE; }

static LRESULT send_to(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (h == kHwnd && g_win.used && g_win.proc) return g_win.proc(h, m, w, l);
    return 0;
}

HWND WINAPI CreateWindowExA(DWORD ex, LPCSTR cls, LPCSTR title, DWORD style, int x, int y, int w, int h,
                            HWND parent, HMENU menu, HINSTANCE inst, LPVOID param)
{
    if (g_win.used) {
        /* a second window (an offscreen helper): Windows would make one; the port only
           needs its handle to exist. It receives no messages. */
        static int n;
        return (HWND)(uintptr_t)(0x5110 + 4 * (n++ & 15));
    }
    WNDPROC proc = 0;
    for (int i = 0; i < 16; ++i)
        if (g_cls[i].name[0] && !strcmp(g_cls[i].name, cls)) proc = g_cls[i].proc;
    if (w == CW_USEDEFAULT || w <= 0) w = 1280;
    if (h == CW_USEDEFAULT || h <= 0) h = 720;
    if (!port_host_window_open(w, h, title ? title : "")) { g_last_error = ERROR_NOT_SUPPORTED; return 0; }
    memset(&g_win, 0, sizeof g_win);
    g_win.used = 1;
    g_win.proc = proc;
    g_win.style = (LONG)style;
    g_win.exstyle = (LONG)ex;
    snprintf(g_win.cls, sizeof g_win.cls, "%s", cls);
    CREATESTRUCTA cs;
    memset(&cs, 0, sizeof cs);
    cs.lpCreateParams = param;
    cs.hInstance = inst;
    cs.hMenu = menu;
    cs.hwndParent = parent;
    cs.cx = w; cs.cy = h; cs.x = x; cs.y = y;
    cs.style = (LONG)style;
    cs.lpszName = title;
    cs.lpszClass = cls;
    cs.dwExStyle = ex;
    send_to(kHwnd, WM_NCCREATE, 0, (LPARAM)&cs);
    if (send_to(kHwnd, WM_CREATE, 0, (LPARAM)&cs) == -1) { g_win.used = 0; return 0; }
    int cw = 0, ch = 0;
    port_host_window_size(&cw, &ch);
    send_to(kHwnd, WM_SIZE, SIZE_RESTORED, MAKELPARAM(cw, ch));
    send_to(kHwnd, WM_ACTIVATEAPP, TRUE, 0);
    send_to(kHwnd, WM_ACTIVATE, WA_ACTIVE, 0);
    send_to(kHwnd, WM_SETFOCUS, 0, 0);
    return kHwnd;
}
BOOL WINAPI DestroyWindow(HWND h)
{
    if (h != kHwnd || !g_win.used) return TRUE;
    send_to(kHwnd, WM_DESTROY, 0, 0);
    send_to(kHwnd, WM_NCDESTROY, 0, 0);
    g_win.used = 0;
    return TRUE;
}
BOOL WINAPI ShowWindow(HWND, int) { return TRUE; }
BOOL WINAPI UpdateWindow(HWND) { return TRUE; }
BOOL WINAPI IsWindow(HWND h) { return (h == kHwnd && g_win.used) || ((uintptr_t)h >= 0x5110 && (uintptr_t)h < 0x5150); }
BOOL WINAPI IsWindowVisible(HWND h) { return h == kHwnd && g_win.used; }
BOOL WINAPI IsIconic(HWND) { return FALSE; }
BOOL WINAPI IsZoomed(HWND) { return FALSE; }
HWND WINAPI GetParent(HWND) { return 0; }
HWND WINAPI GetForegroundWindow(void) { return g_win.used ? kHwnd : 0; }
BOOL WINAPI SetForegroundWindow(HWND) { return TRUE; }
HWND WINAPI SetFocus(HWND) { return kHwnd; }
HWND WINAPI GetFocus(void) { return g_win.used ? kHwnd : 0; }
HWND WINAPI GetActiveWindow(void) { return g_win.used ? kHwnd : 0; }
HWND WINAPI GetDesktopWindow(void) { return kDesktop; }
BOOL WINAPI EnumWindows(WNDENUMPROC fn, LPARAM l)
{
    if (g_win.used) fn(kHwnd, l);
    return TRUE;
}
DWORD WINAPI GetWindowThreadProcessId(HWND, LPDWORD pid)
{
    if (pid) *pid = GetCurrentProcessId();
    return 1;
}
HWND WINAPI WindowFromPoint(POINT) { return g_win.used ? kHwnd : 0; }

LRESULT WINAPI DefWindowProcA(HWND h, UINT m, WPARAM, LPARAM)
{
    switch (m) {
    case WM_CLOSE: DestroyWindow(h); return 0;
    case WM_NCCREATE: return TRUE;
    case WM_ERASEBKGND: return 1;
    case WM_MOUSEACTIVATE: return MA_ACTIVATE;
    case WM_NCHITTEST: return HTCLIENT;
    default: return 0;
    }
}
LRESULT WINAPI CallWindowProcA(WNDPROC p, HWND h, UINT m, WPARAM w, LPARAM l)
{
    return p ? p(h, m, w, l) : DefWindowProcA(h, m, w, l);
}

static int q_push(HWND h, UINT m, WPARAM w, LPARAM l)
{
    if (g_qn >= 64) return 0;
    MSG &x = g_q[(g_qh + g_qn) % 64].m;
    memset(&x, 0, sizeof x);
    x.hwnd = h;
    x.message = m;
    x.wParam = w;
    x.lParam = l;
    x.time = GetTickCount();
    ++g_qn;
    return 1;
}

static int pump_host(void)
{
    PortHostEvent ev;
    int got = 0;
    while (g_qn < 60 && port_host_poll_event(&ev)) {
        HWND to = g_win.used ? kHwnd : 0;
        if (ev.msg == WM_SIZE) {
            g_win.w = LOWORD(ev.lparam);
            g_win.h = HIWORD(ev.lparam);
        } else if (ev.msg == WM_MOUSEMOVE || ev.msg == WM_LBUTTONDOWN || ev.msg == WM_LBUTTONUP ||
                   ev.msg == WM_RBUTTONDOWN || ev.msg == WM_RBUTTONUP) {
            g_cursor.x = GET_X_LPARAM(ev.lparam);
            g_cursor.y = GET_Y_LPARAM(ev.lparam);
        }
        q_push(to, ev.msg, ev.wparam, ev.lparam);
        got = 1;
    }
    return got;
}

BOOL WINAPI PeekMessageA(LPMSG m, HWND, UINT lo, UINT hi, UINT remove)
{
    wave_pump();
    if (!g_qn) pump_host();
    for (int k = 0; k < g_qn; ++k) {
        int i = (g_qh + k) % 64;
        UINT msg = g_q[i].m.message;
        if ((lo || hi) && (msg < lo || msg > hi)) continue;
        *m = g_q[i].m;
        if (remove & PM_REMOVE) {
            /* remove entry k, keeping order */
            for (int j = k; j > 0; --j) g_q[(g_qh + j) % 64] = g_q[(g_qh + j - 1) % 64];
            g_qh = (g_qh + 1) % 64;
            --g_qn;
        }
        return TRUE;
    }
    return FALSE;
}
BOOL WINAPI GetMessageA(LPMSG m, HWND h, UINT lo, UINT hi)
{
    while (!PeekMessageA(m, h, lo, hi, PM_REMOVE)) Sleep(1);
    return m->message != WM_QUIT;
}
BOOL WINAPI TranslateMessage(const MSG *) { return TRUE; }
LRESULT WINAPI DispatchMessageA(const MSG *m)
{
    if (m->message == WM_TIMER && m->lParam) {
        ((TIMERPROC)m->lParam)(m->hwnd, WM_TIMER, m->wParam, GetTickCount());
        return 0;
    }
    return send_to(m->hwnd, m->message, m->wParam, m->lParam);
}
BOOL WINAPI PostMessageA(HWND h, UINT m, WPARAM w, LPARAM l) { return q_push(h, m, w, l); }
LRESULT WINAPI SendMessageA(HWND h, UINT m, WPARAM w, LPARAM l) { return send_to(h, m, w, l); }
void WINAPI PostQuitMessage(int code)
{
    if (!g_quit_posted++) q_push(0, WM_QUIT, (WPARAM)code, 0);
}
BOOL WINAPI SetWindowTextA(HWND, LPCSTR) { return TRUE; }
LONG WINAPI GetWindowLongA(HWND h, int idx)
{
    if (h != kHwnd) return 0;
    switch (idx) {
    case GWL_STYLE: return g_win.style | WS_VISIBLE;
    case GWL_EXSTYLE: return g_win.exstyle;
    case GWLP_WNDPROC: return (LONG)(uintptr_t)g_win.proc;
    case GWLP_USERDATA: return (LONG)g_win.userdata;
    default: return 0;
    }
}
LONG WINAPI SetWindowLongA(HWND h, int idx, LONG v)
{
    if (h != kHwnd) return 0;
    LONG old = GetWindowLongA(h, idx);
    switch (idx) {
    case GWL_STYLE: g_win.style = v; break;
    case GWL_EXSTYLE: g_win.exstyle = v; break;
    case GWLP_WNDPROC: g_win.proc = (WNDPROC)(uintptr_t)v; break;
    case GWLP_USERDATA: g_win.userdata = v; break;
    default: break;
    }
    return old;
}
static void client_size(int *w, int *h)
{
    int cw = 0, ch = 0;
    port_host_window_size(&cw, &ch);
    *w = cw > 0 ? cw : 1280;
    *h = ch > 0 ? ch : 720;
}
BOOL WINAPI SetWindowPos(HWND, HWND, int, int, int, int, UINT) { return TRUE; }
BOOL WINAPI MoveWindow(HWND, int, int, int, int, BOOL) { return TRUE; }
BOOL WINAPI GetWindowRect(HWND, LPRECT r)
{
    int w, h;
    client_size(&w, &h);
    r->left = r->top = 0;
    r->right = w;
    r->bottom = h;
    return TRUE;
}
BOOL WINAPI GetClientRect(HWND h, LPRECT r) { return GetWindowRect(h, r); }
BOOL WINAPI AdjustWindowRect(LPRECT, DWORD, BOOL) { return TRUE; }
BOOL WINAPI AdjustWindowRectEx(LPRECT, DWORD, BOOL, DWORD) { return TRUE; }
BOOL WINAPI ClientToScreen(HWND, LPPOINT) { return TRUE; }
BOOL WINAPI ScreenToClient(HWND, LPPOINT) { return TRUE; }
BOOL WINAPI GetWindowPlacement(HWND h, WINDOWPLACEMENT *wp)
{
    memset(wp, 0, sizeof *wp);
    wp->length = sizeof *wp;
    wp->showCmd = SW_SHOWNORMAL;
    GetWindowRect(h, &wp->rcNormalPosition);
    return TRUE;
}
BOOL WINAPI SetWindowPlacement(HWND, const WINDOWPLACEMENT *) { return TRUE; }
HMONITOR WINAPI MonitorFromWindow(HWND, DWORD) { return kMonitor; }
HMONITOR WINAPI MonitorFromPoint(POINT, DWORD) { return kMonitor; }
BOOL WINAPI GetMonitorInfoA(HMONITOR, LPMONITORINFO mi)
{
    int w, h;
    client_size(&w, &h);
    mi->rcMonitor.left = mi->rcMonitor.top = 0;
    mi->rcMonitor.right = w;
    mi->rcMonitor.bottom = h;
    mi->rcWork = mi->rcMonitor;
    mi->dwFlags = MONITORINFOF_PRIMARY;
    if (mi->cbSize >= sizeof(MONITORINFOEXA)) snprintf(((MONITORINFOEXA *)mi)->szDevice, 32, "\\\\.\\DISPLAY1");
    return TRUE;
}
BOOL WINAPI EnumDisplaySettingsA(LPCSTR, DWORD mode, DEVMODEA *dm)
{
    if (mode != ENUM_CURRENT_SETTINGS && mode != ENUM_REGISTRY_SETTINGS && mode != 0) return FALSE;
    int w, h;
    client_size(&w, &h);
    WORD keep = dm->dmSize;
    memset(dm, 0, keep ? keep : sizeof *dm);
    dm->dmSize = keep ? keep : (WORD)sizeof *dm;
    dm->dmFields = DM_BITSPERPEL | DM_PELSWIDTH | DM_PELSHEIGHT | DM_DISPLAYFREQUENCY;
    dm->dmBitsPerPel = 32;
    dm->dmPelsWidth = (DWORD)w;
    dm->dmPelsHeight = (DWORD)h;
    const char *hz = getenv("PORT_WASM_DISPLAY_HZ");
    dm->dmDisplayFrequency = hz ? (DWORD)atoi(hz) : 60;
    return TRUE;
}
int WINAPI GetSystemMetrics(int i)
{
    int w, h;
    client_size(&w, &h);
    return i == SM_CXSCREEN ? w : i == SM_CYSCREEN ? h : 0;
}
HDC WINAPI GetDC(HWND) { return kWinDC; }
int WINAPI ReleaseDC(HWND, HDC) { return 1; }
HDC WINAPI BeginPaint(HWND h, LPPAINTSTRUCT ps)
{
    memset(ps, 0, sizeof *ps);
    ps->hdc = kWinDC;
    GetClientRect(h, &ps->rcPaint);
    return kWinDC;
}
BOOL WINAPI EndPaint(HWND, const PAINTSTRUCT *) { return TRUE; }
BOOL WINAPI ValidateRect(HWND, const RECT *) { return TRUE; }
BOOL WINAPI InvalidateRect(HWND, const RECT *, BOOL) { return TRUE; }
HCURSOR WINAPI LoadCursorA(HINSTANCE, LPCSTR) { return (HCURSOR)(uintptr_t)0x5d00; }
HICON WINAPI LoadIconA(HINSTANCE, LPCSTR) { return (HICON)(uintptr_t)0x5d10; }
HCURSOR WINAPI SetCursor(HCURSOR c) { return c; }
int WINAPI ShowCursor(BOOL show) { return show ? ++g_show_cursor : --g_show_cursor; }
BOOL WINAPI GetCursorPos(LPPOINT p) { *p = g_cursor; return TRUE; }
BOOL WINAPI SetCursorPos(int x, int y) { g_cursor.x = x; g_cursor.y = y; return TRUE; }
BOOL WINAPI ClipCursor(const RECT *) { return TRUE; }
HWND WINAPI SetCapture(HWND h) { HWND o = g_capture; g_capture = h; return o; }
BOOL WINAPI ReleaseCapture(void) { g_capture = 0; return TRUE; }
HWND WINAPI GetCapture(void) { return g_capture; }
SHORT WINAPI GetAsyncKeyState(int vk) { return (SHORT)(port_host_key_state(vk) & 0x8001); }
SHORT WINAPI GetKeyState(int vk) { return (SHORT)(port_host_key_state(vk) & 0x8001); }
UINT_PTR WINAPI SetTimer(HWND, UINT_PTR id, UINT, TIMERPROC) { return id ? id : 1; }
BOOL WINAPI KillTimer(HWND, UINT_PTR) { return TRUE; }
int WINAPI MessageBoxA(HWND, LPCSTR text, LPCSTR caption, UINT)
{
    char b[1024];
    snprintf(b, sizeof b, "[MessageBox] %s: %s", caption ? caption : "", text ? text : "");
    port_host_log(b);
    return IDOK;
}
UINT WINAPI SendInput(UINT, LPINPUT, int) { return 0; }   /* no input injection */
BOOL WINAPI SetProcessDPIAware(void) { return TRUE; }
UINT WINAPI GetDpiForWindow(HWND) { return 96; }

/* ============================================================== gdi32 */
static Dib *dib_of_dc(HDC dc)
{
    uintptr_t v = (uintptr_t)dc;
    if (v < kMemDCBase || v >= kMemDCBase + 16 * 4) return 0;
    MemDC &m = g_mdc[(v - kMemDCBase) / 4];
    if (!m.used || m.bmp < 0 || m.bmp >= 16 || !g_dib[m.bmp].used) return 0;
    return &g_dib[m.bmp];
}

/* rows of the source DIB, top-down: first row pointer and signed stride */
static int dib_rows(const BITMAPINFO *bmi, const void *bits, const unsigned char **row0, int *stride, int *w, int *h)
{
    const BITMAPINFOHEADER &b = bmi->bmiHeader;
    if (b.biBitCount != 32) return 0;
    *w = b.biWidth;
    int hh = b.biHeight < 0 ? -b.biHeight : b.biHeight;
    *h = hh;
    int s = b.biWidth * 4;
    if (b.biHeight < 0) { *row0 = (const unsigned char *)bits; *stride = s; }
    else { *row0 = (const unsigned char *)bits + (size_t)(hh - 1) * s; *stride = -s; }
    return 1;
}

/* How long the pictures handed over so far waited for the display, in milliseconds. */
static long long g_present_wait_us;
extern "C" double port_wasm_present_waited_ms(void) { return (double)g_present_wait_us / 1000.0; }
/* A picture kept on the host's graphics chip, shown from there (port_host.h, gpu_present): 1 when it went up, 0 when the host could
   not and the caller has to settle the frame and present it the ordinary way. */
extern "C" int port_wasm_present_card(const PortGpuCard *c)
{
    wave_pump();
    const int r = port_host_gpu_present(c);
    if (r < 0) return 0;
    g_present_wait_us += r;
    return 1;
}

/* a held picture on the chip to the screen (gpu_host.cpp, SmoothMotion on the chip): 1, or 0 if the host could not */
extern "C" int port_wasm_present_held(const PortGpuShow *sh)
{
    wave_pump();
    const int r = port_host_gpu_show(sh);
    if (r < 0) return 0;
    g_present_wait_us += r;
    return 1;
}

int WINAPI StretchDIBits(HDC dc, int dx, int dy, int dw, int dh, int sx, int sy, int sw, int sh,
                         const void *bits, const BITMAPINFO *bmi, UINT, DWORD)
{
    const unsigned char *row0;
    int stride, w, h;
    if (!bits || !bmi || !dib_rows(bmi, bits, &row0, &stride, &w, &h)) return 0;
    if (sx < 0 || sy < 0 || sw <= 0 || sh <= 0 || sx + sw > w || sy + sh > h) return 0;
    const unsigned char *src = row0 + (ptrdiff_t)sy * stride + (ptrdiff_t)sx * 4;
    if (dc == kWinDC) {
        wave_pump();
        g_present_wait_us += port_host_present(src, sw, sh, stride, dx, dy, dw, dh);
        return sh;
    }
    Dib *d = dib_of_dc(dc);
    if (!d || dw <= 0 || dh <= 0) return 0;
    for (int y = 0; y < dh; ++y) {
        int ty = dy + y;
        if (ty < 0 || ty >= d->h) continue;
        const unsigned char *srow = src + (ptrdiff_t)((long long)y * sh / dh) * stride;
        unsigned *drow = (unsigned *)((unsigned char *)d->bits + (size_t)ty * d->stride);
        for (int x = 0; x < dw; ++x) {
            int tx = dx + x;
            if (tx < 0 || tx >= d->w) continue;
            memcpy(&drow[tx], srow + (size_t)((long long)x * sw / dw) * 4, 4);
        }
    }
    return sh;
}
int WINAPI SetDIBitsToDevice(HDC dc, int dx, int dy, DWORD w, DWORD h, int sx, int sy, UINT, UINT,
                             const void *bits, const BITMAPINFO *bmi, UINT use)
{
    return StretchDIBits(dc, dx, dy, (int)w, (int)h, sx, sy, (int)w, (int)h, bits, bmi, use, SRCCOPY);
}
BOOL WINAPI PatBlt(HDC dc, int x, int y, int w, int h, DWORD rop)
{
    Dib *d = dib_of_dc(dc);
    if (!d) return TRUE;   /* the window: the host clears its own borders */
    unsigned v = rop == WHITENESS ? 0xffffffffu : 0u;
    for (int yy = y; yy < y + h; ++yy) {
        if (yy < 0 || yy >= d->h) continue;
        unsigned *row = (unsigned *)((unsigned char *)d->bits + (size_t)yy * d->stride);
        for (int xx = x; xx < x + w; ++xx)
            if (xx >= 0 && xx < d->w) row[xx] = v;
    }
    return TRUE;
}
BOOL WINAPI BitBlt(HDC dst, int x, int y, int w, int h, HDC src, int sx, int sy, DWORD)
{
    Dib *s = dib_of_dc(src);
    if (!s) return FALSE;
    BITMAPINFO bi;
    memset(&bi, 0, sizeof bi);
    bi.bmiHeader.biSize = sizeof bi.bmiHeader;
    bi.bmiHeader.biWidth = s->w;
    bi.bmiHeader.biHeight = -s->h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    return StretchDIBits(dst, x, y, w, h, sx, sy, w, h, s->bits, &bi, DIB_RGB_COLORS, SRCCOPY) > 0;
}
int WINAPI SetStretchBltMode(HDC dc, int mode)
{
    uintptr_t v = (uintptr_t)dc;
    if (v >= kMemDCBase && v < kMemDCBase + 16 * 4) {
        MemDC &m = g_mdc[(v - kMemDCBase) / 4];
        int old = m.stretch_mode ? m.stretch_mode : BLACKONWHITE;
        m.stretch_mode = mode;
        return old;
    }
    return mode;
}
BOOL WINAPI SetBrushOrgEx(HDC, int, int, LPPOINT old) { if (old) old->x = old->y = 0; return TRUE; }
int WINAPI SetGraphicsMode(HDC, int) { return GM_COMPATIBLE; }
HDC WINAPI CreateCompatibleDC(HDC)
{
    for (int i = 0; i < 16; ++i) {
        if (!g_mdc[i].used) {
            g_mdc[i].used = 1;
            g_mdc[i].bmp = -1;
            g_mdc[i].stretch_mode = 0;
            return (HDC)(kMemDCBase + 4 * i);
        }
    }
    return 0;
}
BOOL WINAPI DeleteDC(HDC dc)
{
    uintptr_t v = (uintptr_t)dc;
    if (v >= kMemDCBase && v < kMemDCBase + 16 * 4) g_mdc[(v - kMemDCBase) / 4].used = 0;
    return TRUE;
}
HBITMAP WINAPI CreateDIBSection(HDC, const BITMAPINFO *bmi, UINT, void **bits, HANDLE, DWORD)
{
    const BITMAPINFOHEADER &b = bmi->bmiHeader;
    if (b.biBitCount != 32 || b.biWidth <= 0 || !b.biHeight) return 0;
    for (int i = 0; i < 16; ++i) {
        if (!g_dib[i].used) {
            int h = b.biHeight < 0 ? -b.biHeight : b.biHeight;
            void *p = calloc((size_t)b.biWidth * (size_t)h, 4);
            if (!p) return 0;
            g_dib[i].used = 1;
            g_dib[i].bits = p;
            g_dib[i].w = b.biWidth;
            g_dib[i].h = h;
            g_dib[i].stride = b.biWidth * 4;   /* rows kept top-down whatever the sign */
            if (bits) *bits = p;
            return (HBITMAP)(kDibBase + 4 * i);
        }
    }
    return 0;
}
HGDIOBJ WINAPI SelectObject(HDC dc, HGDIOBJ obj)
{
    uintptr_t v = (uintptr_t)dc, o = (uintptr_t)obj;
    if (v >= kMemDCBase && v < kMemDCBase + 16 * 4 && o >= kDibBase && o < kDibBase + 16 * 4) {
        MemDC &m = g_mdc[(v - kMemDCBase) / 4];
        HGDIOBJ old = m.bmp >= 0 ? (HGDIOBJ)(kDibBase + 4 * m.bmp) : (HGDIOBJ)(uintptr_t)0x5f00;
        m.bmp = (int)((o - kDibBase) / 4);
        return old;
    }
    return (HGDIOBJ)(uintptr_t)0x5f00;
}
BOOL WINAPI DeleteObject(HGDIOBJ obj)
{
    uintptr_t o = (uintptr_t)obj;
    if (o >= kDibBase && o < kDibBase + 16 * 4) {
        Dib &d = g_dib[(o - kDibBase) / 4];
        if (d.used) { free(d.bits); d.used = 0; }
    }
    return TRUE;
}
HGDIOBJ WINAPI GetStockObject(int) { return (HGDIOBJ)(uintptr_t)0x5f10; }
HBRUSH WINAPI CreateSolidBrush(COLORREF) { return (HBRUSH)(uintptr_t)0x5f20; }
int WINAPI FillRect(HDC dc, const RECT *r, HBRUSH)
{
    return PatBlt(dc, r->left, r->top, r->right - r->left, r->bottom - r->top, BLACKNESS);
}
BOOL WINAPI GdiFlush(void) { return TRUE; }

/* ============================================================== winmm: waveOut */
UINT WINAPI waveOutGetNumDevs(void) { return 1; }
MMRESULT WINAPI waveOutOpen(LPHWAVEOUT out, UINT, LPCWAVEFORMATEX fmt, DWORD_PTR cb, DWORD_PTR inst, DWORD flags)
{
    if (!fmt || fmt->wFormatTag != WAVE_FORMAT_PCM || fmt->wBitsPerSample != 16) return 32;   /* WAVERR_BADFORMAT */
    if (flags & 0x0001) return MMSYSERR_NOERROR;                                               /* WAVE_FORMAT_QUERY */
    if (g_wave_open) return 4;                                                                  /* MMSYSERR_ALLOCATED */
    if (!port_host_audio_open((int32_t)fmt->nSamplesPerSec, fmt->nChannels)) return MMSYSERR_NODRIVER;
    g_wave_open = 1;
    g_wave_block = fmt->nBlockAlign ? fmt->nBlockAlign : 4;
    g_wave_cbflags = flags;
    g_wave_cb = cb;
    g_wave_inst = inst;
    g_wave_written = 0;
    g_wq_h = g_wq_n = 0;
    if (out) *out = kWave;
    if ((flags & 0x00070000) == CALLBACK_FUNCTION && cb)
        ((LPWAVECALLBACK)cb)(kWave, WOM_OPEN, inst, 0, 0);
    return MMSYSERR_NOERROR;
}
MMRESULT WINAPI waveOutClose(HWAVEOUT)
{
    if (!g_wave_open) return MMSYSERR_NOERROR;
    if (g_wq_n) return WAVERR_STILLPLAYING;
    port_host_audio_close();
    g_wave_open = 0;
    return MMSYSERR_NOERROR;
}
MMRESULT WINAPI waveOutPrepareHeader(HWAVEOUT, LPWAVEHDR h, UINT)
{
    h->dwFlags |= WHDR_PREPARED;
    return MMSYSERR_NOERROR;
}
MMRESULT WINAPI waveOutUnprepareHeader(HWAVEOUT, LPWAVEHDR h, UINT)
{
    wave_pump();
    if (h->dwFlags & WHDR_INQUEUE) return WAVERR_STILLPLAYING;
    h->dwFlags &= ~(DWORD)WHDR_PREPARED;
    return MMSYSERR_NOERROR;
}
MMRESULT WINAPI waveOutWrite(HWAVEOUT, LPWAVEHDR h, UINT)
{
    if (!g_wave_open) return MMSYSERR_ERROR;
    if (!(h->dwFlags & WHDR_PREPARED)) return 34;   /* WAVERR_UNPREPARED */
    wave_pump();
    if (g_wq_n >= 64) return MMSYSERR_NOMEM;
    port_host_audio_write(h->lpData, (int32_t)h->dwBufferLength);
    g_wave_written += h->dwBufferLength;
    h->dwFlags = (h->dwFlags & ~(DWORD)WHDR_DONE) | WHDR_INQUEUE;
    g_wq[(g_wq_h + g_wq_n) % 64].hdr = h;
    g_wq[(g_wq_h + g_wq_n) % 64].end = g_wave_written;
    ++g_wq_n;
    return MMSYSERR_NOERROR;
}
MMRESULT WINAPI waveOutReset(HWAVEOUT)
{
    while (g_wq_n) {
        LPWAVEHDR h = g_wq[g_wq_h].hdr;
        g_wq_h = (g_wq_h + 1) % 64;
        --g_wq_n;
        h->dwFlags = (h->dwFlags & ~(DWORD)WHDR_INQUEUE) | WHDR_DONE;
    }
    return MMSYSERR_NOERROR;
}
MMRESULT WINAPI waveOutPause(HWAVEOUT) { return MMSYSERR_NOERROR; }
MMRESULT WINAPI waveOutRestart(HWAVEOUT) { return MMSYSERR_NOERROR; }
MMRESULT WINAPI waveOutSetVolume(HWAVEOUT, DWORD) { return MMSYSERR_NOERROR; }

/* ============================================================== dwmapi */
HRESULT WINAPI DwmFlush(void) { return E_NOTIMPL; }
HRESULT WINAPI DwmIsCompositionEnabled(BOOL *on) { if (on) *on = FALSE; return S_OK; }
HRESULT WINAPI DwmSetWindowAttribute(HWND, DWORD, LPCVOID, DWORD) { return E_NOTIMPL; }
/* when the display refreshes, from a host that knows (port_host.h, refresh); in QueryPerformanceCounter's 100 ns. The pace lock
   (hal/pace_lock.cpp) is the only one that asks. */
HRESULT WINAPI DwmGetCompositionTimingInfo(HWND, DWM_TIMING_INFO *ti)
{
    PortHostRefresh r;
    if (!ti || !port_host_refresh(&r) || r.period <= 0) return E_NOTIMPL;
    ti->qpcRefreshPeriod = (QPC_TIME)((r.period + 50) / 100);
    ti->qpcVBlank = (QPC_TIME)(r.last / 100);
    return S_OK;
}
/* No write tracking. Fail the query (as Windows does for a range reserved without
   MEM_WRITE_WATCH) rather than answer "nothing written", so a caller falls back to
   looking at the bytes itself. */
UINT WINAPI GetWriteWatch(DWORD, PVOID, SIZE_T, PVOID *, ULONG_PTR *count, PULONG)
{
    if (count) *count = 0;
    g_last_error = ERROR_INVALID_PARAMETER;
    return 1;
}
UINT WINAPI ResetWriteWatch(LPVOID, SIZE_T) { return 1; }

/* ============================================================== strings, console */
LPSTR WINAPI lstrcpyA(LPSTR d, LPCSTR s) { return strcpy(d, s); }
LPSTR WINAPI lstrcpynA(LPSTR d, LPCSTR s, int n)
{
    if (n <= 0) return d;
    size_t k = 0;
    for (; k + 1 < (size_t)n && s[k]; ++k) d[k] = s[k];
    d[k] = 0;
    return d;
}
LPSTR WINAPI lstrcatA(LPSTR d, LPCSTR s) { return strcat(d, s); }
int WINAPI lstrcmpA(LPCSTR a, LPCSTR b) { return strcmp(a, b); }
int WINAPI lstrcmpiA(LPCSTR a, LPCSTR b) { return strcasecmp(a, b); }

HANDLE WINAPI GetStdHandle(DWORD which)
{
    static HANDLE std_h[3];
    int fd = which == STD_INPUT_HANDLE ? 0 : which == STD_OUTPUT_HANDLE ? 1 : which == STD_ERROR_HANDLE ? 2 : -1;
    if (fd < 0) { g_last_error = ERROR_INVALID_HANDLE; return INVALID_HANDLE_VALUE; }
    if (!std_h[fd]) {
        std_h[fd] = h_new(HK_FILE);
        if (HObj *o = h_get(std_h[fd])) o->fd = fd;
    }
    return std_h[fd];
}
BOOL WINAPI SetConsoleCtrlHandler(PHANDLER_ROUTINE, BOOL) { return TRUE; }
HWND WINAPI GetConsoleWindow(void) { return 0; }
BOOL WINAPI AllocConsole(void) { return TRUE; }
BOOL WINAPI FreeConsole(void) { return TRUE; }
BOOL WINAPI AttachConsole(DWORD) { g_last_error = ERROR_ACCESS_DENIED; return FALSE; }
BOOL WINAPI SetConsoleTitleA(LPCSTR) { return TRUE; }

/* ============================================================== this process's memory */
BOOL WINAPI ReadProcessMemory(HANDLE, LPCVOID from, LPVOID to, SIZE_T n, SIZE_T *got)
{
    uint32_t a = (uint32_t)(uintptr_t)from;
    if (got) *got = 0;
    if (a < 0x1000 || (uint64_t)a + n > mem_size()) { g_last_error = 299; return FALSE; }   /* ERROR_PARTIAL_COPY */
    memmove(to, from, n);
    if (got) *got = n;
    return TRUE;
}
BOOL WINAPI WriteProcessMemory(HANDLE, LPVOID to, LPCVOID from, SIZE_T n, SIZE_T *put)
{
    uint32_t a = (uint32_t)(uintptr_t)to;
    if (put) *put = 0;
    if (a < 0x1000 || (uint64_t)a + n > mem_size()) { g_last_error = 299; return FALSE; }
    memmove(to, from, n);
    if (put) *put = n;
    return TRUE;
}

/* The thread information block: StackBase / StackLimit describe the stack that is
   running now (the fiber's own while a fiber runs), FiberData points at the fiber's
   parameter as Windows' does. */
static NT_TIB g_tib;
struct _TEB *NtCurrentTeb(void)
{
    if (g_cur_fiber && g_cur_fiber->stack) {
        g_tib.StackLimit = g_cur_fiber->stack;
        g_tib.StackBase = (char *)g_cur_fiber->stack + g_cur_fiber->stack_size;
    } else {
        g_tib.StackLimit = (PVOID)(uintptr_t)0x1000;
        g_tib.StackBase = (PVOID)(uintptr_t)kStackTop;
    }
    g_tib.FiberData = g_cur_fiber ? (PVOID)&g_cur_fiber->param : 0;
    g_tib.Self = &g_tib;
    return (struct _TEB *)&g_tib;
}

/* ============================================================== directory walks */
static int find_fill(HObj *o, LPWIN32_FIND_DATAA fd)
{
    void **w = (void **)o->aux;               /* [0] DIR *, then the dir path, then the pattern */
    DIR *d = (DIR *)w[0];
    const char *dir = (const char *)(w + 1);
    const char *pat = dir + MAX_PATH;
    struct dirent *e;
    while ((e = readdir(d)) != 0) {
        if (fnmatch(pat, e->d_name, FNM_CASEFOLD) != 0) continue;
        char full[MAX_PATH * 2];
        snprintf(full, sizeof full, "%s/%s", dir, e->d_name);
        struct stat st;
        memset(fd, 0, sizeof *fd);
        if (stat(full, &st) == 0) {
            fd->dwFileAttributes = S_ISDIR(st.st_mode) ? FILE_ATTRIBUTE_DIRECTORY : FILE_ATTRIBUTE_NORMAL;
            fd->nFileSizeLow = (DWORD)st.st_size;
            fd->nFileSizeHigh = (DWORD)((unsigned long long)st.st_size >> 32);
            filetime_from_unix_ns((unsigned long long)st.st_mtim.tv_sec * 1000000000ull + (unsigned long long)st.st_mtim.tv_nsec,
                                  &fd->ftLastWriteTime);
            fd->ftCreationTime = fd->ftLastAccessTime = fd->ftLastWriteTime;
        } else {
            fd->dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
        }
        snprintf(fd->cFileName, sizeof fd->cFileName, "%s", e->d_name);
        return 1;
    }
    return 0;
}
HANDLE WINAPI FindFirstFileA(LPCSTR spec, LPWIN32_FIND_DATAA fd)
{
    char p[MAX_PATH * 2];
    path_fix(spec, p, sizeof p);
    char *slash = strrchr(p, '/');
    const char *pat = slash ? slash + 1 : p;
    char dir[MAX_PATH];
    if (slash) {
        size_t n = (size_t)(slash - p);
        if (n >= sizeof dir) n = sizeof dir - 1;
        memcpy(dir, p, n);
        dir[n] = 0;
        if (!n) strcpy(dir, "/");
    } else {
        strcpy(dir, ".");
    }
    if (!strcmp(pat, "*.*")) pat = "*";
    DIR *d = opendir(dir);
    if (!d) { g_last_error = ERROR_PATH_NOT_FOUND; return INVALID_HANDLE_VALUE; }
    HANDLE h = h_new(HK_FIND);
    HObj *o = h_get(h);
    void **w = o ? (void **)calloc(1, sizeof(void *) + 2 * MAX_PATH) : 0;
    if (!w) { closedir(d); if (o) o->kind = HK_FREE; return INVALID_HANDLE_VALUE; }
    w[0] = d;
    snprintf((char *)(w + 1), MAX_PATH, "%s", dir);
    snprintf((char *)(w + 1) + MAX_PATH, MAX_PATH, "%s", pat);
    o->aux = w;
    if (!find_fill(o, fd)) {
        CloseHandle(h);
        g_last_error = ERROR_FILE_NOT_FOUND;
        return INVALID_HANDLE_VALUE;
    }
    return h;
}
BOOL WINAPI FindNextFileA(HANDLE h, LPWIN32_FIND_DATAA fd)
{
    HObj *o = h_get(h);
    if (!o || o->kind != HK_FIND) { g_last_error = ERROR_INVALID_HANDLE; return FALSE; }
    if (!find_fill(o, fd)) { g_last_error = ERROR_NO_MORE_FILES; return FALSE; }
    return TRUE;
}
BOOL WINAPI FindClose(HANDLE h) { return CloseHandle(h); }
LONG WINAPI CompareFileTime(const FILETIME *a, const FILETIME *b)
{
    unsigned long long x = ((unsigned long long)a->dwHighDateTime << 32) | a->dwLowDateTime;
    unsigned long long y = ((unsigned long long)b->dwHighDateTime << 32) | b->dwLowDateTime;
    return x < y ? -1 : x > y ? 1 : 0;
}

/* ============================================================== MSVC CRT odds */
uintptr_t _beginthreadex(void *, unsigned, unsigned (*)(void *), void *, unsigned, unsigned *)
{
    errno = EAGAIN;
    return 0;
}
uintptr_t _beginthread(void (*)(void *), unsigned, void *) { errno = EAGAIN; return (uintptr_t)-1; }
void _endthreadex(unsigned) {}
int _getpid(void) { return (int)GetCurrentProcessId(); }
intptr_t _execl(const char *, const char *, ...) { errno = ENOSYS; return -1; }
intptr_t _execv(const char *, const char *const *) { errno = ENOSYS; return -1; }
intptr_t _spawnl(int, const char *, const char *, ...) { errno = ENOSYS; return -1; }

void *port_wasm_aligned_malloc(unsigned long size, unsigned long align)
{
    if (align < sizeof(void *)) align = sizeof(void *);
    size = (size + align - 1) & ~(align - 1);
    return aligned_alloc(align, size ? size : align);
}
void port_wasm_aligned_free(void *p) { free(p); }

}  // extern "C"

/* ============================================================== GetProcAddress table */
#define PE(f) {#f, (FARPROC)(void *)&f}
static const ProcEntry kProcs[] = {
    /* kernel32 */
    PE(GetLastError), PE(SetLastError), PE(Sleep), PE(SleepEx), PE(SwitchToThread), PE(GetTickCount),
    PE(GetTickCount64), PE(QueryPerformanceCounter), PE(QueryPerformanceFrequency),
    PE(GetSystemTimeAsFileTime), PE(GetSystemTimePreciseAsFileTime), PE(GetLocalTime), PE(GetSystemTime),
    PE(GetProcessTimes), PE(GetThreadTimes), PE(QueryThreadCycleTime), PE(GetModuleHandleA),
    PE(GetModuleHandleW), PE(LoadLibraryA), PE(LoadLibraryW), PE(LoadLibraryExA), PE(FreeLibrary),
    PE(GetProcAddress), PE(GetModuleFileNameA), PE(GetModuleFileNameW), PE(GetEnvironmentVariableA),
    PE(SetEnvironmentVariableA), PE(GetCurrentProcess), PE(GetCurrentThread), PE(GetCurrentProcessId),
    PE(GetCurrentThreadId), PE(GetProcessAffinityMask), PE(SetThreadAffinityMask), PE(SetPriorityClass),
    PE(SetThreadPriority), PE(GetThreadPriority), PE(SetProcessInformation), PE(SetThreadInformation),
    PE(GetSystemCpuSetInformation), PE(SetThreadSelectedCpuSets), PE(SetThreadDescription),
    PE(SetThreadExecutionState), PE(IsDebuggerPresent), PE(OutputDebugStringA), PE(ExitProcess),
    PE(TerminateProcess), PE(CreateThread), PE(CloseHandle), PE(WaitForSingleObject),
    PE(WaitForSingleObjectEx), PE(WaitForMultipleObjects), PE(CreateEventA), PE(SetEvent), PE(ResetEvent),
    PE(CreateMutexA), PE(ReleaseMutex), PE(CreateWaitableTimerExW), PE(CreateWaitableTimerA),
    PE(SetWaitableTimer), PE(CancelWaitableTimer), PE(VirtualAlloc), PE(VirtualFree), PE(VirtualProtect),
    PE(VirtualQuery), PE(GetSystemInfo), PE(GetNativeSystemInfo), PE(GlobalMemoryStatusEx),
    PE(GetSystemPowerStatus), PE(AddVectoredExceptionHandler), PE(RemoveVectoredExceptionHandler),
    PE(SetUnhandledExceptionFilter), PE(CreateFileA), PE(ReadFile), PE(WriteFile), PE(FlushFileBuffers),
    PE(GetFileSizeEx), PE(DeleteFileA), PE(CopyFileA), PE(MoveFileExA), PE(CreateDirectoryA),
    PE(GetFileAttributesA), PE(GetFileAttributesExA), PE(GetFullPathNameA), PE(GetFullPathNameW),
    PE(ConvertThreadToFiber), PE(CreateFiber), PE(SwitchToFiber), PE(DeleteFiber), PE(ConvertFiberToThread),
    PE(IsThreadAFiber), PE(GetThreadContext), PE(SetThreadContext),
    /* ntdll */
    PE(RtlGetVersion), PE(RtlCaptureStackBackTrace), PE(RtlExitUserProcess), PE(NtTerminateProcess),
    /* user32 */
    PE(RegisterClassA), PE(RegisterClassExA), PE(CreateWindowExA), PE(DestroyWindow), PE(ShowWindow),
    PE(UpdateWindow), PE(IsWindow), PE(IsWindowVisible), PE(IsIconic), PE(IsZoomed), PE(GetParent),
    PE(GetForegroundWindow), PE(SetForegroundWindow), PE(SetFocus), PE(GetFocus), PE(GetActiveWindow),
    PE(EnumWindows), PE(GetWindowThreadProcessId), PE(WindowFromPoint), PE(DefWindowProcA),
    PE(CallWindowProcA), PE(PeekMessageA), PE(GetMessageA), PE(TranslateMessage), PE(DispatchMessageA),
    PE(PostMessageA), PE(SendMessageA), PE(PostQuitMessage), PE(SetWindowTextA), PE(GetWindowLongA),
    PE(SetWindowLongA), PE(SetWindowPos), PE(MoveWindow), PE(GetWindowRect), PE(GetClientRect),
    PE(AdjustWindowRect), PE(AdjustWindowRectEx), PE(ClientToScreen), PE(ScreenToClient),
    PE(GetWindowPlacement), PE(SetWindowPlacement), PE(MonitorFromWindow), PE(MonitorFromPoint),
    PE(GetMonitorInfoA), PE(EnumDisplaySettingsA), PE(GetSystemMetrics), PE(GetDC), PE(ReleaseDC),
    PE(BeginPaint), PE(EndPaint), PE(ValidateRect), PE(InvalidateRect), PE(LoadCursorA), PE(LoadIconA),
    PE(SetCursor), PE(ShowCursor), PE(GetCursorPos), PE(SetCursorPos), PE(ClipCursor), PE(SetCapture),
    PE(ReleaseCapture), PE(GetCapture), PE(GetAsyncKeyState), PE(GetKeyState), PE(SetTimer), PE(KillTimer),
    PE(MessageBoxA), PE(SendInput), PE(SetProcessDPIAware), PE(GetDpiForWindow),
    /* gdi32 */
    PE(StretchDIBits), PE(SetDIBitsToDevice), PE(PatBlt), PE(BitBlt), PE(SetStretchBltMode),
    PE(SetBrushOrgEx), PE(SetGraphicsMode), PE(CreateCompatibleDC), PE(DeleteDC), PE(CreateDIBSection),
    PE(SelectObject), PE(DeleteObject), PE(GetStockObject), PE(CreateSolidBrush), PE(FillRect), PE(GdiFlush),
    /* winmm */
    PE(timeBeginPeriod), PE(timeEndPeriod), PE(timeGetTime), PE(waveOutGetNumDevs), PE(waveOutOpen),
    PE(waveOutClose), PE(waveOutPrepareHeader), PE(waveOutUnprepareHeader), PE(waveOutWrite),
    PE(waveOutReset), PE(waveOutPause), PE(waveOutRestart), PE(waveOutSetVolume),
    /* psapi, dwmapi */
    PE(GetProcessMemoryInfo), PE(DwmFlush), PE(DwmIsCompositionEnabled), PE(DwmSetWindowAttribute), PE(DwmGetCompositionTimingInfo),
    {0, 0}};
#undef PE

static const ProcEntry *proc_table(void) { return kProcs; }
