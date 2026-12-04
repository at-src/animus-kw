/* kernel32: process, memory, files, synchronisation, threads, time, locale and modules. */
#include "win32.h"

#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <sched.h>
#include <setjmp.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#include <windows.h>
#undef CreateFile
#else
#include <dirent.h>
#include <unistd.h>
#endif

#define K32 "kernel32.dll"

#define ERROR_FILE_NOT_FOUND 2
#define ERROR_PATH_NOT_FOUND 3
#define ERROR_INVALID_HANDLE 6
#define ERROR_NO_MORE_FILES 18
#define ERROR_ALREADY_EXISTS 183
#define ERROR_INSUFFICIENT_BUFFER 122
#define INVALID_HANDLE 0xffffffffu
#define WAIT_OBJECT_0 0
#define WAIT_TIMEOUT 0x102u
#define WAIT_FAILED 0xffffffffu
#define INFINITE_WAIT 0xffffffffu

#define STD_INPUT  0x0000f000u
#define STD_OUTPUT 0x0000f004u
#define STD_ERROR  0x0000f008u

static void set_error(uint32_t e) { if (t_self) t_self->last_error = e; }

/* ------------------------------------------------------------------ time */

static double host_seconds(void) {
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

static double g_start_seconds;

double guest_seconds(void) {
    if (g_start_seconds == 0) g_start_seconds = host_seconds();
    return host_seconds() - g_start_seconds;
}

static uint64_t filetime_now(void) {
    /* 100 ns units since 1601-01-01 */
    return (uint64_t)(host_seconds() * 1e7) + 116444736000000000ull;
}

WINAPI_FN(GetTickCount) { RET(0, (uint32_t)(guest_seconds() * 1000.0) + 10000u); }

WINAPI_FN(QueryPerformanceFrequency) {
    W64(ARG(0), 1000000ull);
    RET(1, 1);
}

WINAPI_FN(QueryPerformanceCounter) {
    W64(ARG(0), (uint64_t)(guest_seconds() * 1e6) + 10000000ull);
    RET(1, 1);
}

WINAPI_FN(GetSystemTimeAsFileTime) {
    W64(ARG(0), filetime_now());
    RET(1, 0);
}

static void write_systemtime(uint32_t p, uint64_t ft, int local) {
    time_t t = (time_t)((ft - 116444736000000000ull) / 10000000ull);
    struct tm tm;
#ifdef _WIN32
    if (local) localtime_s(&tm, &t); else gmtime_s(&tm, &t);
#else
    if (local) localtime_r(&t, &tm); else gmtime_r(&t, &tm);
#endif
    W16(p + 0, (uint16_t)(tm.tm_year + 1900));
    W16(p + 2, (uint16_t)(tm.tm_mon + 1));
    W16(p + 4, (uint16_t)tm.tm_wday);
    W16(p + 6, (uint16_t)tm.tm_mday);
    W16(p + 8, (uint16_t)tm.tm_hour);
    W16(p + 10, (uint16_t)tm.tm_min);
    W16(p + 12, (uint16_t)tm.tm_sec);
    W16(p + 14, (uint16_t)((ft / 10000ull) % 1000));
}

WINAPI_FN(GetLocalTime) { write_systemtime(ARG(0), filetime_now(), 1); RET(1, 0); }
WINAPI_FN(GetSystemTime) { write_systemtime(ARG(0), filetime_now(), 0); RET(1, 0); }
WINAPI_FN(FileTimeToSystemTime) { write_systemtime(ARG(1), R64(ARG(0)), 0); RET(2, 1); }
WINAPI_FN(FileTimeToLocalFileTime) { W64(ARG(1), R64(ARG(0))); RET(2, 1); }

WINAPI_FN(GetTimeZoneInformation) {
    memset(HP(ARG(0)), 0, 172);
    RET(1, 0);   /* TIME_ZONE_ID_UNKNOWN: no daylight saving */
}

WINAPI_FN(Sleep) {
    uint32_t ms = ARG(0);
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
    if (ms == 0) sched_yield(); else nanosleep(&ts, NULL);
    RET(1, 0);
}

WINAPI_FN(SleepEx) {
    uint32_t ms = ARG(0);
    struct timespec ts = { (time_t)(ms / 1000), (long)(ms % 1000) * 1000000L };
    if (ms == 0) sched_yield(); else nanosleep(&ts, NULL);
    RET(2, 0);
}

/* ------------------------------------------------------------------ process and errors */

WINAPI_FN(ExitProcess) { process_exit(ARG(0)); RET(1, 0); }
WINAPI_FN(TerminateProcess) { process_exit(ARG(1)); RET(2, 1); }
WINAPI_FN(FatalAppExitA) {
    log_event("fatal-app-exit", "{\"message\":\"%s\"}", jesc(ARG(1) ? GSTR(ARG(1)) : ""));
    process_exit(255);
    RET(2, 0);
}
WINAPI_FN(GetLastError) { RET(0, t_self ? t_self->last_error : 0); }
WINAPI_FN(SetLastError) { set_error(ARG(0)); RET(1, 0); }
WINAPI_FN(GetCurrentProcess) { RET(0, 0xffffffffu); }
WINAPI_FN(GetCurrentThread) { RET(0, 0xfffffffeu); }
WINAPI_FN(GetCurrentProcessId) { RET(0, 1); }
WINAPI_FN(GetCurrentThreadId) { RET(0, t_self ? t_self->id : 1); }
WINAPI_FN(IsDebuggerPresent) { RET(0, 0); }
WINAPI_FN(DebugBreak) { RET(0, 0); }
WINAPI_FN(OutputDebugStringA) {
    log_event("debug-string", "{\"text\":\"%s\"}", jesc(GSTR(ARG(0))));
    RET(1, 0);
}
WINAPI_FN(IsBadReadPtr) { RET(2, ARG(0) == 0 || ARG(0) >= g_mem_size); }
WINAPI_FN(IsBadWritePtr) { RET(2, ARG(0) == 0 || ARG(0) >= g_mem_size); }
WINAPI_FN(IsBadCodePtr) { RET(1, ARG(0) == 0); }
WINAPI_FN(IsBadStringPtrA) { RET(2, ARG(0) == 0 || ARG(0) >= g_mem_size); }
WINAPI_FN(SetErrorMode) { RET(1, 0); }

/* The top-level filter the guest installs; consulted when no frame handles a raise. */
static uint32_t g_unhandled_filter;
WINAPI_FN(SetUnhandledExceptionFilter) {
    uint32_t prev = g_unhandled_filter;
    g_unhandled_filter = ARG(0);
    RET(1, prev);
}
WINAPI_FN(UnhandledExceptionFilter) { RET(1, 0); }
WINAPI_FN(SetHandleCount) { RET(1, ARG(0)); }
WINAPI_FN(IsProcessorFeaturePresent) { RET(1, 0); }

WINAPI_FN(GetVersion) { RET(0, 0x0a280105u); }   /* Windows XP, build 2600 */

WINAPI_FN(GetVersionExA) {
    uint32_t p = ARG(0);
    uint32_t size = R32(p);
    W32(p + 4, 5);          /* major */
    W32(p + 8, 1);          /* minor */
    W32(p + 12, 2600);      /* build */
    W32(p + 16, 2);         /* VER_PLATFORM_WIN32_NT */
    memset(HP(p + 20), 0, 128);
    strcpy((char *)HP(p + 20), "Service Pack 3");
    if (size >= 156) {
        W16(p + 148, 3);
        W16(p + 150, 0);
    }
    RET(1, 1);
}

WINAPI_FN(GetSystemInfo) {
    uint32_t p = ARG(0);
    memset(HP(p), 0, 36);
    W32(p + 4, 0x1000);             /* page size */
    W32(p + 8, 0x10000);            /* minimum application address */
    W32(p + 12, 0x7ffeffff);        /* maximum */
    W32(p + 16, 1);                 /* active processor mask */
    W32(p + 20, 1);                 /* processors */
    W32(p + 24, 586);               /* PROCESSOR_INTEL_PENTIUM */
    W32(p + 28, 0x10000);           /* allocation granularity */
    W16(p + 32, 6);
    RET(1, 0);
}

WINAPI_FN(GlobalMemoryStatus) {
    uint32_t p = ARG(0);
    W32(p + 0, 32);
    W32(p + 4, 20);
    W32(p + 8, 512u << 20);
    W32(p + 12, 384u << 20);
    W32(p + 16, 1024u << 20);
    W32(p + 20, 900u << 20);
    W32(p + 24, 2047u << 20);
    W32(p + 28, 1800u << 20);
    RET(1, 0);
}

/* ------------------------------------------------------------------ command line and environment */

static uint32_t g_cmdline_a, g_cmdline_w, g_env_a, g_env_w;
char g_command_line[1024] = "game.exe";

static uint32_t widen(const char *s) {
    uint32_t n = (uint32_t)strlen(s) + 1;
    uint32_t a = misc_alloc(2 * n);
    for (uint32_t i = 0; i < n; i++) W16(a + 2 * i, (uint8_t)s[i]);
    return a;
}

WINAPI_FN(GetCommandLineA) {
    if (!g_cmdline_a) g_cmdline_a = guest_strdup(g_command_line);
    RET(0, g_cmdline_a);
}

WINAPI_FN(GetCommandLineW) {
    if (!g_cmdline_w) g_cmdline_w = widen(g_command_line);
    RET(0, g_cmdline_w);
}

static const char g_environment[] = "PATH=C:\\Windows\0TEMP=C:\\Temp\0TMP=C:\\Temp\0WINDIR=C:\\Windows\0\0";

WINAPI_FN(GetEnvironmentStrings) {
    if (!g_env_a) {
        g_env_a = misc_alloc(sizeof g_environment);
        memcpy(HP(g_env_a), g_environment, sizeof g_environment);
    }
    RET(0, g_env_a);
}

WINAPI_FN(GetEnvironmentStringsW) {
    if (!g_env_w) {
        g_env_w = misc_alloc(2 * sizeof g_environment);
        for (uint32_t i = 0; i < sizeof g_environment; i++) W16(g_env_w + 2 * i, (uint8_t)g_environment[i]);
    }
    RET(0, g_env_w);
}

WINAPI_FN(FreeEnvironmentStringsA) { RET(1, 1); }
WINAPI_FN(FreeEnvironmentStringsW) { RET(1, 1); }
WINAPI_FN(SetEnvironmentVariableA) { RET(2, 1); }

WINAPI_FN(GetEnvironmentVariableA) {
    const char *name = GSTR(ARG(0));
    const char *p = g_environment;
    size_t nl = strlen(name);
    while (*p) {
        if (strncasecmp_portable(p, name, nl) == 0 && p[nl] == '=') {
            const char *v = p + nl + 1;
            uint32_t len = (uint32_t)strlen(v);
            if (ARG(2) > len) { strcpy((char *)HP(ARG(1)), v); RET(3, len); }
            RET(3, len + 1);
        }
        p += strlen(p) + 1;
    }
    set_error(203);   /* ERROR_ENVVAR_NOT_FOUND */
    RET(3, 0);
}

WINAPI_FN(GetStartupInfoA) {
    uint32_t p = ARG(0);
    memset(HP(p), 0, 68);
    W32(p, 68);
    RET(1, 0);
}

WINAPI_FN(GetStartupInfoW) {
    uint32_t p = ARG(0);
    memset(HP(p), 0, 68);
    W32(p, 68);
    RET(1, 0);
}

/* ------------------------------------------------------------------ modules */

static uint32_t module_handle(const char *name) {
    if (!name) return image_main() ? image_main()->base : 0x400000u;
    const LoadedImage *img = image_find(name);
    if (img) return img->base;
    const LoadedImage *main = image_main();
    if (main) {
        const char *slash = strrchr(name, '\\');
        if (strncasecmp_portable(slash ? slash + 1 : name, main->name, strlen(main->name)) == 0)
            return main->base;
    }
    return 0;
}

/* Modules the host stands in for entirely; GetModuleHandle and LoadLibrary give them a
 * fake handle so GetProcAddress can answer from the import tables. */
static const char *g_host_dlls[] = {
    "kernel32.dll", "user32.dll", "gdi32.dll", "advapi32.dll", "winmm.dll", "ole32.dll", "oleaut32.dll",
    "ddraw.dll", "d3d8.dll", "dsound.dll", "dinput.dll", "dinput8.dll", "dplayx.dll", "version.dll",
    "shell32.dll", "comctl32.dll", "msvcrt.dll", "wsock32.dll", "ws2_32.dll", "imm32.dll", "msvfw32.dll",
    "avifil32.dll", "msacm32.dll", "ntdll.dll", "shlwapi.dll", "comdlg32.dll", "mpr.dll", NULL,
};

static uint32_t host_dll_handle(const char *name) {
    char want[64];
    const char *slash = strrchr(name, '\\');
    snprintf(want, sizeof want, "%s", slash ? slash + 1 : name);
    for (char *p = want; *p; p++) *p = (char)tolower((unsigned char)*p);
    if (!strchr(want, '.')) strncat(want, ".dll", sizeof want - strlen(want) - 1);
    for (int i = 0; g_host_dlls[i]; i++)
        if (strcmp(g_host_dlls[i], want) == 0) return 0x7f000000u + 0x10000u * (uint32_t)i;
    return 0;
}

static const char *host_dll_name(uint32_t h) {
    if (h < 0x7f000000u || (h & 0xffffu)) return NULL;
    uint32_t i = (h - 0x7f000000u) >> 16;
    for (uint32_t k = 0; g_host_dlls[k]; k++)
        if (k == i) return g_host_dlls[k];
    return NULL;
}

uint32_t standin_handle(const char *name);
int standin_is_handle(uint32_t h);
uint32_t standin_proc(uint32_t h, const char *name);

WINAPI_FN(GetModuleHandleA) {
    const char *name = ARG(0) ? GSTR(ARG(0)) : NULL;
    uint32_t h = module_handle(name);
    if (!h && name) h = standin_handle(name);
    if (!h && name) h = host_dll_handle(name);
    if (!h) set_error(126);
    RET(1, h);
}

WINAPI_FN(GetModuleHandleW) {
    char name[260] = {0};
    if (ARG(0)) for (int i = 0; i < 259 && R16(ARG(0) + 2 * i); i++) name[i] = (char)R16(ARG(0) + 2 * i);
    uint32_t h = ARG(0) ? module_handle(name) : module_handle(NULL);
    if (!h && ARG(0)) h = host_dll_handle(name);
    RET(1, h);
}

/* A DLL shipped with the game: map it from the game folder and, when its code was
 * translated, run its entry point with DLL_PROCESS_ATTACH as Windows does. */
static uint32_t load_guest_dll(Cpu *c, const char *name) {
    char host[1024];
    LoadedImage img;
    if (!path_map(name, host, sizeof host, 0) || image_load(host, &img) != 0) return 0;
    if (img.is_dll && img.entry && dispatch_lookup(img.entry)) {
        uint32_t args[3] = { img.base, 1, 0 };
        uint32_t ok = guest_call(c, img.entry, 3, args);
        log_event("dll-main", "{\"image\":\"%s\",\"attach\":%u}", jesc(img.name), ok);
    }
    return img.base;
}

WINAPI_FN(LoadLibraryA) {
    const char *name = GSTR(ARG(0));
    uint32_t h = module_handle(name);
    if (!h) h = standin_handle(name);
    if (!h) h = host_dll_handle(name);
    if (!h) h = load_guest_dll(c, name);
    log_event("load-library", "{\"name\":\"%s\",\"handle\":%u}", jesc(name), h);
    if (!h) set_error(126);
    RET(1, h);
}

WINAPI_FN(LoadLibraryExA) {
    uint32_t a0 = ARG(0);
    const char *name = GSTR(a0);
    uint32_t h = module_handle(name);
    if (!h) h = standin_handle(name);
    if (!h) h = host_dll_handle(name);
    if (!h) h = load_guest_dll(c, name);
    RET(3, h);
}

WINAPI_FN(FreeLibrary) { RET(1, 1); }

WINAPI_FN(GetProcAddress) {
    uint32_t h = ARG(0), np = ARG(1);
    const char *dll = host_dll_name(h);
    uint32_t addr = 0;
    if (standin_is_handle(h)) {
        addr = np >= 0x10000 ? standin_proc(h, GSTR(np)) : 0;
    } else if (dll) {
        if (np >= 0x10000) {
            HostFn fn = import_lookup(dll, GSTR(np));
            if (fn) {
                char *full = malloc(96);
                snprintf(full, 96, "%s!%s", dll, GSTR(np));
                addr = thunk_register(fn, full);
            }
        }
    } else {
        const LoadedImage *img = image_by_base(h);
        if (img) addr = image_proc_address(img, np < 0x10000 ? (const char *)(uintptr_t)np : GSTR(np));
    }
    log_event("get-proc-address", "{\"module\":%u,\"name\":\"%s\",\"found\":%s}", h, jesc(np >= 0x10000 ? GSTR(np) : "#"), jesc(addr ? "true" : "false"));
    if (!addr) set_error(127);
    RET(2, addr);
}

/* The guest path of a module: the system folder for a DLL the host stands in for, the
 * install folder for the game's own images. */
static void module_path(uint32_t h, char *path, size_t n) {
    const char *sys = host_dll_name(h);
    if (sys) { snprintf(path, n, "C:\\Windows\\System32\\%s", sys); return; }
    const LoadedImage *img = h ? image_by_base(h) : NULL;
    if (g_exe_guest_path[0] && (!h || (img && img == image_main()))) { snprintf(path, n, "%s", g_exe_guest_path); return; }
    if (!img) img = image_main();
    snprintf(path, n, "%s\\%s", g_guest_root, img ? img->name : "game.exe");
}

int host_dll_known(const char *name) { return host_dll_handle(name) != 0; }

WINAPI_FN(GetModuleFileNameA) {
    uint32_t h = ARG(0), buf = ARG(1), size = ARG(2);
    char path[300];
    module_path(h, path, sizeof path);
    uint32_t n = (uint32_t)strlen(path);
    if (size == 0) RET(3, 0);
    if (n >= size) n = size - 1;
    memcpy(HP(buf), path, n);
    W8(buf + n, 0);
    RET(3, n);
}

WINAPI_FN(GetModuleFileNameW) {
    uint32_t buf = ARG(1), size = ARG(2);
    char path[300];
    module_path(ARG(0), path, sizeof path);
    uint32_t n = (uint32_t)strlen(path);
    if (size == 0) RET(3, 0);
    if (n >= size) n = size - 1;
    for (uint32_t i = 0; i < n; i++) W16(buf + 2 * i, (uint8_t)path[i]);
    W16(buf + 2 * n, 0);
    RET(3, n);
}

WINAPI_FN(DisableThreadLibraryCalls) { RET(1, 1); }

/* ------------------------------------------------------------------ memory */

#define HEAP_ZERO_MEMORY 0x8u

WINAPI_FN(GetProcessHeap) { RET(0, 0x00ea0000u); }
WINAPI_FN(HeapCreate) { RET(3, 0x00ea0000u); }
WINAPI_FN(HeapDestroy) { RET(1, 1); }
WINAPI_FN(HeapAlloc) { RET(3, heap_alloc(ARG(2), (ARG(1) & HEAP_ZERO_MEMORY) != 0)); }
WINAPI_FN(HeapFree) { heap_free(ARG(2)); RET(3, 1); }
WINAPI_FN(HeapReAlloc) { RET(4, heap_realloc(ARG(2), ARG(3), (ARG(1) & HEAP_ZERO_MEMORY) != 0)); }
WINAPI_FN(HeapSize) { RET(3, heap_owns(ARG(2)) ? heap_size(ARG(2)) : 0xffffffffu); }
WINAPI_FN(HeapValidate) { RET(3, 1); }
WINAPI_FN(HeapCompact) { RET(2, 0x100000); }

WINAPI_FN(GlobalAlloc) { RET(2, heap_alloc(ARG(1), (ARG(0) & 0x40) != 0)); }
WINAPI_FN(GlobalReAlloc) { RET(3, heap_realloc(ARG(0), ARG(1), (ARG(2) & 0x40) != 0)); }
WINAPI_FN(GlobalFree) { heap_free(ARG(0)); RET(1, 0); }
WINAPI_FN(GlobalLock) { RET(1, ARG(0)); }
WINAPI_FN(GlobalUnlock) { RET(1, 1); }
WINAPI_FN(GlobalHandle) { RET(1, ARG(0)); }
WINAPI_FN(GlobalSize) { RET(1, heap_size(ARG(0))); }
WINAPI_FN(LocalAlloc) { RET(2, heap_alloc(ARG(1), (ARG(0) & 0x40) != 0)); }
WINAPI_FN(LocalReAlloc) { RET(3, heap_realloc(ARG(0), ARG(1), (ARG(2) & 0x40) != 0)); }
WINAPI_FN(LocalFree) { heap_free(ARG(0)); RET(1, 0); }
WINAPI_FN(LocalLock) { RET(1, ARG(0)); }
WINAPI_FN(LocalUnlock) { RET(1, 1); }

WINAPI_FN(VirtualAlloc) {
    uint32_t a = valloc_reserve(ARG(0), ARG(1));
    if (!a) set_error(8);
    RET(4, a);
}

WINAPI_FN(VirtualFree) {
    if (ARG(2) & 0x8000u) valloc_release(ARG(0));   /* MEM_RELEASE */
    RET(3, 1);
}

WINAPI_FN(VirtualProtect) {
    if (ARG(3)) W32(ARG(3), 0x04);   /* PAGE_READWRITE */
    RET(4, 1);
}

WINAPI_FN(VirtualQuery) {
    uint32_t addr = ARG(0), info = ARG(1), base = 0, size = 0;
    memset(HP(info), 0, 28);
    if (valloc_query(addr, &base, &size)) {
        W32(info + 0, addr & ~0xfffu);
        W32(info + 4, base);
        W32(info + 8, 0x04);
        W32(info + 12, base + size - (addr & ~0xfffu));
        W32(info + 16, 0x1000);       /* MEM_COMMIT */
        W32(info + 20, 0x04);
        W32(info + 24, 0x20000);      /* MEM_PRIVATE */
    } else {
        W32(info + 0, addr & ~0xfffu);
        W32(info + 4, addr & ~0xffffu);
        W32(info + 8, 0x04);
        W32(info + 12, 0x1000);
        W32(info + 16, 0x1000);
        W32(info + 20, 0x04);
        W32(info + 24, 0x1000000);    /* MEM_IMAGE */
    }
    RET(3, 28);
}

/* ------------------------------------------------------------------ TLS */

WINAPI_FN(TlsAlloc) { RET(0, thread_tls_alloc()); }
WINAPI_FN(TlsFree) { RET(1, thread_tls_free(ARG(0))); }
WINAPI_FN(TlsGetValue) { set_error(0); RET(1, thread_tls_get(ARG(0))); }
WINAPI_FN(TlsSetValue) { thread_tls_set(ARG(0), ARG(1)); RET(2, 1); }

/* ------------------------------------------------------------------ synchronisation
 *
 * Events, mutexes and semaphores share one host object type: a mutex and condition variable
 * with a count. A guest CRITICAL_SECTION holds the index of a host recursive mutex in its
 * first word (DebugInfo), which guest code does not interpret.
 */

typedef struct SyncObj {
    pthread_mutex_t m;
    pthread_cond_t cv;
    int kind;          /* HK_EVENT, HK_MUTEX, HK_SEMAPHORE, HK_THREAD */
    int manual;        /* events */
    int32_t count;     /* event: 1 signaled; semaphore: count; mutex: recursion depth */
    int32_t max;
    uint32_t owner;    /* mutex owner thread id */
    int done;          /* threads: finished */
    uint32_t exit_code;
} SyncObj;

static SyncObj *sync_new(int kind) {
    SyncObj *s = calloc(1, sizeof *s);
    pthread_mutex_init(&s->m, NULL);
    pthread_cond_init(&s->cv, NULL);
    s->kind = kind;
    return s;
}

static uint32_t self_id(void) { return t_self ? t_self->id : 1; }

/* Returns 1 and consumes the signal if the object is signaled for this thread. */
static int sync_try_take(SyncObj *s) {
    switch (s->kind) {
    case HK_EVENT:
        if (!s->count) return 0;
        if (!s->manual) s->count = 0;
        return 1;
    case HK_SEMAPHORE:
        if (s->count <= 0) return 0;
        s->count--;
        return 1;
    case HK_MUTEX:
        if (s->count && s->owner != self_id()) return 0;
        s->owner = self_id();
        s->count++;
        return 1;
    case HK_THREAD:
        return s->done;
    }
    return 1;
}

static void deadline_after(struct timespec *ts, uint32_t ms) {
    timespec_get(ts, TIME_UTC);
    ts->tv_sec += ms / 1000;
    ts->tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts->tv_nsec >= 1000000000L) { ts->tv_sec++; ts->tv_nsec -= 1000000000L; }
}

/* 1 when the object is signaled for this thread, without taking the signal. */
static int sync_ready(SyncObj *s) {
    pthread_mutex_lock(&s->m);
    int r;
    switch (s->kind) {
    case HK_EVENT: r = s->count != 0; break;
    case HK_SEMAPHORE: r = s->count > 0; break;
    case HK_MUTEX: r = !s->count || s->owner == self_id(); break;
    case HK_THREAD: r = s->done; break;
    default: r = 1; break;
    }
    pthread_mutex_unlock(&s->m);
    return r;
}

static uint32_t sync_wait(SyncObj *s, uint32_t ms) {
    struct timespec deadline;
    if (ms != INFINITE_WAIT) deadline_after(&deadline, ms);
    pthread_mutex_lock(&s->m);
    while (!sync_try_take(s)) {
        if (ms == 0) { pthread_mutex_unlock(&s->m); return WAIT_TIMEOUT; }
        int r = ms == INFINITE_WAIT ? pthread_cond_wait(&s->cv, &s->m)
                                    : pthread_cond_timedwait(&s->cv, &s->m, &deadline);
        if (r == ETIMEDOUT && !sync_try_take(s)) { pthread_mutex_unlock(&s->m); return WAIT_TIMEOUT; }
        if (r == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&s->m);
    return WAIT_OBJECT_0;
}

static SyncObj *sync_of(uint32_t h) {
    WinHandle *w = handle_get(h, HK_FREE);
    if (!w) return NULL;
    if (w->kind == HK_EVENT || w->kind == HK_MUTEX || w->kind == HK_SEMAPHORE || w->kind == HK_THREAD)
        return w->obj;
    return NULL;
}

WINAPI_FN(CreateEventA) {
    SyncObj *s = sync_new(HK_EVENT);
    s->manual = ARG(1) != 0;
    s->count = ARG(2) != 0;
    RET(4, handle_new(HK_EVENT, s));
}

WINAPI_FN(CreateEventW) {
    SyncObj *s = sync_new(HK_EVENT);
    s->manual = ARG(1) != 0;
    s->count = ARG(2) != 0;
    RET(4, handle_new(HK_EVENT, s));
}

static void event_set(uint32_t h, int value, int pulse) {
    SyncObj *s = sync_of(h);
    if (!s) return;
    pthread_mutex_lock(&s->m);
    s->count = value;
    if (value) pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->m);
    if (pulse) {
        sched_yield();
        pthread_mutex_lock(&s->m);
        s->count = 0;
        pthread_mutex_unlock(&s->m);
    }
}

/* For other modules (DirectSound notifications, DirectInput events). */
void event_signal(uint32_t handle) { event_set(handle, 1, 0); }

WINAPI_FN(SetEvent) { event_set(ARG(0), 1, 0); RET(1, 1); }
WINAPI_FN(ResetEvent) { event_set(ARG(0), 0, 0); RET(1, 1); }
WINAPI_FN(PulseEvent) { event_set(ARG(0), 1, 1); RET(1, 1); }

WINAPI_FN(CreateMutexA) {
    SyncObj *s = sync_new(HK_MUTEX);
    if (ARG(1)) { s->count = 1; s->owner = self_id(); }
    RET(3, handle_new(HK_MUTEX, s));
}

WINAPI_FN(OpenMutexA) { set_error(2); RET(3, 0); }

WINAPI_FN(ReleaseMutex) {
    SyncObj *s = sync_of(ARG(0));
    if (!s) RET(1, 0);
    pthread_mutex_lock(&s->m);
    if (s->count > 0 && s->owner == self_id() && --s->count == 0) {
        s->owner = 0;
        pthread_cond_broadcast(&s->cv);
    }
    pthread_mutex_unlock(&s->m);
    RET(1, 1);
}

WINAPI_FN(CreateSemaphoreA) {
    SyncObj *s = sync_new(HK_SEMAPHORE);
    s->count = (int32_t)ARG(1);
    s->max = (int32_t)ARG(2);
    RET(4, handle_new(HK_SEMAPHORE, s));
}

WINAPI_FN(ReleaseSemaphore) {
    SyncObj *s = sync_of(ARG(0));
    if (!s) RET(3, 0);
    pthread_mutex_lock(&s->m);
    if (ARG(2)) W32(ARG(2), (uint32_t)s->count);
    s->count += (int32_t)ARG(1);
    if (s->max && s->count > s->max) s->count = s->max;
    pthread_cond_broadcast(&s->cv);
    pthread_mutex_unlock(&s->m);
    RET(3, 1);
}

WINAPI_FN(WaitForSingleObject) {
    uint32_t h = ARG(0);
    SyncObj *s = sync_of(h);
    if (!s) {
        if (h == 0xffffffffu || h == 0xfffffffeu) RET(2, WAIT_TIMEOUT);
        RET(2, WAIT_FAILED);
    }
    RET(2, sync_wait(s, ARG(1)));
}

WINAPI_FN(WaitForSingleObjectEx) {
    SyncObj *s = sync_of(ARG(0));
    RET(3, s ? sync_wait(s, ARG(1)) : WAIT_FAILED);
}

WINAPI_FN(WaitForMultipleObjects) {
    uint32_t n = ARG(0), handles = ARG(1), all = ARG(2), ms = ARG(3);
    double end = ms == INFINITE_WAIT ? 1e300 : guest_seconds() + ms / 1000.0;
    for (;;) {
        if (all) {
            /* Signals are taken only when every object is signaled, as Windows does. */
            int ok = 1;
            for (uint32_t i = 0; i < n && ok; i++) {
                SyncObj *s = sync_of(R32(handles + 4 * i));
                if (s && !sync_ready(s)) ok = 0;
            }
            if (ok) {
                for (uint32_t i = 0; i < n; i++) {
                    SyncObj *s = sync_of(R32(handles + 4 * i));
                    if (s) sync_wait(s, 0);
                }
                RET(4, WAIT_OBJECT_0);
            }
        } else {
            for (uint32_t i = 0; i < n; i++) {
                SyncObj *s = sync_of(R32(handles + 4 * i));
                if (s && sync_wait(s, 0) == WAIT_OBJECT_0) RET(4, WAIT_OBJECT_0 + i);
            }
        }
        if (guest_seconds() >= end) RET(4, WAIT_TIMEOUT);
        struct timespec ts = { 0, 1000000L };
        nanosleep(&ts, NULL);
    }
}

#define MAX_CS 8192
static pthread_mutex_t *g_cs[MAX_CS];
static uint32_t g_cs_count;
static volatile uint8_t g_cs_lock;

static pthread_mutex_t *cs_get(uint32_t cs) {
    uint32_t idx = R32(cs);
    if (idx && idx <= g_cs_count && idx < MAX_CS && g_cs[idx]) return g_cs[idx];
    /* Not initialised by InitializeCriticalSection (static zero storage): create on first use. */
    while (__atomic_test_and_set(&g_cs_lock, __ATOMIC_ACQUIRE)) { }
    idx = R32(cs);
    if (!idx || idx > g_cs_count || !g_cs[idx]) {
        idx = ++g_cs_count;
        pthread_mutexattr_t at;
        pthread_mutexattr_init(&at);
        pthread_mutexattr_settype(&at, PTHREAD_MUTEX_RECURSIVE);
        g_cs[idx] = malloc(sizeof(pthread_mutex_t));
        pthread_mutex_init(g_cs[idx], &at);
        W32(cs, idx);
    }
    __atomic_clear(&g_cs_lock, __ATOMIC_RELEASE);
    return g_cs[idx];
}

WINAPI_FN(InitializeCriticalSection) {
    memset(HP(ARG(0)), 0, 24);
    W32(ARG(0) + 4, 0xffffffffu);   /* LockCount */
    cs_get(ARG(0));
    RET(1, 0);
}

WINAPI_FN(InitializeCriticalSectionAndSpinCount) {
    memset(HP(ARG(0)), 0, 24);
    W32(ARG(0) + 4, 0xffffffffu);
    cs_get(ARG(0));
    RET(2, 1);
}

WINAPI_FN(DeleteCriticalSection) { RET(1, 0); }

WINAPI_FN(EnterCriticalSection) {
    uint32_t cs = ARG(0);
    pthread_mutex_lock(cs_get(cs));
    W32(cs + 8, R32(cs + 8) + 1);      /* RecursionCount */
    W32(cs + 12, self_id());          /* OwningThread */
    RET(1, 0);
}

WINAPI_FN(TryEnterCriticalSection) {
    uint32_t cs = ARG(0);
    if (pthread_mutex_trylock(cs_get(cs)) != 0) RET(1, 0);
    W32(cs + 8, R32(cs + 8) + 1);
    W32(cs + 12, self_id());
    RET(1, 1);
}

WINAPI_FN(LeaveCriticalSection) {
    uint32_t cs = ARG(0);
    uint32_t depth = R32(cs + 8);
    if (depth) {
        W32(cs + 8, depth - 1);
        if (depth == 1) W32(cs + 12, 0);
    }
    pthread_mutex_unlock(cs_get(cs));
    RET(1, 0);
}

WINAPI_FN(InterlockedIncrement) {
    atomic_enter(); uint32_t v = R32(ARG(0)) + 1; W32(ARG(0), v); atomic_leave();
    RET(1, v);
}

WINAPI_FN(InterlockedDecrement) {
    atomic_enter(); uint32_t v = R32(ARG(0)) - 1; W32(ARG(0), v); atomic_leave();
    RET(1, v);
}

WINAPI_FN(InterlockedExchange) {
    atomic_enter(); uint32_t old = R32(ARG(0)); W32(ARG(0), ARG(1)); atomic_leave();
    RET(2, old);
}

WINAPI_FN(InterlockedExchangeAdd) {
    atomic_enter(); uint32_t old = R32(ARG(0)); W32(ARG(0), old + ARG(1)); atomic_leave();
    RET(2, old);
}

WINAPI_FN(InterlockedCompareExchange) {
    atomic_enter();
    uint32_t old = R32(ARG(0));
    if (old == ARG(2)) W32(ARG(0), ARG(1));
    atomic_leave();
    RET(3, old);
}

/* ------------------------------------------------------------------ threads */

typedef struct ThreadStart {
    GuestThread *t;
    uint32_t fn, arg;
    SyncObj *obj;
    int suspended;
    pthread_mutex_t m;
    pthread_cond_t cv;
} ThreadStart;

static _Thread_local jmp_buf *t_exit_jump;

static void *thread_main(void *p) {
    ThreadStart *st = p;
    t_self = st->t;
    pthread_mutex_lock(&st->m);
    while (st->suspended) pthread_cond_wait(&st->cv, &st->m);
    pthread_mutex_unlock(&st->m);
    Cpu *c = &st->t->cpu;
    jmp_buf jb;
    t_exit_jump = &jb;
    uint32_t code = 0;
    if (!setjmp(jb)) {
        uint32_t args[1] = { st->arg };
        code = guest_call(c, st->fn, 1, args);
    } else {
        code = st->obj->exit_code;
    }
    pthread_mutex_lock(&st->obj->m);
    st->obj->done = 1;
    st->obj->exit_code = code;
    pthread_cond_broadcast(&st->obj->cv);
    pthread_mutex_unlock(&st->obj->m);
    return NULL;
}

static ThreadStart *g_starts[1024];
static uint32_t g_start_handles[1024];
static int g_start_count;

WINAPI_FN(CreateThread) {
    uint32_t stack = ARG(1), fn = ARG(2), arg = ARG(3), flags = ARG(4), idp = ARG(5);
    ThreadStart *st = calloc(1, sizeof *st);
    st->t = thread_create_record(stack ? stack : 0x100000u);
    st->fn = fn;
    st->arg = arg;
    st->obj = sync_new(HK_THREAD);
    st->suspended = (flags & 4) != 0;   /* CREATE_SUSPENDED */
    pthread_mutex_init(&st->m, NULL);
    pthread_cond_init(&st->cv, NULL);
    uint32_t h = handle_new(HK_THREAD, st->obj);
    if (g_start_count < 1024) { g_starts[g_start_count] = st; g_start_handles[g_start_count++] = h; }
    if (idp) W32(idp, st->t->id);
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setstacksize(&at, 64u << 20);   /* each guest call is a host frame */
    pthread_t th;
    pthread_create(&th, &at, thread_main, st);
    pthread_detach(th);
    log_event("thread", "{\"create\":%u,\"start\":%u}", st->t->id, fn);
    RET(6, h);
}

WINAPI_FN(ResumeThread) {
    for (int i = 0; i < g_start_count; i++)
        if (g_start_handles[i] == ARG(0)) {
            ThreadStart *st = g_starts[i];
            pthread_mutex_lock(&st->m);
            int was = st->suspended;
            st->suspended = 0;
            pthread_cond_broadcast(&st->cv);
            pthread_mutex_unlock(&st->m);
            RET(1, (uint32_t)was);
        }
    RET(1, 0);
}

WINAPI_FN(SuspendThread) { RET(1, 0); }

WINAPI_FN(ExitThread) {
    for (int i = 0; i < g_start_count; i++)
        if (g_starts[i]->t == t_self) g_starts[i]->obj->exit_code = ARG(0);
    if (t_exit_jump) longjmp(*t_exit_jump, 1);
    process_exit(ARG(0));
    RET(1, 0);
}

WINAPI_FN(TerminateThread) { RET(2, 1); }

WINAPI_FN(GetExitCodeThread) {
    SyncObj *s = sync_of(ARG(0));
    W32(ARG(1), s && s->done ? s->exit_code : 259u);   /* STILL_ACTIVE */
    RET(2, 1);
}

WINAPI_FN(SetThreadPriority) { RET(2, 1); }
WINAPI_FN(GetThreadPriority) { RET(1, 0); }
WINAPI_FN(SetThreadAffinityMask) { RET(2, 1); }
WINAPI_FN(SetPriorityClass) { RET(2, 1); }
WINAPI_FN(GetPriorityClass) { RET(1, 0x20); }
WINAPI_FN(SetProcessAffinityMask) { RET(2, 1); }

WINAPI_FN(DuplicateHandle) {
    if (ARG(3)) W32(ARG(3), ARG(1));
    RET(7, 1);
}

/* ------------------------------------------------------------------ files */

typedef struct FileObj {
    FILE *f;
    int console;      /* 1 stdout, 2 stderr */
} FileObj;

static uint32_t g_std_handles[3];

static uint32_t std_handle(int which) {
    if (!g_std_handles[which]) {
        FileObj *fo = calloc(1, sizeof *fo);
        fo->console = which;
        fo->f = which == 0 ? stdin : which == 1 ? stdout : stderr;
        g_std_handles[which] = handle_new(HK_STD, fo);
    }
    return g_std_handles[which];
}

WINAPI_FN(GetStdHandle) {
    uint32_t which = ARG(0);
    if (which == 0xfffffff6u) RET(1, std_handle(0));
    if (which == 0xfffffff5u) RET(1, std_handle(1));
    if (which == 0xfffffff4u) RET(1, std_handle(2));
    RET(1, INVALID_HANDLE);
}

WINAPI_FN(SetStdHandle) { RET(2, 1); }

static FileObj *file_of(uint32_t h) {
    WinHandle *w = handle_get(h, HK_FREE);
    if (!w || (w->kind != HK_FILE && w->kind != HK_STD)) return NULL;
    return w->obj;
}

WINAPI_FN(GetFileType) {
    WinHandle *w = handle_get(ARG(0), HK_FREE);
    if (!w) RET(1, 0);
    RET(1, w->kind == HK_STD ? 2u : 1u);   /* FILE_TYPE_CHAR / FILE_TYPE_DISK */
}

#define GENERIC_READ 0x80000000u
#define GENERIC_WRITE 0x40000000u
#define CREATE_NEW 1
#define CREATE_ALWAYS 2
#define OPEN_EXISTING 3
#define OPEN_ALWAYS 4
#define TRUNCATE_EXISTING 5

static uint32_t open_file(Cpu *c, const char *guest, uint32_t access, uint32_t disposition) {
    char host[1024];
    int write = (access & GENERIC_WRITE) != 0 || disposition == CREATE_NEW || disposition == CREATE_ALWAYS ||
                disposition == TRUNCATE_EXISTING;
    int found = path_map(guest, host, sizeof host, 0);
    const char *mode = "rb";
    char wpath[1024];
    if (write) {
        if (!path_map(guest, wpath, sizeof wpath, 1)) { set_error(19); return INVALID_HANDLE; }   /* ERROR_WRITE_PROTECT */
        if (found && strcmp(wpath, host) != 0 && disposition != CREATE_ALWAYS && disposition != CREATE_NEW &&
            disposition != TRUNCATE_EXISTING) {
            /* Copy on write: bring the game's file into the save folder first. */
            FILE *src = fopen(host, "rb"), *dst = fopen(wpath, "wb");
            if (src && dst) {
                char buf[65536];
                size_t n;
                while ((n = fread(buf, 1, sizeof buf, src))) fwrite(buf, 1, n, dst);
            }
            if (src) fclose(src);
            if (dst) fclose(dst);
            found = 1;
        } else if (!found) {
            struct stat st;
            found = stat(wpath, &st) == 0;
        }
        snprintf(host, sizeof host, "%s", wpath);
        if (disposition == CREATE_NEW && found) { set_error(80); return INVALID_HANDLE; }
        if (disposition == OPEN_EXISTING && !found) { set_error(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE; }
        if (disposition == TRUNCATE_EXISTING && !found) { set_error(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE; }
        mode = (disposition == CREATE_ALWAYS || disposition == CREATE_NEW || disposition == TRUNCATE_EXISTING ||
                !found) ? "w+b" : "r+b";
        if (disposition == OPEN_ALWAYS || disposition == CREATE_ALWAYS) set_error(found ? ERROR_ALREADY_EXISTS : 0);
    } else {
        if (!found) {
            set_error(ERROR_FILE_NOT_FOUND);
            log_event("file", "{\"open\":\"%s\",\"found\":false}", jesc(guest));
            return INVALID_HANDLE;
        }
        struct stat st;
        if (stat(host, &st) == 0 && (st.st_mode & S_IFDIR)) { set_error(5); return INVALID_HANDLE; }
    }
    FILE *f = fopen(host, mode);
    log_event("file", "{\"open\":\"%s\",\"host\":\"%s\",\"ok\":%s}", jesc(guest), jesc(host), jesc(f ? "true" : "false"));
    if (!f) { set_error(ERROR_FILE_NOT_FOUND); return INVALID_HANDLE; }
    FileObj *fo = calloc(1, sizeof *fo);
    fo->f = f;
    uint32_t h = handle_new(HK_FILE, fo);
    WinHandle *w = handle_get(h, HK_FILE);
    snprintf(w->path, sizeof w->path, "%s", host);
    (void)c;
    return h;
}

WINAPI_FN(CreateFileA) {
    uint32_t h = open_file(c, GSTR(ARG(0)), ARG(1), ARG(4));
    RET(7, h);
}

static void narrow(uint32_t w, char *out, size_t n) {
    size_t i = 0;
    for (; i + 1 < n; i++) {
        uint16_t ch = R16(w + 2 * (uint32_t)i);
        if (!ch) break;
        out[i] = ch < 0x100 ? (char)ch : '?';
    }
    out[i] = 0;
}

WINAPI_FN(CreateFileW) {
    char name[1024];
    narrow(ARG(0), name, sizeof name);
    RET(7, open_file(c, name, ARG(1), ARG(4)));
}

WINAPI_FN(ReadFile) {
    FileObj *fo = file_of(ARG(0));
    uint32_t buf = ARG(1), n = ARG(2), outp = ARG(3);
    if (!fo) { if (outp) W32(outp, 0); set_error(ERROR_INVALID_HANDLE); RET(5, 0); }
    size_t got = fread(HP(buf), 1, n, fo->f);
    if (outp) W32(outp, (uint32_t)got);
    RET(5, 1);
}

WINAPI_FN(WriteFile) {
    FileObj *fo = file_of(ARG(0));
    uint32_t buf = ARG(1), n = ARG(2), outp = ARG(3);
    if (!fo) { if (outp) W32(outp, 0); set_error(ERROR_INVALID_HANDLE); RET(5, 0); }
    size_t put = fwrite(HP(buf), 1, n, fo->f);
    if (fo->console) fflush(fo->f);
    if (outp) W32(outp, (uint32_t)put);
    RET(5, 1);
}

WINAPI_FN(SetFilePointer) {
    FileObj *fo = file_of(ARG(0));
    if (!fo) RET(4, INVALID_HANDLE);
    int64_t dist = (int32_t)ARG(1);
    if (ARG(2)) dist = (int64_t)(((uint64_t)R32(ARG(2)) << 32) | ARG(1));
    int whence = ARG(3) == 0 ? SEEK_SET : ARG(3) == 1 ? SEEK_CUR : SEEK_END;
    if (fseek(fo->f, (long)dist, whence) != 0) { set_error(131); RET(4, INVALID_HANDLE); }
    long pos = ftell(fo->f);
    if (ARG(2)) W32(ARG(2), 0);
    RET(4, (uint32_t)pos);
}

WINAPI_FN(GetFileSize) {
    FileObj *fo = file_of(ARG(0));
    if (!fo) RET(2, INVALID_HANDLE);
    long cur = ftell(fo->f);
    fseek(fo->f, 0, SEEK_END);
    long end = ftell(fo->f);
    fseek(fo->f, cur, SEEK_SET);
    if (ARG(1)) W32(ARG(1), 0);
    RET(2, (uint32_t)end);
}

/* ------------------------------------------------------------------ 16-bit-era file calls
 *
 * The _l* functions and OpenFile take and return HFILE values, which are the same handles
 * CreateFile returns. HFILE_ERROR is -1. */

#define HFILE_ERROR 0xffffffffu
#define OF_READWRITE 2u
#define OF_WRITE 1u
#define OF_DELETE 0x200u
#define OF_CREATE 0x1000u
#define OF_EXIST 0x4000u

static void close_file_handle(uint32_t h) {
    WinHandle *w = handle_get(h, HK_FILE);
    if (!w) return;
    FileObj *fo = w->obj;
    if (fo && fo->f) fclose(fo->f);
    free(fo);
    handle_close(h);
}

static uint32_t lopen_access(uint32_t mode) {
    return (mode & 3u) == OF_WRITE ? GENERIC_WRITE
         : (mode & 3u) == OF_READWRITE ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ;
}

WINAPI_FN(_lopen) {
    uint32_t h = open_file(c, GSTR(ARG(0)), lopen_access(ARG(1)), OPEN_EXISTING);
    RET(2, h == INVALID_HANDLE ? HFILE_ERROR : h);
}

WINAPI_FN(_lcreat) {
    uint32_t h = open_file(c, GSTR(ARG(0)), GENERIC_READ | GENERIC_WRITE, CREATE_ALWAYS);
    RET(2, h == INVALID_HANDLE ? HFILE_ERROR : h);
}

WINAPI_FN(_lread) {
    FileObj *fo = file_of(ARG(0));
    if (!fo) RET(3, HFILE_ERROR);
    RET(3, (uint32_t)fread(HP(ARG(1)), 1, ARG(2), fo->f));
}

WINAPI_FN(_hread) {
    FileObj *fo = file_of(ARG(0));
    if (!fo) RET(3, HFILE_ERROR);
    RET(3, (uint32_t)fread(HP(ARG(1)), 1, ARG(2), fo->f));
}

WINAPI_FN(_lwrite) {
    FileObj *fo = file_of(ARG(0));
    if (!fo) RET(3, HFILE_ERROR);
    RET(3, (uint32_t)fwrite(HP(ARG(1)), 1, ARG(2), fo->f));
}

WINAPI_FN(_llseek) {
    FileObj *fo = file_of(ARG(0));
    if (!fo) RET(3, HFILE_ERROR);
    int whence = ARG(2) == 0 ? SEEK_SET : ARG(2) == 1 ? SEEK_CUR : SEEK_END;
    if (fseek(fo->f, (long)(int32_t)ARG(1), whence) != 0) RET(3, HFILE_ERROR);
    RET(3, (uint32_t)ftell(fo->f));
}

WINAPI_FN(_lclose) {
    if (!handle_get(ARG(0), HK_FILE)) RET(1, HFILE_ERROR);
    close_file_handle(ARG(0));
    RET(1, 0);
}

/* OpenFile fills an OFSTRUCT: cBytes, fFixedDisk, nErrCode, two reserved words, then the
 * full path (128 bytes). */
WINAPI_FN(OpenFile) {
    const char *name = GSTR(ARG(0));
    uint32_t of = ARG(1), style = ARG(2);
    if (of) {
        W8(of, 136);
        W8(of + 1, 1);
        W16(of + 2, 0);
        snprintf((char *)HP(of + 8), 128, "%s", name);
    }
    if (style & OF_DELETE) {
        char host[1024];
        path_map(name, host, sizeof host, 1);
        if (remove(host) != 0) {
            if (of) W16(of + 2, ERROR_FILE_NOT_FOUND);
            RET(3, HFILE_ERROR);
        }
        RET(3, 1);
    }
    uint32_t h = open_file(c, name, (style & OF_CREATE) ? GENERIC_READ | GENERIC_WRITE : lopen_access(style),
                           (style & OF_CREATE) ? CREATE_ALWAYS : OPEN_EXISTING);
    if (h == INVALID_HANDLE) {
        if (of) W16(of + 2, ERROR_FILE_NOT_FOUND);
        RET(3, HFILE_ERROR);
    }
    if (style & OF_EXIST) {
        close_file_handle(h);
        RET(3, 1);
    }
    RET(3, h);
}

/* MulDiv rounds the quotient of the 64-bit product to the nearest integer, halves away from
 * zero; a zero divisor or a result that does not fit gives -1. */
WINAPI_FN(MulDiv) {
    int64_t a = (int32_t)ARG(0), b = (int32_t)ARG(1), d = (int32_t)ARG(2);
    if (d == 0) RET(3, 0xffffffffu);
    int64_t p = a * b;
    int neg = (p < 0) != (d < 0);
    int64_t ap = p < 0 ? -p : p, ad = d < 0 ? -d : d;
    int64_t q = (ap + ad / 2) / ad;
    q = neg ? -q : q;
    if (q > INT32_MAX || q < INT32_MIN) RET(3, 0xffffffffu);
    RET(3, (uint32_t)(int32_t)q);
}

/* Names <path>\<prefix><hex>.TMP. With uUnique 0 it picks a number whose file does not exist
 * yet and creates the file, as Windows does. */
WINAPI_FN(GetTempFileNameA) {
    const char *dir = GSTR(ARG(0)), *prefix = ARG(1) ? GSTR(ARG(1)) : "";
    uint32_t unique = ARG(2) & 0xffffu, out = ARG(3);
    static uint32_t next = 1;
    char name[300], host[1024];
    if (unique) {
        snprintf(name, sizeof name, "%s\\%.3s%X.TMP", dir, prefix, unique);
    } else {
        for (int tries = 0; tries < 0xffff; tries++) {
            unique = next++ & 0xffffu;
            if (!unique) continue;
            snprintf(name, sizeof name, "%s\\%.3s%X.TMP", dir, prefix, unique);
            if (!path_map(name, host, sizeof host, 0)) break;
        }
        path_map(name, host, sizeof host, 1);
        FILE *f = fopen(host, "wb");
        if (f) fclose(f);
    }
    snprintf((char *)HP(out), 260, "%s", name);
    RET(4, unique);
}

/* Starting another program is not supported: report that the file was not found. */
WINAPI_FN(WinExec) {
    log_event("win-exec", "{\"command\":\"%s\"}", jesc(GSTR(ARG(0))));
    RET(2, ERROR_FILE_NOT_FOUND);
}

/* All guest memory is resident, so locking always succeeds. */
WINAPI_FN(VirtualLock) { RET(2, 1); }
WINAPI_FN(VirtualUnlock) { RET(2, 1); }

WINAPI_FN(FlushFileBuffers) {
    FileObj *fo = file_of(ARG(0));
    if (fo) fflush(fo->f);
    RET(1, 1);
}

WINAPI_FN(SetEndOfFile) {
    FileObj *fo = file_of(ARG(0));
    if (!fo) RET(1, 0);
    fflush(fo->f);
#ifdef _WIN32
    _chsize(_fileno(fo->f), ftell(fo->f));
#else
    if (ftruncate(fileno(fo->f), ftell(fo->f)) != 0) RET(1, 0);
#endif
    RET(1, 1);
}

/* The file's own modification time (creation and access times report the same). */
WINAPI_FN(GetFileTime) {
    WinHandle *w = handle_get(ARG(0), HK_FILE);
    FileObj *fo = w ? w->obj : NULL;
    uint64_t ft = filetime_now();
    struct stat st;
    if (fo && fo->f && fstat(fileno(fo->f), &st) == 0)
        ft = ((uint64_t)st.st_mtime + 11644473600ull) * 10000000ull;
    else if (!fo || !fo->f) RET(4, 0);
    for (int i = 1; i <= 3; i++) if (ARG(i)) W64(ARG(i), ft);
    RET(4, 1);
}

WINAPI_FN(SetFileTime) { RET(4, 1); }

WINAPI_FN(CloseHandle) {
    uint32_t h = ARG(0);
    WinHandle *w = handle_get(h, HK_FREE);
    if (!w) RET(1, 0);
    if (w->kind == HK_FILE) {
        FileObj *fo = w->obj;
        if (fo && fo->f) fclose(fo->f);
        free(fo);
    }
    handle_close(h);
    RET(1, 1);
}

WINAPI_FN(DeleteFileA) {
    char host[1024];
    path_map(GSTR(ARG(0)), host, sizeof host, 1);
    RET(1, remove(host) == 0);
}

WINAPI_FN(MoveFileA) {
    char from[1024], to[1024];
    path_map(GSTR(ARG(0)), from, sizeof from, 0);
    path_map(GSTR(ARG(1)), to, sizeof to, 1);
    RET(2, rename(from, to) == 0);
}

WINAPI_FN(CopyFileA) {
    char from[1024], to[1024];
    if (!path_map(GSTR(ARG(0)), from, sizeof from, 0)) RET(3, 0);
    path_map(GSTR(ARG(1)), to, sizeof to, 1);
    FILE *s = fopen(from, "rb"), *d = fopen(to, "wb");
    int ok = s && d;
    if (ok) {
        char buf[65536];
        size_t n;
        while ((n = fread(buf, 1, sizeof buf, s))) fwrite(buf, 1, n, d);
    }
    if (s) fclose(s);
    if (d) fclose(d);
    RET(3, ok);
}

WINAPI_FN(CreateDirectoryA) {
    char host[1024];
    path_map(GSTR(ARG(0)), host, sizeof host, 1);
#ifdef _WIN32
    int r = _mkdir(host);
#else
    int r = mkdir(host, 0755);
#endif
    if (r != 0) set_error(ERROR_ALREADY_EXISTS);
    RET(2, r == 0);
}

WINAPI_FN(RemoveDirectoryA) { RET(1, 1); }

static uint32_t file_attributes(const char *guest) {
    char host[1024];
    if (!path_map(guest, host, sizeof host, 0)) {
        set_error(ERROR_FILE_NOT_FOUND);
        return INVALID_HANDLE;
    }
    struct stat st;
    stat(host, &st);
    return (st.st_mode & S_IFDIR) ? 0x10u : 0x80u;   /* DIRECTORY / NORMAL */
}

WINAPI_FN(GetFileAttributesA) { RET(1, file_attributes(GSTR(ARG(0)))); }
WINAPI_FN(SetFileAttributesA) { RET(2, 1); }

/* FindFirstFile over the union of the save folder and the game folder. */
typedef struct FindState {
    char names[512][260];
    uint8_t dirs[512];
    uint32_t sizes[512];
    int count, next;
} FindState;

static int wildcard(const char *pat, const char *s) {
    if (!*pat) return !*s;
    if (*pat == '*') return wildcard(pat + 1, s) || (*s && wildcard(pat, s + 1));
    if (*pat == '?') return *s && wildcard(pat + 1, s + 1);
    return tolower((unsigned char)*pat) == tolower((unsigned char)*s) && wildcard(pat + 1, s + 1);
}

static void find_add_dir(FindState *fs, const char *host_dir, const char *pattern) {
#ifdef _WIN32
    char spec[1100];
    snprintf(spec, sizeof spec, "%s\\*", host_dir);
    WIN32_FIND_DATAA fd;
    HANDLE h = FindFirstFileA(spec, &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    do {
        const char *n = fd.cFileName;
        if (!wildcard(pattern, n) || fs->count >= 512) continue;
        int dup = 0;
        for (int i = 0; i < fs->count; i++) if (strncasecmp_portable(fs->names[i], n, 260) == 0) dup = 1;
        if (dup) continue;
        snprintf(fs->names[fs->count], 260, "%s", n);
        fs->dirs[fs->count] = (fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
        fs->sizes[fs->count] = fd.nFileSizeLow;
        fs->count++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
#else
    DIR *d = opendir(host_dir);
    if (!d) return;
    struct dirent *e;
    while ((e = readdir(d))) {
        if (!wildcard(pattern, e->d_name) || fs->count >= 512) continue;
        int dup = 0;
        for (int i = 0; i < fs->count; i++) if (strncasecmp_portable(fs->names[i], e->d_name, 260) == 0) dup = 1;
        if (dup) continue;
        char full[1400];
        snprintf(full, sizeof full, "%s/%s", host_dir, e->d_name);
        struct stat st;
        stat(full, &st);
        snprintf(fs->names[fs->count], 260, "%s", e->d_name);
        fs->dirs[fs->count] = S_ISDIR(st.st_mode);
        fs->sizes[fs->count] = (uint32_t)st.st_size;
        fs->count++;
    }
    closedir(d);
#endif
}

static void find_fill(FindState *fs, uint32_t out) {
    int i = fs->next++;
    memset(HP(out), 0, 320);
    W32(out, fs->dirs[i] ? 0x10u : 0x80u);
    W32(out + 32, fs->sizes[i]);
    snprintf((char *)HP(out + 44), 260, "%s", fs->names[i]);
}

WINAPI_FN(FindFirstFileA) {
    const char *guest = GSTR(ARG(0));
    char dir[1024], pattern[260];
    const char *slash = strrchr(guest, '\\');
    if (!slash) slash = strrchr(guest, '/');
    if (slash) {
        snprintf(dir, sizeof dir, "%.*s", (int)(slash - guest), guest);
        snprintf(pattern, sizeof pattern, "%s", slash + 1);
    } else {
        snprintf(dir, sizeof dir, ".");
        snprintf(pattern, sizeof pattern, "%s", guest);
    }
    if (strcmp(pattern, "*.*") == 0) snprintf(pattern, sizeof pattern, "*");
    FindState *fs = calloc(1, sizeof *fs);
    char host[1024];
    path_map(dir, host, sizeof host, 1);
    find_add_dir(fs, host, pattern);
    path_map(dir, host, sizeof host, 0);
    find_add_dir(fs, host, pattern);
    log_event("file", "{\"find\":\"%s\",\"matches\":%d}", jesc(guest), fs->count);
    if (!fs->count) { free(fs); set_error(ERROR_FILE_NOT_FOUND); RET(2, INVALID_HANDLE); }
    find_fill(fs, ARG(1));
    RET(2, handle_new(HK_FIND, fs));
}

WINAPI_FN(FindNextFileA) {
    WinHandle *w = handle_get(ARG(0), HK_FIND);
    if (!w) RET(2, 0);
    FindState *fs = w->obj;
    if (fs->next >= fs->count) { set_error(ERROR_NO_MORE_FILES); RET(2, 0); }
    find_fill(fs, ARG(1));
    RET(2, 1);
}

WINAPI_FN(FindClose) {
    WinHandle *w = handle_get(ARG(0), HK_FIND);
    if (w) { free(w->obj); handle_close(ARG(0)); }
    RET(1, 1);
}

WINAPI_FN(GetCurrentDirectoryA) {
    if (!g_current_dir[0]) snprintf(g_current_dir, sizeof g_current_dir, "%s", g_guest_root);
    uint32_t n = (uint32_t)strlen(g_current_dir);
    if (ARG(0) <= n) RET(2, n + 1);
    strcpy((char *)HP(ARG(1)), g_current_dir);
    RET(2, n);
}

WINAPI_FN(SetCurrentDirectoryA) {
    snprintf(g_current_dir, sizeof g_current_dir, "%s", GSTR(ARG(0)));
    RET(1, 1);
}

WINAPI_FN(GetFullPathNameA) {
    const char *in = GSTR(ARG(0));
    char full[520];
    if (in[0] && in[1] == ':') snprintf(full, sizeof full, "%s", in);
    else {
        if (!g_current_dir[0]) snprintf(g_current_dir, sizeof g_current_dir, "%s", g_guest_root);
        snprintf(full, sizeof full, "%s\\%s", g_current_dir, in[0] == '.' && in[1] == '\\' ? in + 2 : in);
    }
    uint32_t n = (uint32_t)strlen(full);
    if (ARG(1) <= n) RET(4, n + 1);
    strcpy((char *)HP(ARG(2)), full);
    if (ARG(3)) {
        char *last = strrchr((char *)HP(ARG(2)), '\\');
        W32(ARG(3), last ? ARG(2) + (uint32_t)(last + 1 - (char *)HP(ARG(2))) : 0);
    }
    RET(4, n);
}

WINAPI_FN(GetWindowsDirectoryA) {
    const char *w = "C:\\Windows";
    if (ARG(1) <= strlen(w)) RET(2, (uint32_t)strlen(w) + 1);
    strcpy((char *)HP(ARG(0)), w);
    RET(2, (uint32_t)strlen(w));
}

WINAPI_FN(GetSystemDirectoryA) {
    const char *w = "C:\\Windows\\System32";
    if (ARG(1) <= strlen(w)) RET(2, (uint32_t)strlen(w) + 1);
    strcpy((char *)HP(ARG(0)), w);
    RET(2, (uint32_t)strlen(w));
}

/* The temporary folder exists, as on Windows: it is made in the save folder on first use. */
WINAPI_FN(GetTempPathA) {
    const char *w = "C:\\Temp\\";
    char host[1024];
    path_map("C:\\Temp\\~", host, sizeof host, 1);   /* makes the folders above the name */
    if (ARG(0) <= strlen(w)) RET(2, (uint32_t)strlen(w) + 1);
    strcpy((char *)HP(ARG(1)), w);
    RET(2, (uint32_t)strlen(w));
}

/* Drives: C: is the install, and the profile can name a CD drive with a volume label. */
char g_cd_label[64];
char g_cd_drive = 'D';

WINAPI_FN(GetLogicalDrives) { RET(0, g_cd_label[0] ? (1u << 2) | (1u << (g_cd_drive - 'A')) : (1u << 2)); }

WINAPI_FN(GetLogicalDriveStringsA) {
    char s[16];
    int n = 0;
    memcpy(s, "C:\\\0", 4); n = 4;
    if (g_cd_label[0]) { s[n++] = g_cd_drive; s[n++] = ':'; s[n++] = '\\'; s[n++] = 0; }
    s[n++] = 0;
    if (ARG(0) < (uint32_t)n) RET(2, (uint32_t)n);
    memcpy(HP(ARG(1)), s, (size_t)n);
    RET(2, (uint32_t)n - 1);
}

WINAPI_FN(GetDriveTypeA) {
    const char *root = ARG(0) ? GSTR(ARG(0)) : "C:\\";
    char d = (char)toupper((unsigned char)root[0]);
    if (d == 'C') RET(1, 3);                                  /* DRIVE_FIXED */
    if (g_cd_label[0] && d == g_cd_drive) RET(1, 5);           /* DRIVE_CDROM */
    RET(1, 1);                                                 /* DRIVE_NO_ROOT_DIR */
}

WINAPI_FN(GetVolumeInformationA) {
    const char *root = ARG(0) ? GSTR(ARG(0)) : "C:\\";
    char d = (char)toupper((unsigned char)root[0]);
    const char *label = d == 'C' ? "SYSTEM" : (g_cd_label[0] && d == g_cd_drive) ? g_cd_label : NULL;
    if (!label) RET(8, 0);
    if (ARG(1) && ARG(2)) snprintf((char *)HP(ARG(1)), ARG(2), "%s", label);
    if (ARG(3)) W32(ARG(3), 0x12345678u);
    if (ARG(4)) W32(ARG(4), 255);
    if (ARG(5)) W32(ARG(5), 0);
    if (ARG(6) && ARG(7)) snprintf((char *)HP(ARG(6)), ARG(7), "%s", d == 'C' ? "NTFS" : "CDFS");
    RET(8, 1);
}

WINAPI_FN(GetDiskFreeSpaceA) {
    if (ARG(1)) W32(ARG(1), 8);
    if (ARG(2)) W32(ARG(2), 512);
    if (ARG(3)) W32(ARG(3), 0x100000);
    if (ARG(4)) W32(ARG(4), 0x200000);
    RET(5, 1);
}

WINAPI_FN(GetDiskFreeSpaceExA) {
    if (ARG(1)) W64(ARG(1), 8ull << 30);
    if (ARG(2)) W64(ARG(2), 16ull << 30);
    if (ARG(3)) W64(ARG(3), 8ull << 30);
    RET(4, 1);
}

/* File mappings: a view is a copy of the file's bytes in guest memory. The mapping keeps
 * the file's host path, because the guest may close the file handle while the mapping
 * stays open (Windows allows that). */
WINAPI_FN(CreateFileMappingA) {
    WinHandle *fw = handle_get(ARG(0), HK_FILE);
    if (!fw || !fw->path[0]) RET(6, 0);
    uint32_t h = handle_new(HK_MAPPING, NULL);
    WinHandle *w = handle_get(h, HK_MAPPING);
    if (w) snprintf(w->path, sizeof w->path, "%s", fw->path);
    RET(6, h);
}

WINAPI_FN(MapViewOfFile) {
    WinHandle *w = handle_get(ARG(0), HK_MAPPING);
    if (!w) RET(5, 0);
    FILE *f = fopen(w->path, "rb");
    if (!f) RET(5, 0);
    uint32_t offset = ARG(2), size = ARG(4);
    fseek(f, 0, SEEK_END);
    long end = ftell(f);
    if (!size) size = end > (long)offset ? (uint32_t)end - offset : 0;
    uint32_t a = size ? valloc_reserve(0, size) : 0;
    fseek(f, (long)offset, SEEK_SET);
    if (a) (void)fread(HP(a), 1, size, f);
    fclose(f);
    RET(5, a);
}

WINAPI_FN(UnmapViewOfFile) { valloc_release(ARG(0)); RET(1, 1); }

/* ------------------------------------------------------------------ resources
 *
 * Walks the resource directory of a loaded image: type, name, language.
 */

static uint32_t res_find_entry(uint32_t root, uint32_t dir, uint32_t id_or_name) {
    uint16_t named = R16(dir + 12), ids = R16(dir + 14);
    for (uint32_t i = 0; i < (uint32_t)named + ids; i++) {
        uint32_t e = dir + 16 + 8 * i;
        uint32_t name = R32(e);
        int match = 0;
        if (id_or_name < 0x10000) match = !(name & 0x80000000u) && name == id_or_name;
        else if (name & 0x80000000u) {
            uint32_t s = root + (name & 0x7fffffffu);
            uint16_t len = R16(s);
            const char *want = GSTR(id_or_name);
            if (want[0] == '#') match = 0;
            else if (strlen(want) == len) {
                match = 1;
                for (uint16_t k = 0; k < len; k++)
                    if (toupper(R16(s + 2 + 2 * k) & 0xff) != toupper((unsigned char)want[k])) match = 0;
            }
        }
        if (match) return R32(e + 4);
    }
    if (id_or_name >= 0x10000 && GSTR(id_or_name)[0] == '#')
        return res_find_entry(root, dir, (uint32_t)atoi(GSTR(id_or_name) + 1));
    return 0;
}

uint32_t find_resource(uint32_t module, uint32_t name, uint32_t type) {
    const LoadedImage *img = image_by_base(module ? module : (image_main() ? image_main()->base : 0));
    if (!img) return 0;
    uint32_t nt = img->base + R32(img->base + 0x3c);
    uint32_t rva = R32(nt + 24 + 96 + 16);
    if (!rva) return 0;
    uint32_t root = img->base + rva;
    uint32_t t = res_find_entry(root, root, type);
    if (!(t & 0x80000000u)) return 0;
    uint32_t n = res_find_entry(root, root + (t & 0x7fffffffu), name);
    if (!(n & 0x80000000u)) return 0;
    uint32_t langs = root + (n & 0x7fffffffu);
    if (R16(langs + 12) + R16(langs + 14) == 0) return 0;
    uint32_t leaf = R32(langs + 16 + 4);
    if (leaf & 0x80000000u) return 0;
    return root + leaf;   /* IMAGE_RESOURCE_DATA_ENTRY, used as the HRSRC */
}

WINAPI_FN(FindResourceA) { RET(3, find_resource(ARG(0), ARG(1), ARG(2))); }

WINAPI_FN(FindResourceExA) { RET(4, find_resource(ARG(0), ARG(2), ARG(1))); }

/* The data of a resource, for user32 and others: its guest address, or 0. */
uint32_t resource_find(uint32_t module, uint32_t name, uint32_t type) {
    uint32_t entry = find_resource(module, name, type);
    const LoadedImage *img = image_by_base(module ? module : (image_main() ? image_main()->base : 0));
    return entry && img ? img->base + R32(entry) : 0;
}

WINAPI_FN(LoadResource) {
    uint32_t hrsrc = ARG(1);
    const LoadedImage *img = image_by_base(ARG(0) ? ARG(0) : image_main()->base);
    RET(2, hrsrc && img ? img->base + R32(hrsrc) : 0);
}

WINAPI_FN(LockResource) { RET(1, ARG(0)); }
WINAPI_FN(FreeResource) { RET(1, 0); }
WINAPI_FN(SizeofResource) { RET(2, ARG(1) ? R32(ARG(1) + 4) : 0); }

/* ------------------------------------------------------------------ strings and locale */

WINAPI_FN(GetACP) { RET(0, 1252); }
WINAPI_FN(GetOEMCP) { RET(0, 437); }
WINAPI_FN(IsValidCodePage) { RET(1, 1); }
WINAPI_FN(GetUserDefaultLCID) { RET(0, 0x0409); }
WINAPI_FN(GetSystemDefaultLCID) { RET(0, 0x0409); }
WINAPI_FN(GetUserDefaultLangID) { RET(0, 0x0409); }
WINAPI_FN(GetSystemDefaultLangID) { RET(0, 0x0409); }
WINAPI_FN(GetThreadLocale) { RET(0, 0x0409); }
WINAPI_FN(IsValidLocale) { RET(2, 1); }
WINAPI_FN(IsDBCSLeadByte) { RET(1, 0); }
WINAPI_FN(IsDBCSLeadByteEx) { RET(2, 0); }

WINAPI_FN(GetCPInfo) {
    uint32_t p = ARG(1);
    memset(HP(p), 0, 20);
    W32(p, 1);          /* MaxCharSize */
    W8(p + 4, '?');     /* DefaultChar */
    RET(2, 1);
}

WINAPI_FN(MultiByteToWideChar) {
    uint32_t src = ARG(2), dst = ARG(4);
    int32_t n = (int32_t)ARG(3), cap = (int32_t)ARG(5);
    if (n < 0) n = (int32_t)strlen(GSTR(src)) + 1;
    if (cap == 0) RET(6, (uint32_t)n);
    if (n > cap) { set_error(ERROR_INSUFFICIENT_BUFFER); RET(6, 0); }
    for (int32_t i = 0; i < n; i++) W16(dst + 2 * (uint32_t)i, R8(src + (uint32_t)i));
    RET(6, (uint32_t)n);
}

WINAPI_FN(WideCharToMultiByte) {
    uint32_t src = ARG(2), dst = ARG(4);
    int32_t n = (int32_t)ARG(3), cap = (int32_t)ARG(5);
    if (n < 0) { n = 0; while (R16(src + 2 * (uint32_t)n)) n++; n++; }
    if (cap == 0) RET(8, (uint32_t)n);
    if (n > cap) { set_error(ERROR_INSUFFICIENT_BUFFER); RET(8, 0); }
    for (int32_t i = 0; i < n; i++) {
        uint16_t ch = R16(src + 2 * (uint32_t)i);
        W8(dst + (uint32_t)i, ch < 0x100 ? (uint8_t)ch : '?');
    }
    if (ARG(7)) W32(ARG(7), 0);
    RET(8, (uint32_t)n);
}

static uint16_t char_type1(uint8_t ch) {
    uint16_t t = 0;
    if (isupper(ch)) t |= 0x001;
    if (islower(ch)) t |= 0x002;
    if (isdigit(ch)) t |= 0x004;
    if (isspace(ch)) t |= 0x008;
    if (ispunct(ch)) t |= 0x010;
    if (iscntrl(ch)) t |= 0x020;
    if (ch == ' ' || ch == '\t') t |= 0x040;
    if (isxdigit(ch)) t |= 0x080;
    if (isalpha(ch)) t |= 0x100;
    return t;
}

WINAPI_FN(GetStringTypeA) {
    uint32_t src = ARG(2), out = ARG(4);
    int32_t n = (int32_t)ARG(3);
    if (n < 0) n = (int32_t)strlen(GSTR(src)) + 1;
    for (int32_t i = 0; i < n; i++) W16(out + 2 * (uint32_t)i, char_type1(R8(src + (uint32_t)i)));
    RET(5, 1);
}

WINAPI_FN(GetStringTypeW) {
    uint32_t src = ARG(1), out = ARG(3);
    int32_t n = (int32_t)ARG(2);
    if (n < 0) { n = 0; while (R16(src + 2 * (uint32_t)n)) n++; n++; }
    for (int32_t i = 0; i < n; i++) {
        uint16_t ch = R16(src + 2 * (uint32_t)i);
        W16(out + 2 * (uint32_t)i, ch < 0x100 ? char_type1((uint8_t)ch) : 0x100);
    }
    RET(4, 1);
}

static uint32_t lcmap(uint32_t flags, uint32_t src, int32_t n, uint32_t dst, int32_t cap, int wide) {
    if (n < 0) {
        n = 0;
        if (wide) { while (R16(src + 2 * (uint32_t)n)) n++; }
        else n = (int32_t)strlen(GSTR(src));
        n++;
    }
    if (cap == 0) return (uint32_t)n;
    if (n > cap) n = cap;
    for (int32_t i = 0; i < n; i++) {
        uint32_t ch = wide ? R16(src + 2 * (uint32_t)i) : R8(src + (uint32_t)i);
        if (ch < 0x100) {
            if (flags & 0x100) ch = (uint32_t)tolower((int)ch);        /* LCMAP_LOWERCASE */
            if (flags & 0x200) ch = (uint32_t)toupper((int)ch);        /* LCMAP_UPPERCASE */
        }
        if (wide) W16(dst + 2 * (uint32_t)i, (uint16_t)ch); else W8(dst + (uint32_t)i, (uint8_t)ch);
    }
    return (uint32_t)n;
}

WINAPI_FN(LCMapStringA) { RET(6, lcmap(ARG(1), ARG(2), (int32_t)ARG(3), ARG(4), (int32_t)ARG(5), 0)); }
WINAPI_FN(LCMapStringW) { RET(6, lcmap(ARG(1), ARG(2), (int32_t)ARG(3), ARG(4), (int32_t)ARG(5), 1)); }

static int compare_strings(uint32_t flags, uint32_t a, int32_t na, uint32_t b, int32_t nb, int wide) {
    if (na < 0) { na = 0; while (wide ? R16(a + 2 * (uint32_t)na) : R8(a + (uint32_t)na)) na++; }
    if (nb < 0) { nb = 0; while (wide ? R16(b + 2 * (uint32_t)nb) : R8(b + (uint32_t)nb)) nb++; }
    for (int32_t i = 0; i < na && i < nb; i++) {
        uint32_t x = wide ? R16(a + 2 * (uint32_t)i) : R8(a + (uint32_t)i);
        uint32_t y = wide ? R16(b + 2 * (uint32_t)i) : R8(b + (uint32_t)i);
        if (flags & 1) { x = (uint32_t)tolower((int)(x & 0xff)); y = (uint32_t)tolower((int)(y & 0xff)); }
        if (x != y) return x < y ? 1 : 3;
    }
    return na == nb ? 2 : na < nb ? 1 : 3;
}

WINAPI_FN(CompareStringA) {
    RET(6, (uint32_t)compare_strings(ARG(1), ARG(2), (int32_t)ARG(3), ARG(4), (int32_t)ARG(5), 0));
}

WINAPI_FN(CompareStringW) {
    RET(6, (uint32_t)compare_strings(ARG(1), ARG(2), (int32_t)ARG(3), ARG(4), (int32_t)ARG(5), 1));
}

WINAPI_FN(GetLocaleInfoA) {
    uint32_t type = ARG(1) & 0xffff, buf = ARG(2), cap = ARG(3);
    char v[64];
    switch (type) {
    case 0x0001: snprintf(v, sizeof v, "0409"); break;          /* LOCALE_ILANGUAGE */
    case 0x0002: snprintf(v, sizeof v, "English"); break;
    case 0x0003: snprintf(v, sizeof v, "ENU"); break;
    case 0x0007: snprintf(v, sizeof v, "United States"); break;
    case 0x000b: snprintf(v, sizeof v, "437"); break;           /* LOCALE_IDEFAULTCODEPAGE */
    case 0x000e: snprintf(v, sizeof v, "."); break;             /* LOCALE_SDECIMAL */
    case 0x000f: snprintf(v, sizeof v, ","); break;             /* LOCALE_STHOUSAND */
    case 0x1004: snprintf(v, sizeof v, "1252"); break;          /* LOCALE_IDEFAULTANSICODEPAGE */
    case 0x0059: snprintf(v, sizeof v, "en"); break;
    case 0x005a: snprintf(v, sizeof v, "US"); break;
    default: snprintf(v, sizeof v, "0"); break;
    }
    uint32_t n = (uint32_t)strlen(v) + 1;
    if (cap == 0) RET(4, n);
    if (cap < n) RET(4, 0);
    memcpy(HP(buf), v, n);
    RET(4, n);
}

WINAPI_FN(GetLocaleInfoW) {
    uint32_t cap = ARG(3);
    char tmp[64] = "0";
    uint32_t type = ARG(1) & 0xffff;
    if (type == 0x1004) strcpy(tmp, "1252");
    else if (type == 0x000b) strcpy(tmp, "437");
    uint32_t n = (uint32_t)strlen(tmp) + 1;
    if (cap == 0) RET(4, n);
    if (cap < n) RET(4, 0);
    for (uint32_t i = 0; i < n; i++) W16(ARG(2) + 2 * i, (uint8_t)tmp[i]);
    RET(4, n);
}

WINAPI_FN(EnumSystemLocalesA) { RET(2, 1); }

WINAPI_FN(GetDateFormatA) {
    char v[32] = "01/01/2004";
    uint32_t n = (uint32_t)strlen(v) + 1;
    if (!ARG(5)) RET(6, n);
    snprintf((char *)HP(ARG(4)), ARG(5), "%s", v);
    RET(6, n);
}

WINAPI_FN(GetTimeFormatA) {
    char v[32] = "12:00:00";
    uint32_t n = (uint32_t)strlen(v) + 1;
    if (!ARG(5)) RET(6, n);
    snprintf((char *)HP(ARG(4)), ARG(5), "%s", v);
    RET(6, n);
}

WINAPI_FN(lstrlenA) { RET(1, ARG(0) ? (uint32_t)strlen(GSTR(ARG(0))) : 0); }
WINAPI_FN(lstrcpyA) { strcpy((char *)HP(ARG(0)), GSTR(ARG(1))); RET(2, ARG(0)); }
WINAPI_FN(lstrcpynA) {
    uint32_t n = ARG(2);
    if (n) { strncpy((char *)HP(ARG(0)), GSTR(ARG(1)), n - 1); W8(ARG(0) + n - 1, 0); }
    RET(3, ARG(0));
}
WINAPI_FN(lstrcatA) { strcat((char *)HP(ARG(0)), GSTR(ARG(1))); RET(2, ARG(0)); }
WINAPI_FN(lstrcmpA) { RET(2, (uint32_t)strcmp(GSTR(ARG(0)), GSTR(ARG(1)))); }
WINAPI_FN(lstrcmpiA) {
    const char *a = GSTR(ARG(0)), *b = GSTR(ARG(1));
    RET(2, (uint32_t)strncasecmp_portable(a, b, (size_t)-1));
}

WINAPI_FN(FormatMessageA) {
    const char *msg = "error";
    if (ARG(0) & 0x100) {   /* FORMAT_MESSAGE_ALLOCATE_BUFFER */
        uint32_t a = heap_alloc(16, 0);
        strcpy((char *)HP(a), msg);
        W32(ARG(4), a);
    } else if (ARG(4) && ARG(5)) {
        snprintf((char *)HP(ARG(4)), ARG(5), "%s", msg);
    }
    RET(7, (uint32_t)strlen(msg));
}

/* ------------------------------------------------------------------ profile strings (ini files) */

static int ini_read(const char *file, const char *section, const char *key, char *out, size_t n) {
    char host[1024];
    if (!path_map(file, host, sizeof host, 0)) return 0;
    FILE *f = fopen(host, "r");
    if (!f) return 0;
    char line[1024];
    int in_section = 0, found = 0;
    while (fgets(line, sizeof line, f)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') p++;
        if (*p == '[') {
            char *e = strchr(p, ']');
            if (e) { *e = 0; in_section = strncasecmp_portable(p + 1, section, 1024) == 0; }
            continue;
        }
        if (!in_section) continue;
        char *eq = strchr(p, '=');
        if (!eq) continue;
        *eq = 0;
        char *k = p, *ke = eq - 1;
        while (ke > k && (*ke == ' ' || *ke == '\t')) *ke-- = 0;
        if (strncasecmp_portable(k, key, 1024) == 0) {
            char *v = eq + 1;
            v[strcspn(v, "\r\n")] = 0;
            snprintf(out, n, "%s", v);
            found = 1;
            break;
        }
    }
    fclose(f);
    return found;
}

static const char *ini_path(uint32_t file) {
    return file ? GSTR(file) : "win.ini";
}

WINAPI_FN(GetPrivateProfileStringA) {
    char v[1024];
    const char *def = ARG(2) ? GSTR(ARG(2)) : "";
    if (!ARG(0) || !ARG(1) || !ini_read(ini_path(ARG(5)), GSTR(ARG(0)), GSTR(ARG(1)), v, sizeof v))
        snprintf(v, sizeof v, "%s", def);
    uint32_t cap = ARG(4);
    if (!cap) RET(6, 0);
    snprintf((char *)HP(ARG(3)), cap, "%s", v);
    RET(6, (uint32_t)strlen((char *)HP(ARG(3))));
}

WINAPI_FN(GetPrivateProfileIntA) {
    char v[64];
    if (ini_read(ini_path(ARG(3)), GSTR(ARG(0)), GSTR(ARG(1)), v, sizeof v)) RET(4, (uint32_t)atoi(v));
    RET(4, ARG(2));
}

WINAPI_FN(GetProfileStringA) {
    char v[1024];
    const char *def = ARG(2) ? GSTR(ARG(2)) : "";
    snprintf(v, sizeof v, "%s", def);
    if (ARG(4)) snprintf((char *)HP(ARG(3)), ARG(4), "%s", v);
    RET(5, (uint32_t)strlen(v));
}

WINAPI_FN(GetProfileIntA) { RET(3, ARG(2)); }

/* Rewrites the file with the key set, replaced or removed. A NULL key removes the section;
 * a NULL value removes the key. Section and key names compare without case. */
static int ini_line_is_section(const char *line, const char *section) {
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    if (*p != '[') return 0;
    p++;
    size_t n = strlen(section);
    return strncasecmp_portable(p, section, n) == 0 && p[n] == ']';
}

static int ini_line_is_key(const char *line, const char *key) {
    const char *p = line;
    while (*p == ' ' || *p == '\t') p++;
    size_t n = strlen(key);
    if (strncasecmp_portable(p, key, n) != 0) return 0;
    p += n;
    while (*p == ' ' || *p == '\t') p++;
    return *p == '=';
}

WINAPI_FN(WritePrivateProfileStringA) {
    if (!ARG(0)) RET(4, 0);
    const char *section = GSTR(ARG(0)), *key = ARG(1) ? GSTR(ARG(1)) : NULL, *value = ARG(2) ? GSTR(ARG(2)) : NULL;
    char host[1024], rhost[1024];
    int found = path_map(ini_path(ARG(3)), rhost, sizeof rhost, 0);
    path_map(ini_path(ARG(3)), host, sizeof host, 1);
    char *text = NULL;
    size_t len = 0;
    FILE *f = found ? fopen(rhost, "rb") : NULL;
    if (f) {
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        text = malloc((size_t)(n > 0 ? n : 0) + 1);
        len = text ? fread(text, 1, (size_t)(n > 0 ? n : 0), f) : 0;
        fclose(f);
    }
    if (!text) text = calloc(1, 1);
    text[len] = 0;
    FILE *o = fopen(host, "wb");
    if (!o) { free(text); RET(4, 0); }
    int in_section = 0, section_seen = 0, written = 0;
    char *line = text;
    while (*line) {
        char *end = strchr(line, '\n');
        size_t n = end ? (size_t)(end - line + 1) : strlen(line);
        char saved = line[n];
        line[n] = 0;
        int is_header = 0;
        {
            const char *p = line;
            while (*p == ' ' || *p == '\t') p++;
            is_header = *p == '[';
        }
        if (is_header) {
            if (in_section && key && value && !written) { fprintf(o, "%s=%s\r\n", key, value); written = 1; }
            in_section = ini_line_is_section(line, section);
            if (in_section) section_seen = 1;
            if (!(in_section && !key)) fputs(line, o);
        } else if (in_section) {
            if (!key) { /* the section is being removed */ }
            else if (ini_line_is_key(line, key)) {
                if (value && !written) { fprintf(o, "%s=%s\r\n", key, value); written = 1; }
            } else fputs(line, o);
        } else fputs(line, o);
        line[n] = saved;
        line += n;
    }
    if (key && value && !written) {
        if (!section_seen) fprintf(o, "%s[%s]\r\n", len && text[len - 1] != '\n' ? "\r\n" : "", section);
        fprintf(o, "%s=%s\r\n", key, value);
    }
    fclose(o);
    free(text);
    RET(4, 1);
}

/* ------------------------------------------------------------------ exceptions
 *
 * Structured exceptions over the guest's own frame chain at fs:[0]: each registration is
 * { next, handler }, ending at 0xffffffff. RaiseException builds an EXCEPTION_RECORD and a
 * CONTEXT below the raiser's stack and offers them to each handler, called as guest code,
 * cdecl, with (record, registration, context, dispatcher context).
 * ExceptionContinueExecution returns from the raise; ExceptionContinueSearch moves on to
 * the next frame. A handler that takes the exception calls RtlUnwind, which calls every
 * frame above the target again with the unwinding flag and pops it, and then continues at
 * its except block inside the function that registered the frame. A translated function
 * cannot be entered in the middle, so that jump stops as an "seh-continue" fatal with the
 * target, until the translation gives such functions a landing point. */

#define EXC_CONTINUE_EXECUTION 0
#define EXC_CONTINUE_SEARCH 1
#define EXC_UNWINDING 2u
#define EXC_EXIT_UNWIND 4u
#define EXC_NONCONTINUABLE 1u
#define STATUS_UNWIND 0xc0000027u
#define EXC_RECORD_SIZE 80u
#define CONTEXT_SIZE 0x2ccu
#define SEH_END 0xffffffffu

/* Calls a guest handler with every register but eax kept, as the system dispatcher does. */
static uint32_t seh_call(Cpu *c, uint32_t handler, uint32_t record, uint32_t reg, uint32_t ctx) {
    uint32_t ebx = c->ebx, esi = c->esi, edi = c->edi, ebp = c->ebp, ecx = c->ecx, edx = c->edx;
    uint32_t args[4] = { record, reg, ctx, 0 };
    seh_active_enter();
    uint32_t r = guest_call(c, handler, 4, args);
    seh_active_leave();
    c->ebx = ebx, c->esi = esi, c->edi = edi, c->ebp = ebp, c->ecx = ecx, c->edx = edx;
    return r;
}

/* Lowers ESP past a record and a context, fills them, and returns the record address. */
static uint32_t seh_records(Cpu *c, uint32_t code, uint32_t flags, uint32_t n, uint32_t args,
                            uint32_t at, uint32_t *ctx_out) {
    uint32_t esp = c->esp;
    c->esp = (c->esp - (EXC_RECORD_SIZE + CONTEXT_SIZE + 64)) & ~15u;
    uint32_t er = c->esp, ctx = er + EXC_RECORD_SIZE;
    memset(HP(er), 0, EXC_RECORD_SIZE + CONTEXT_SIZE);
    if (n > 15) n = 15;
    W32(er + 0, code);
    W32(er + 4, flags);
    W32(er + 12, at);
    W32(er + 16, n);
    for (uint32_t i = 0; args && i < n; i++) W32(er + 20 + 4 * i, R32(args + 4 * i));
    W32(ctx + 0x00, 0x00010007u);           /* CONTEXT_i386 | CONTROL | INTEGER | SEGMENTS */
    W32(ctx + 0x9c, c->edi); W32(ctx + 0xa0, c->esi); W32(ctx + 0xa4, c->ebx);
    W32(ctx + 0xa8, c->edx); W32(ctx + 0xac, c->ecx); W32(ctx + 0xb0, c->eax);
    W32(ctx + 0xb4, c->ebp); W32(ctx + 0xb8, at);     W32(ctx + 0xc4, esp);
    W32(ctx + 0xc0, get_eflags(c));
    *ctx_out = ctx;
    return er;
}

WINAPI_FN(RaiseException) {
    uint32_t code = ARG(0), flags = ARG(1) & EXC_NONCONTINUABLE, n = ARG(2), args = ARG(3);
    uint32_t ret_addr = R32(c->esp);
    uint32_t esp = c->esp, ctx;
    uint32_t er = seh_records(c, code, flags, n, args, ret_addr, &ctx);
    char detail[96];
    log_event("exception", "{\"code\":%u,\"at\":%u}", code, ret_addr);
    for (uint32_t reg = R32(c->fs_base); reg && reg != SEH_END; reg = R32(reg)) {
        uint32_t r = seh_call(c, R32(reg + 4), er, reg, ctx);
        if (r == EXC_CONTINUE_EXECUTION) {
            if (flags & EXC_NONCONTINUABLE) {
                c->esp = esp;
                snprintf(detail, sizeof detail, "code %08x continued after a noncontinuable raise", code);
                runtime_fatal(c, "raise-exception", ret_addr, detail);
            }
            c->esp = esp;
            RET(4, 0);
        }
    }
    if (g_unhandled_filter) {
        uint32_t ptrs = (er - 8) & ~3u;
        W32(ptrs, er);
        W32(ptrs + 4, ctx);
        uint32_t r = guest_call(c, g_unhandled_filter, 1, &ptrs);
        if (r == 0xffffffffu && !(flags & EXC_NONCONTINUABLE)) {   /* EXCEPTION_CONTINUE_EXECUTION */
            c->esp = esp;
            RET(4, 0);
        }
    }
    c->esp = esp;
    snprintf(detail, sizeof detail, "code %08x not handled", code);
    runtime_fatal(c, "raise-exception", ret_addr, detail);
    RET(4, 0);
}

WINAPI_FN(RtlUnwind) {
    uint32_t target = ARG(0), record = ARG(2), retval = ARG(3);
    uint32_t esp = c->esp, ctx;
    uint32_t flags = EXC_UNWINDING | (target ? 0 : EXC_EXIT_UNWIND);
    uint32_t er = seh_records(c, record ? R32(record) : STATUS_UNWIND, 0, 0, 0, R32(c->esp), &ctx);
    if (record) {
        memcpy(HP(er), HP(record), EXC_RECORD_SIZE);
        W32(er + 4, R32(er + 4) | flags);
        W32(record + 4, R32(record + 4) | flags);
    } else {
        W32(er + 4, flags);
    }
    uint32_t reg = R32(c->fs_base);
    while (reg && reg != SEH_END && reg != target) {
        seh_call(c, R32(reg + 4), record ? record : er, reg, ctx);
        reg = R32(reg);
        W32(c->fs_base, reg);
    }
    c->esp = esp;
    c->eax = retval;
    RET(4, retval);
}

/* ------------------------------------------------------------------ console */

WINAPI_FN(GetConsoleMode) { if (ARG(1)) W32(ARG(1), 3); RET(2, 1); }
WINAPI_FN(SetConsoleMode) { RET(2, 1); }
WINAPI_FN(SetConsoleCtrlHandler) { RET(2, 1); }
WINAPI_FN(GetConsoleCP) { RET(0, 437); }
WINAPI_FN(GetConsoleOutputCP) { RET(0, 437); }

WINAPI_FN(WriteConsoleA) {
    fwrite(HP(ARG(1)), 1, ARG(2), stdout);
    fflush(stdout);
    if (ARG(3)) W32(ARG(3), ARG(2));
    RET(5, 1);
}

/* ------------------------------------------------------------------ table */

TABLE(kernel32_imports,
    IMPORT(K32, GetTickCount), IMPORT(K32, QueryPerformanceFrequency), IMPORT(K32, QueryPerformanceCounter),
    IMPORT(K32, GetSystemTimeAsFileTime), IMPORT(K32, GetLocalTime), IMPORT(K32, GetSystemTime),
    IMPORT(K32, FileTimeToSystemTime), IMPORT(K32, FileTimeToLocalFileTime), IMPORT(K32, GetTimeZoneInformation),
    IMPORT(K32, Sleep), IMPORT(K32, SleepEx),
    IMPORT(K32, ExitProcess), IMPORT(K32, TerminateProcess), IMPORT(K32, FatalAppExitA),
    IMPORT(K32, GetLastError), IMPORT(K32, SetLastError), IMPORT(K32, GetCurrentProcess),
    IMPORT(K32, GetCurrentThread), IMPORT(K32, GetCurrentProcessId), IMPORT(K32, GetCurrentThreadId),
    IMPORT(K32, IsDebuggerPresent), IMPORT(K32, DebugBreak), IMPORT(K32, OutputDebugStringA),
    IMPORT(K32, IsBadReadPtr), IMPORT(K32, IsBadWritePtr), IMPORT(K32, IsBadCodePtr), IMPORT(K32, IsBadStringPtrA),
    IMPORT(K32, SetErrorMode), IMPORT(K32, SetUnhandledExceptionFilter), IMPORT(K32, UnhandledExceptionFilter),
    IMPORT(K32, SetHandleCount), IMPORT(K32, IsProcessorFeaturePresent), IMPORT(K32, GetVersion),
    IMPORT(K32, GetVersionExA), IMPORT(K32, GetSystemInfo), IMPORT(K32, GlobalMemoryStatus),
    IMPORT(K32, GetCommandLineA), IMPORT(K32, GetCommandLineW), IMPORT(K32, GetEnvironmentStrings),
    IMPORT(K32, GetEnvironmentStringsW), IMPORT(K32, FreeEnvironmentStringsA), IMPORT(K32, FreeEnvironmentStringsW),
    IMPORT(K32, SetEnvironmentVariableA), IMPORT(K32, GetEnvironmentVariableA), IMPORT(K32, GetStartupInfoA),
    IMPORT(K32, GetStartupInfoW),
    IMPORT(K32, GetModuleHandleA), IMPORT(K32, GetModuleHandleW), IMPORT(K32, LoadLibraryA),
    IMPORT(K32, LoadLibraryExA), IMPORT(K32, FreeLibrary), IMPORT(K32, GetProcAddress),
    IMPORT(K32, GetModuleFileNameA), IMPORT(K32, GetModuleFileNameW), IMPORT(K32, DisableThreadLibraryCalls),
    IMPORT(K32, GetProcessHeap), IMPORT(K32, HeapCreate), IMPORT(K32, HeapDestroy), IMPORT(K32, HeapAlloc),
    IMPORT(K32, HeapFree), IMPORT(K32, HeapReAlloc), IMPORT(K32, HeapSize), IMPORT(K32, HeapValidate),
    IMPORT(K32, HeapCompact), IMPORT(K32, GlobalAlloc), IMPORT(K32, GlobalReAlloc), IMPORT(K32, GlobalFree),
    IMPORT(K32, GlobalLock), IMPORT(K32, GlobalUnlock), IMPORT(K32, GlobalHandle), IMPORT(K32, GlobalSize),
    IMPORT(K32, LocalAlloc), IMPORT(K32, LocalReAlloc), IMPORT(K32, LocalFree), IMPORT(K32, LocalLock),
    IMPORT(K32, LocalUnlock), IMPORT(K32, VirtualAlloc), IMPORT(K32, VirtualFree), IMPORT(K32, VirtualProtect),
    IMPORT(K32, VirtualQuery),
    IMPORT(K32, TlsAlloc), IMPORT(K32, TlsFree), IMPORT(K32, TlsGetValue), IMPORT(K32, TlsSetValue),
    IMPORT(K32, CreateEventA), IMPORT(K32, CreateEventW), IMPORT(K32, SetEvent), IMPORT(K32, ResetEvent),
    IMPORT(K32, PulseEvent), IMPORT(K32, CreateMutexA), IMPORT(K32, OpenMutexA), IMPORT(K32, ReleaseMutex),
    IMPORT(K32, CreateSemaphoreA), IMPORT(K32, ReleaseSemaphore), IMPORT(K32, WaitForSingleObject),
    IMPORT(K32, WaitForSingleObjectEx), IMPORT(K32, WaitForMultipleObjects),
    IMPORT(K32, InitializeCriticalSection), IMPORT(K32, InitializeCriticalSectionAndSpinCount),
    IMPORT(K32, DeleteCriticalSection), IMPORT(K32, EnterCriticalSection), IMPORT(K32, TryEnterCriticalSection),
    IMPORT(K32, LeaveCriticalSection), IMPORT(K32, InterlockedIncrement), IMPORT(K32, InterlockedDecrement),
    IMPORT(K32, InterlockedExchange), IMPORT(K32, InterlockedExchangeAdd), IMPORT(K32, InterlockedCompareExchange),
    IMPORT(K32, CreateThread), IMPORT(K32, ResumeThread), IMPORT(K32, SuspendThread), IMPORT(K32, ExitThread),
    IMPORT(K32, TerminateThread), IMPORT(K32, GetExitCodeThread), IMPORT(K32, SetThreadPriority),
    IMPORT(K32, GetThreadPriority), IMPORT(K32, SetThreadAffinityMask), IMPORT(K32, SetPriorityClass),
    IMPORT(K32, GetPriorityClass), IMPORT(K32, SetProcessAffinityMask), IMPORT(K32, DuplicateHandle),
    IMPORT(K32, GetStdHandle), IMPORT(K32, SetStdHandle), IMPORT(K32, GetFileType), IMPORT(K32, CreateFileA),
    IMPORT(K32, CreateFileW), IMPORT(K32, ReadFile), IMPORT(K32, WriteFile), IMPORT(K32, SetFilePointer),
    IMPORT(K32, GetFileSize), IMPORT(K32, FlushFileBuffers), IMPORT(K32, SetEndOfFile), IMPORT(K32, GetFileTime),
    IMPORT(K32, SetFileTime), IMPORT(K32, CloseHandle), IMPORT(K32, DeleteFileA), IMPORT(K32, MoveFileA),
    IMPORT(K32, CopyFileA), IMPORT(K32, CreateDirectoryA), IMPORT(K32, RemoveDirectoryA),
    IMPORT(K32, GetFileAttributesA), IMPORT(K32, SetFileAttributesA), IMPORT(K32, FindFirstFileA),
    IMPORT(K32, FindNextFileA), IMPORT(K32, FindClose), IMPORT(K32, GetCurrentDirectoryA),
    IMPORT(K32, SetCurrentDirectoryA), IMPORT(K32, GetFullPathNameA), IMPORT(K32, GetWindowsDirectoryA),
    IMPORT(K32, GetSystemDirectoryA), IMPORT(K32, GetTempPathA), IMPORT(K32, GetLogicalDrives),
    IMPORT(K32, GetLogicalDriveStringsA), IMPORT(K32, GetDriveTypeA), IMPORT(K32, GetVolumeInformationA),
    IMPORT(K32, GetDiskFreeSpaceA), IMPORT(K32, GetDiskFreeSpaceExA), IMPORT(K32, CreateFileMappingA),
    IMPORT(K32, MapViewOfFile), IMPORT(K32, UnmapViewOfFile),
    IMPORT(K32, FindResourceA), IMPORT(K32, FindResourceExA), IMPORT(K32, LoadResource), IMPORT(K32, LockResource),
    IMPORT(K32, FreeResource), IMPORT(K32, SizeofResource),
    IMPORT(K32, GetACP), IMPORT(K32, GetOEMCP), IMPORT(K32, IsValidCodePage), IMPORT(K32, GetUserDefaultLCID),
    IMPORT(K32, GetSystemDefaultLCID), IMPORT(K32, GetUserDefaultLangID), IMPORT(K32, GetSystemDefaultLangID),
    IMPORT(K32, GetThreadLocale), IMPORT(K32, IsValidLocale), IMPORT(K32, IsDBCSLeadByte),
    IMPORT(K32, IsDBCSLeadByteEx), IMPORT(K32, GetCPInfo), IMPORT(K32, MultiByteToWideChar),
    IMPORT(K32, WideCharToMultiByte), IMPORT(K32, GetStringTypeA), IMPORT(K32, GetStringTypeW),
    IMPORT(K32, LCMapStringA), IMPORT(K32, LCMapStringW), IMPORT(K32, CompareStringA), IMPORT(K32, CompareStringW),
    IMPORT(K32, GetLocaleInfoA), IMPORT(K32, GetLocaleInfoW), IMPORT(K32, EnumSystemLocalesA),
    IMPORT(K32, GetDateFormatA), IMPORT(K32, GetTimeFormatA), IMPORT(K32, lstrlenA), IMPORT(K32, lstrcpyA),
    IMPORT(K32, lstrcpynA), IMPORT(K32, lstrcatA), IMPORT(K32, lstrcmpA), IMPORT(K32, lstrcmpiA),
    IMPORT(K32, FormatMessageA),
    IMPORT(K32, GetPrivateProfileStringA), IMPORT(K32, GetPrivateProfileIntA), IMPORT(K32, GetProfileStringA),
    IMPORT(K32, GetProfileIntA), IMPORT(K32, WritePrivateProfileStringA),
    IMPORT(K32, RaiseException), IMPORT(K32, RtlUnwind),
    IMPORT(K32, _lopen), IMPORT(K32, _lcreat), IMPORT(K32, _lread), IMPORT(K32, _hread), IMPORT(K32, _lwrite),
    IMPORT(K32, _llseek), IMPORT(K32, _lclose), IMPORT(K32, OpenFile), IMPORT(K32, MulDiv), IMPORT(K32, GetTempFileNameA),
    IMPORT(K32, WinExec), IMPORT(K32, VirtualLock), IMPORT(K32, VirtualUnlock),
    IMPORT(K32, GetConsoleMode), IMPORT(K32, SetConsoleMode), IMPORT(K32, SetConsoleCtrlHandler),
    IMPORT(K32, GetConsoleCP), IMPORT(K32, GetConsoleOutputCP), IMPORT(K32, WriteConsoleA),
)
