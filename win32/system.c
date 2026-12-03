/* The smaller system DLLs: advapi32 (registry), winmm (timers, multimedia), ole32 (COM),
 * version, imm32, shell32 and a guest wsprintf. */
#include <ctype.h>
#include <pthread.h>
#include <time.h>

#include "com.h"

#define ADV "advapi32.dll"
#define WMM "winmm.dll"
#define OLE "ole32.dll"
#define VER "version.dll"
#define IMM "imm32.dll"
#define SHL "shell32.dll"

double guest_seconds(void);

/* ------------------------------------------------------------------ guest wsprintf */

uint32_t guest_vsprintf(uint32_t dst, uint32_t cap, uint32_t fmt, uint32_t args) {
    char out[2048];
    size_t o = 0;
    const char *f = GSTR(fmt);
    uint32_t ap = args;
    while (*f && o + 1 < sizeof out) {
        if (*f != '%') { out[o++] = *f++; continue; }
        f++;
        if (*f == '%') { out[o++] = '%'; f++; continue; }
        char spec[16] = "%";
        size_t s = 1;
        while (*f && strchr("-+ #0", *f) && s < 10) spec[s++] = *f++;
        while (*f && isdigit((unsigned char)*f) && s < 12) spec[s++] = *f++;
        if (*f == '.') { spec[s++] = *f++; while (*f && isdigit((unsigned char)*f) && s < 14) spec[s++] = *f++; }
        if (*f == 'l' || *f == 'h') f++;
        char conv = *f ? *f++ : 'd';
        char tmp[512];
        if (conv == 's') {
            spec[s++] = 's'; spec[s] = 0;
            uint32_t p = R32(ap); ap += 4;
            snprintf(tmp, sizeof tmp, spec, p ? GSTR(p) : "(null)");
        } else if (conv == 'c') {
            spec[s++] = 'c'; spec[s] = 0;
            snprintf(tmp, sizeof tmp, spec, (int)R32(ap)); ap += 4;
        } else {
            if (conv == 'i') conv = 'd';
            spec[s++] = conv; spec[s] = 0;
            uint32_t v = R32(ap); ap += 4;
            if (conv == 'd') snprintf(tmp, sizeof tmp, spec, (int)v);
            else snprintf(tmp, sizeof tmp, spec, v);
        }
        for (char *t = tmp; *t && o + 1 < sizeof out; t++) out[o++] = *t;
    }
    out[o] = 0;
    if (o >= cap) o = cap - 1;
    memcpy(HP(dst), out, o);
    W8(dst + (uint32_t)o, 0);
    return (uint32_t)o;
}

/* ------------------------------------------------------------------ registry
 *
 * Values live in memory, keyed by full path ("HKEY_LOCAL_MACHINE\Software\...\Name"). The
 * profile preloads values from a text file: one `path=type:value` per line, with type
 * sz or dword.
 */

typedef struct RegValue {
    char path[384];
    uint32_t type;      /* REG_SZ 1, REG_DWORD 4, REG_BINARY 3 */
    uint8_t data[512];
    uint32_t size;
} RegValue;

#define MAX_REG 1024
static RegValue g_reg[MAX_REG];
static int g_reg_count;

typedef struct RegKey { int used; char path[320]; } RegKey;
#define MAX_KEYS 256
static RegKey g_keys[MAX_KEYS];

static void lower(char *s) { for (; *s; s++) *s = (char)tolower((unsigned char)*s); }

static const char *root_name(uint32_t h) {
    switch (h) {
    case 0x80000000u: return "hkey_classes_root";
    case 0x80000001u: return "hkey_current_user";
    case 0x80000002u: return "hkey_local_machine";
    case 0x80000003u: return "hkey_users";
    case 0x80000005u: return "hkey_current_config";
    }
    return NULL;
}

static int key_path(uint32_t h, char *out, size_t n) {
    const char *root = root_name(h);
    if (root) { snprintf(out, n, "%s", root); return 1; }
    uint32_t i = h - 0x00a00000u;
    if (h >= 0x00a00000u && i < MAX_KEYS && g_keys[i].used) { snprintf(out, n, "%s", g_keys[i].path); return 1; }
    return 0;
}

static uint32_t key_open(const char *path) {
    for (uint32_t i = 1; i < MAX_KEYS; i++)
        if (!g_keys[i].used) {
            g_keys[i].used = 1;
            snprintf(g_keys[i].path, sizeof g_keys[i].path, "%s", path);
            lower(g_keys[i].path);
            return 0x00a00000u + i;
        }
    return 0;
}

static int key_exists(const char *path) {
    size_t n = strlen(path);
    for (int i = 0; i < g_reg_count; i++)
        if (strncmp(g_reg[i].path, path, n) == 0 && (g_reg[i].path[n] == '\\' || g_reg[i].path[n] == 0)) return 1;
    return 0;
}

static RegValue *value_find(const char *key, const char *name, int create) {
    char path[400];
    snprintf(path, sizeof path, "%s\\%s", key, name ? name : "");
    lower(path);
    for (int i = 0; i < g_reg_count; i++)
        if (strcmp(g_reg[i].path, path) == 0) return &g_reg[i];
    if (!create || g_reg_count >= MAX_REG) return NULL;
    RegValue *v = &g_reg[g_reg_count++];
    memset(v, 0, sizeof *v);
    snprintf(v->path, sizeof v->path, "%s", path);
    return v;
}

static const char *expand_root(const char *s) {
    static const struct { const char *abbr, *full; } roots[] = {
        {"hklm\\", "hkey_local_machine\\"}, {"hkcu\\", "hkey_current_user\\"}, {"hkcr\\", "hkey_classes_root\\"},
        {"hku\\", "hkey_users\\"},
    };
    static char buf[400];
    for (size_t i = 0; i < sizeof roots / sizeof roots[0]; i++)
        if (strncasecmp_portable(s, roots[i].abbr, strlen(roots[i].abbr)) == 0) {
            snprintf(buf, sizeof buf, "%s%s", roots[i].full, s + strlen(roots[i].abbr));
            return buf;
        }
    return s;
}

int registry_load(const char *file) {
    FILE *f = fopen(file, "r");
    if (!f) return -1;
    char line[1024];
    while (fgets(line, sizeof line, f)) {
        line[strcspn(line, "\r\n")] = 0;
        char *eq = strchr(line, '=');
        if (!eq || line[0] == '#') continue;
        *eq = 0;
        char *val = eq + 1;
        char *colon = strchr(val, ':');
        if (!colon || g_reg_count >= MAX_REG) continue;
        *colon = 0;
        RegValue *v = &g_reg[g_reg_count++];
        memset(v, 0, sizeof *v);
        snprintf(v->path, sizeof v->path, "%s", expand_root(line));
        lower(v->path);
        if (strcmp(val, "dword") == 0) {
            uint32_t d = (uint32_t)strtoul(colon + 1, NULL, 0);
            v->type = 4;
            memcpy(v->data, &d, 4);
            v->size = 4;
        } else {
            v->type = 1;
            snprintf((char *)v->data, sizeof v->data, "%s", colon + 1);
            v->size = (uint32_t)strlen((char *)v->data) + 1;
        }
    }
    fclose(f);
    return 0;
}

static uint32_t reg_open(uint32_t parent, uint32_t sub, uint32_t out, int create) {
    char base[320], path[400];
    if (!key_path(parent, base, sizeof base)) return 6;           /* ERROR_INVALID_HANDLE */
    if (sub && R8(sub)) snprintf(path, sizeof path, "%s\\%s", base, GSTR(sub));
    else snprintf(path, sizeof path, "%s", base);
    lower(path);
    if (!create && !key_exists(path) && !root_name(parent)) {
        log_event("registry", "{\"open\":\"%s\",\"found\":false}", jesc(path));
        return 2;                                                  /* ERROR_FILE_NOT_FOUND */
    }
    if (!create && !key_exists(path)) {
        log_event("registry", "{\"open\":\"%s\",\"found\":false}", jesc(path));
        return 2;
    }
    W32(out, key_open(path));
    return 0;
}

WINAPI_FN(RegOpenKeyA) { RET(3, reg_open(ARG(0), ARG(1), ARG(2), 0)); }
WINAPI_FN(RegOpenKeyExA) { RET(5, reg_open(ARG(0), ARG(1), ARG(4), 0)); }
WINAPI_FN(RegCreateKeyA) { RET(3, reg_open(ARG(0), ARG(1), ARG(2), 1)); }

WINAPI_FN(RegCreateKeyExA) {
    uint32_t r = reg_open(ARG(0), ARG(1), ARG(7), 1);
    if (ARG(8)) W32(ARG(8), 2);    /* REG_OPENED_EXISTING_KEY */
    RET(9, r);
}

WINAPI_FN(RegCloseKey) {
    uint32_t i = ARG(0) - 0x00a00000u;
    if (ARG(0) >= 0x00a00000u && i < MAX_KEYS) g_keys[i].used = 0;
    RET(1, 0);
}

WINAPI_FN(RegQueryValueExA) {
    char key[320];
    if (!key_path(ARG(0), key, sizeof key)) RET(6, 6);
    RegValue *v = value_find(key, ARG(1) ? GSTR(ARG(1)) : "", 0);
    log_event("registry", "{\"query\":\"%s\\\\%s\",\"found\":%s}", jesc(key), jesc(ARG(1) ? GSTR(ARG(1)) : ""),
              v ? "true" : "false");
    if (!v) RET(6, 2);
    if (ARG(3)) W32(ARG(3), v->type);
    uint32_t cap = ARG(5) ? R32(ARG(5)) : 0;
    if (ARG(5)) W32(ARG(5), v->size);
    if (ARG(4)) {
        if (cap < v->size) RET(6, 234);   /* ERROR_MORE_DATA */
        memcpy(HP(ARG(4)), v->data, v->size);
    }
    RET(6, 0);
}

WINAPI_FN(RegQueryValueA) {
    char key[320];
    if (!key_path(ARG(0), key, sizeof key)) RET(4, 6);
    RegValue *v = value_find(key, "", 0);
    if (!v) RET(4, 2);
    if (ARG(2) && ARG(3)) {
        uint32_t cap = R32(ARG(3));
        memcpy(HP(ARG(2)), v->data, v->size < cap ? v->size : cap);
    }
    if (ARG(3)) W32(ARG(3), v->size);
    RET(4, 0);
}

WINAPI_FN(RegSetValueExA) {
    char key[320];
    if (!key_path(ARG(0), key, sizeof key)) RET(6, 6);
    RegValue *v = value_find(key, ARG(1) ? GSTR(ARG(1)) : "", 1);
    if (!v) RET(6, 8);
    v->type = ARG(3);
    v->size = ARG(5) < sizeof v->data ? ARG(5) : (uint32_t)sizeof v->data;
    memcpy(v->data, HP(ARG(4)), v->size);
    RET(6, 0);
}

WINAPI_FN(RegSetValueA) { RET(5, 0); }
WINAPI_FN(RegDeleteValueA) { RET(2, 0); }
WINAPI_FN(RegDeleteKeyA) { RET(2, 0); }
WINAPI_FN(RegEnumKeyExA) { RET(8, 259); }     /* ERROR_NO_MORE_ITEMS */
WINAPI_FN(RegEnumKeyA) { RET(4, 259); }
WINAPI_FN(RegEnumValueA) { RET(8, 259); }
WINAPI_FN(RegFlushKey) { RET(1, 0); }
WINAPI_FN(RegQueryInfoKeyA) {
    for (int i = 4; i <= 10; i++) if (ARG(i)) W32(ARG(i), 0);
    RET(12, 0);
}

WINAPI_FN(GetUserNameA) {
    if (ARG(1)) {
        uint32_t cap = R32(ARG(1));
        if (cap >= 7) strcpy((char *)HP(ARG(0)), "Player");
        W32(ARG(1), 7);
    }
    RET(2, 1);
}

WINAPI_FN(GetComputerNameA) {
    if (ARG(1)) {
        uint32_t cap = R32(ARG(1));
        if (cap >= 7) strcpy((char *)HP(ARG(0)), "ANIMUS");
        W32(ARG(1), 6);
    }
    RET(2, 1);
}

/* ------------------------------------------------------------------ winmm: time */

static uint32_t g_time_base_ms = 10000;

WINAPI_FN(timeGetTime) { RET(0, (uint32_t)(guest_seconds() * 1000.0) + g_time_base_ms); }
WINAPI_FN(timeBeginPeriod) { RET(1, 0); }
WINAPI_FN(timeEndPeriod) { RET(1, 0); }

WINAPI_FN(timeGetDevCaps) {
    W32(ARG(0), 1);
    W32(ARG(0) + 4, 1000000);
    RET(2, 0);
}

WINAPI_FN(timeGetSystemTime) {
    W32(ARG(0), 1);    /* TIME_MS */
    W32(ARG(0) + 4, (uint32_t)(guest_seconds() * 1000.0) + g_time_base_ms);
    RET(2, 0);
}

/* timeSetEvent: one service thread calls each due callback (uID, uMsg, dwUser, 0, 0). A
 * periodic timer keeps its own schedule (start + n * delay), so a slow callback does not
 * stretch the period; one that falls more than 250 ms behind starts again from now. A
 * callback may set new timers, including re-arming itself as a one-shot. */
typedef struct MMTimer {
    int used, periodic;
    uint32_t id, delay, proc, user;
    double due;
} MMTimer;

#define MAX_MMTIMERS 32
static MMTimer g_mm[MAX_MMTIMERS];
static pthread_mutex_t g_mm_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_mm_cond = PTHREAD_COND_INITIALIZER;
static int g_mm_thread_started;
static uint32_t g_mm_next_id = 1;

static double mm_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + ts.tv_nsec / 1e9;
}

static void *mm_thread(void *arg) {
    (void)arg;
    GuestThread *gt = thread_create_record(0x100000);
    t_self = gt;
    pthread_mutex_lock(&g_mm_lock);
    for (;;) {
        int next = -1;
        for (int i = 0; i < MAX_MMTIMERS; i++)
            if (g_mm[i].used && (next < 0 || g_mm[i].due < g_mm[next].due)) next = i;
        if (next < 0) {
            pthread_cond_wait(&g_mm_cond, &g_mm_lock);
            continue;
        }
        double wait = g_mm[next].due - mm_now();
        if (wait > 0) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            long ns = ts.tv_nsec + (long)(wait * 1e9);
            ts.tv_sec += ns / 1000000000L;
            ts.tv_nsec = ns % 1000000000L;
            pthread_cond_timedwait(&g_mm_cond, &g_mm_lock, &ts);
            continue;   /* a timer may have been set or killed meanwhile */
        }
        MMTimer t = g_mm[next];
        if (t.periodic) {
            g_mm[next].due += t.delay / 1000.0;
            if (mm_now() - g_mm[next].due > 0.25) g_mm[next].due = mm_now() + t.delay / 1000.0;
        } else {
            g_mm[next].used = 0;
        }
        pthread_mutex_unlock(&g_mm_lock);
        uint32_t args[5] = { t.id, 0, t.user, 0, 0 };
        guest_call(&gt->cpu, t.proc, 5, args);
        pthread_mutex_lock(&g_mm_lock);
    }
    return NULL;
}

WINAPI_FN(timeSetEvent) {
    pthread_mutex_lock(&g_mm_lock);
    if (!g_mm_thread_started) {
        pthread_t th;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setstacksize(&at, 16u << 20);
        if (pthread_create(&th, &at, mm_thread, NULL) == 0) {
            pthread_detach(th);
            g_mm_thread_started = 1;
        }
    }
    uint32_t id = 0;
    for (int i = 0; i < MAX_MMTIMERS && !id; i++)
        if (!g_mm[i].used) {
            MMTimer *t = &g_mm[i];
            t->used = 1;
            t->id = id = g_mm_next_id++;
            if (!g_mm_next_id) g_mm_next_id = 1;
            t->delay = ARG(0) ? ARG(0) : 1;
            t->proc = ARG(2);
            t->user = ARG(3);
            t->periodic = (ARG(4) & 1) != 0;
            t->due = mm_now() + t->delay / 1000.0;
        }
    pthread_cond_signal(&g_mm_cond);
    pthread_mutex_unlock(&g_mm_lock);
    RET(5, id);
}

WINAPI_FN(timeKillEvent) {
    uint32_t found = 0;
    pthread_mutex_lock(&g_mm_lock);
    for (int i = 0; i < MAX_MMTIMERS; i++)
        if (g_mm[i].used && g_mm[i].id == ARG(0)) { g_mm[i].used = 0; found = 1; }
    pthread_cond_signal(&g_mm_cond);
    pthread_mutex_unlock(&g_mm_lock);
    RET(1, found ? 0u : 11u);   /* TIMERR_NOERROR / MMSYSERR_INVALPARAM */
}

/* ------------------------------------------------------------------ winmm: devices */

#define MMSYSERR_NODRIVER 6
#define MCIERR_DEVICE_NOT_READY 0x114

WINAPI_FN(waveOutGetNumDevs) { RET(0, 0); }
WINAPI_FN(waveInGetNumDevs) { RET(0, 0); }
WINAPI_FN(midiOutGetNumDevs) { RET(0, 0); }
WINAPI_FN(auxGetNumDevs) { RET(0, 0); }
WINAPI_FN(mixerGetNumDevs) { RET(0, 0); }
WINAPI_FN(waveOutOpen) { RET(6, MMSYSERR_NODRIVER); }
WINAPI_FN(waveOutGetDevCapsA) { RET(3, MMSYSERR_NODRIVER); }
WINAPI_FN(midiOutOpen) { RET(5, MMSYSERR_NODRIVER); }
WINAPI_FN(mixerOpen) { RET(5, MMSYSERR_NODRIVER); }
WINAPI_FN(mixerClose) { RET(1, 0); }
WINAPI_FN(mixerGetLineInfoA) { RET(3, MMSYSERR_NODRIVER); }
WINAPI_FN(mixerGetLineControlsA) { RET(3, MMSYSERR_NODRIVER); }
WINAPI_FN(mixerGetControlDetailsA) { RET(3, MMSYSERR_NODRIVER); }
WINAPI_FN(mixerSetControlDetails) { RET(3, MMSYSERR_NODRIVER); }
WINAPI_FN(mixerGetDevCapsA) { RET(3, MMSYSERR_NODRIVER); }
WINAPI_FN(auxGetVolume) { if (ARG(1)) W32(ARG(1), 0xffffffffu); RET(2, 0); }
WINAPI_FN(auxSetVolume) { RET(2, 0); }

WINAPI_FN(mciSendCommandA) {
    log_event("mci", "{\"device\":%u,\"message\":%u}", ARG(0), ARG(1));
    RET(4, MCIERR_DEVICE_NOT_READY);
}

WINAPI_FN(mciSendStringA) {
    log_event("mci", "{\"command\":\"%s\"}", jesc(GSTR(ARG(0))));
    if (ARG(1) && ARG(2)) W8(ARG(1), 0);
    RET(4, MCIERR_DEVICE_NOT_READY);
}

WINAPI_FN(mciGetErrorStringA) {
    if (ARG(1) && ARG(2)) snprintf((char *)HP(ARG(1)), ARG(2), "device not ready");
    RET(3, 1);
}

WINAPI_FN(PlaySoundA) { RET(3, 1); }
WINAPI_FN(sndPlaySoundA) { RET(2, 1); }

WINAPI_FN(joyGetNumDevs) { RET(0, 0); }
WINAPI_FN(joyGetPos) { RET(2, 167); }       /* JOYERR_UNPLUGGED */
WINAPI_FN(joyGetPosEx) { RET(2, 167); }
WINAPI_FN(joyGetDevCapsA) { RET(3, 167); }

/* ------------------------------------------------------------------ ole32 */

#define MAX_FACTORIES 32
static struct { uint8_t clsid[16]; ComFactory make; const char *name; } g_factories[MAX_FACTORIES];
static int g_factory_count;

void com_register_class(const uint8_t clsid[16], ComFactory make, const char *name) {
    if (g_factory_count < MAX_FACTORIES) {
        memcpy(g_factories[g_factory_count].clsid, clsid, 16);
        g_factories[g_factory_count].make = make;
        g_factories[g_factory_count].name = name;
        g_factory_count++;
    }
}

static void guid_str(const uint8_t *g, char *out) {
    uint32_t d1;
    uint16_t d2, d3;
    memcpy(&d1, g, 4); memcpy(&d2, g + 4, 2); memcpy(&d3, g + 6, 2);
    sprintf(out, "%08x-%04x-%04x-%02x%02x-%02x%02x%02x%02x%02x%02x", d1, d2, d3, g[8], g[9], g[10], g[11], g[12],
            g[13], g[14], g[15]);
}

WINAPI_FN(CoInitialize) { RET(1, 0); }
WINAPI_FN(CoInitializeEx) { RET(2, 0); }
WINAPI_FN(CoUninitialize) { RET(0, 0); }
WINAPI_FN(OleInitialize) { RET(1, 0); }
WINAPI_FN(OleUninitialize) { RET(0, 0); }

WINAPI_FN(CoCreateInstance) {
    const uint8_t *clsid = HP(ARG(0)), *iid = HP(ARG(3));
    uint32_t out = ARG(4);
    char cs[40];
    guid_str(clsid, cs);
    for (int i = 0; i < g_factory_count; i++)
        if (memcmp(g_factories[i].clsid, clsid, 16) == 0) {
            uint32_t obj = 0;
            uint32_t hr = g_factories[i].make(c, clsid, iid, &obj);
            W32(out, hr == 0 ? obj : 0);
            log_event("com", "{\"create\":\"%s\",\"class\":\"%s\",\"hr\":%u}", cs, g_factories[i].name, hr);
            RET(5, hr);
        }
    W32(out, 0);
    log_event("com", "{\"create\":\"%s\",\"class\":null}", cs);
    RET(5, 0x80040154u);   /* REGDB_E_CLASSNOTREG */
}

WINAPI_FN(CoCreateGuid) {
    static uint32_t counter = 1;
    uint32_t p = ARG(0);
    W32(p, 0x414e494du); W32(p + 4, counter++); W32(p + 8, (uint32_t)(guest_seconds() * 1000)); W32(p + 12, 0x5355u);
    RET(1, 0);
}

WINAPI_FN(CoTaskMemAlloc) { RET(1, heap_alloc(ARG(0), 0)); }
WINAPI_FN(CoTaskMemFree) { heap_free(ARG(0)); RET(1, 0); }
WINAPI_FN(CoFreeUnusedLibraries) { RET(0, 0); }

/* ------------------------------------------------------------------ version */

/* ------------------------------------------------------------------ version.dll
 *
 * Version resources come from the file itself when it is in the game or save folder: the
 * RT_VERSION resource is read out of the PE file. A DLL the host stands in for (a system
 * DLL) gets a version block with only VS_FIXEDFILEINFO, numbered as the Windows XP SP2
 * files GetVersion's system ships: 5.3.2600.2180 for the DirectX DLLs, 5.1.2600.2180 for
 * the others. VerQueryValueA walks
 * the block the guest holds: "\" gives the fixed info, other paths find the named child, and
 * string values are returned as ANSI copies. */

int host_dll_known(const char *name);   /* kernel32.c */
static void set_error(uint32_t e) { if (t_self) t_self->last_error = e; }

static uint32_t rd32h(const uint8_t *p) { return (uint32_t)p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16h(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

/* The first RT_VERSION resource of a PE file, copied into a malloc'd buffer. */
static uint8_t *file_version_resource(const char *host, uint32_t *len) {
    FILE *f = fopen(host, "rb");
    if (!f) return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = n > 0x40 ? malloc((size_t)n) : NULL;
    if (!b || fread(b, 1, (size_t)n, f) != (size_t)n) { fclose(f); free(b); return NULL; }
    fclose(f);
    uint8_t *out = NULL;
    uint32_t nt = rd32h(b + 0x3c);
    if (nt + 0xf8 > (uint32_t)n || memcmp(b + nt, "PE\0\0", 4) != 0) goto done;
    {
        const uint8_t *coff = b + nt + 4, *opt = coff + 20;
        uint16_t nsec = rd16h(coff + 2), optsz = rd16h(coff + 16);
        uint32_t res_rva = rd32h(opt + 96 + 2 * 8);
        if (!res_rva) goto done;
        const uint8_t *sec = opt + optsz;
        #define RVA_OFF(rva, out_off) do { out_off = 0; \
            for (int i_ = 0; i_ < nsec; i_++) { const uint8_t *s_ = sec + 40 * i_; \
                uint32_t va_ = rd32h(s_ + 12), vs_ = rd32h(s_ + 8), rs_ = rd32h(s_ + 16), ro_ = rd32h(s_ + 20); \
                uint32_t sz_ = vs_ > rs_ ? vs_ : rs_; \
                if ((rva) >= va_ && (rva) < va_ + sz_) { out_off = ro_ + ((rva) - va_); break; } } } while (0)
        uint32_t root;
        RVA_OFF(res_rva, root);
        if (!root || root + 16 > (uint32_t)n) goto done;
        /* type 16 (RT_VERSION), then the first name, then the first language */
        uint32_t dir = root, entry = 0;
        for (int level = 0; level < 3; level++) {
            uint16_t named = rd16h(b + dir + 12), ids = rd16h(b + dir + 14);
            uint32_t pick = 0;
            for (uint32_t i = 0; i < (uint32_t)named + ids && dir + 16 + 8 * i + 8 <= (uint32_t)n; i++) {
                uint32_t e = dir + 16 + 8 * i;
                if (level == 0 && rd32h(b + e) != 16) continue;
                pick = rd32h(b + e + 4);
                break;
            }
            if (!pick) goto done;
            if (level < 2) {
                if (!(pick & 0x80000000u)) goto done;
                dir = root + (pick & 0x7fffffffu);
            } else {
                if (pick & 0x80000000u) goto done;
                entry = root + pick;
            }
        }
        uint32_t data_rva = rd32h(b + entry), size = rd32h(b + entry + 4), off;
        RVA_OFF(data_rva, off);
        #undef RVA_OFF
        if (!off || off + size > (uint32_t)n) goto done;
        out = malloc(size);
        memcpy(out, b + off, size);
        *len = size;
    }
done:
    free(b);
    return out;
}

static const char *base_name(const char *path) {
    const char *a = strrchr(path, '\\'), *b = strrchr(path, '/');
    const char *s = a > b ? a : b;
    return s ? s + 1 : path;
}

/* A version block for a system DLL: VS_VERSION_INFO with VS_FIXEDFILEINFO only. */
static int is_directx_dll(const char *name) {
    static const char *dx[] = { "ddraw", "d3d", "dinput", "dsound", "dplay", "dxdiag", "dmusic", NULL };
    for (int i = 0; dx[i]; i++) if (strncasecmp_portable(name, dx[i], strlen(dx[i])) == 0) return 1;
    return 0;
}

static uint8_t *system_version_block(const char *name, uint32_t *len) {
    static const char key[] = "VS_VERSION_INFO";
    uint8_t *v = calloc(1, 92);
    v[0] = 92; v[2] = 52;                       /* wLength, wValueLength; wType 0 = binary */
    for (int i = 0; key[i]; i++) v[6 + 2 * i] = (uint8_t)key[i];
    uint32_t ms = is_directx_dll(name) ? 0x00050003u : 0x00050001u;
    uint32_t fixed[13] = { 0xFEEF04BDu, 0x00010000u, ms, 0x0A280884u, ms, 0x0A280884u,
                           0x3fu, 0, 0x00040004u, 2, 0, 0, 0 };
    memcpy(v + 40, fixed, sizeof fixed);
    *len = 92;
    return v;
}

static uint8_t *version_block(const char *guest, uint32_t *len) {
    char host[1024];
    if (path_map(guest, host, sizeof host, 0)) {
        uint8_t *v = file_version_resource(host, len);
        if (v) return v;
        set_error(1813);                        /* ERROR_RESOURCE_TYPE_NOT_FOUND */
        return NULL;
    }
    if (host_dll_known(base_name(guest))) return system_version_block(base_name(guest), len);
    set_error(2);
    return NULL;
}

WINAPI_FN(GetFileVersionInfoSizeA) {
    uint32_t len = 0;
    uint8_t *v = version_block(GSTR(ARG(0)), &len);
    if (ARG(1)) W32(ARG(1), 0);
    free(v);
    log_event("version", "{\"file\":\"%s\",\"size\":%u}", jesc(GSTR(ARG(0))), v ? len : 0);
    RET(2, v ? len : 0);
}

WINAPI_FN(GetFileVersionInfoA) {
    uint32_t len = 0, want = ARG(2), out = ARG(3);
    uint8_t *v = version_block(GSTR(ARG(0)), &len);
    if (!v) RET(4, 0);
    memcpy(HP(out), v, len < want ? len : want);
    free(v);
    RET(4, 1);
}

/* Child blocks: wLength, wValueLength, wType, a wide key, padding to 4, the value, padding,
 * then children. Returns the block whose key matches, or 0. */
static uint32_t ver_value_offset(uint32_t blk) {
    uint32_t k = blk + 6;
    while (R16(k)) k += 2;
    k += 2;
    return blk + ((k - blk + 3) & ~3u);
}

static int ver_key_is(uint32_t blk, const char *want, size_t n) {
    uint32_t k = blk + 6;
    for (size_t i = 0; i < n; i++, k += 2)
        if (tolower(R16(k) & 0xff) != tolower((unsigned char)want[i]) || R16(k) >= 0x100) return 0;
    return R16(k) == 0;
}

static uint32_t ver_child(uint32_t blk, const char *want, size_t n) {
    uint32_t end = blk + R16(blk);
    uint32_t val = ver_value_offset(blk);
    uint32_t vlen = R16(blk + 2) * (R16(blk + 4) == 1 ? 2u : 1u);
    uint32_t child = (val + vlen + 3) & ~3u;
    while (child + 6 <= end && R16(child)) {
        if (ver_key_is(child, want, n)) return child;
        child = (child + R16(child) + 3) & ~3u;
    }
    return 0;
}

WINAPI_FN(VerQueryValueA) {
    uint32_t blk = ARG(0), outp = ARG(2), lenp = ARG(3);
    const char *path = GSTR(ARG(1));
    while (*path == '\\') path++;
    while (*path) {
        const char *end = strchr(path, '\\');
        size_t n = end ? (size_t)(end - path) : strlen(path);
        blk = ver_child(blk, path, n);
        if (!blk) RET(4, 0);
        path += n;
        while (*path == '\\') path++;
    }
    uint32_t val = ver_value_offset(blk);
    uint32_t vlen = R16(blk + 2);
    if (R16(blk + 4) == 1) {
        /* a text value: hand out an ANSI copy */
        uint32_t copy = heap_alloc(vlen + 1, 1);
        for (uint32_t i = 0; i < vlen; i++) W8(copy + i, (uint8_t)R16(val + 2 * i));
        W32(outp, copy);
        if (lenp) W32(lenp, vlen ? vlen - 1 : 0);
    } else {
        W32(outp, val);
        if (lenp) W32(lenp, vlen);
    }
    RET(4, vlen != 0);
}

/* ------------------------------------------------------------------ imm32: no input method */

WINAPI_FN(ImmGetContext) { RET(1, 0); }
WINAPI_FN(ImmReleaseContext) { RET(2, 1); }
WINAPI_FN(ImmAssociateContext) { RET(2, 0); }
WINAPI_FN(ImmGetOpenStatus) { RET(1, 0); }
WINAPI_FN(ImmSetOpenStatus) { RET(2, 1); }
WINAPI_FN(ImmNotifyIME) { RET(4, 1); }
WINAPI_FN(ImmGetDefaultIMEWnd) { RET(1, 0); }
WINAPI_FN(ImmGetCompositionStringA) { RET(4, 0); }
WINAPI_FN(ImmSetCompositionWindow) { RET(2, 1); }

/* ------------------------------------------------------------------ shell32 */

WINAPI_FN(ShellExecuteA) { RET(6, 2); }
WINAPI_FN(SHGetSpecialFolderPathA) {
    snprintf((char *)HP(ARG(1)), 260, "%s\\User", g_guest_root);
    RET(4, 1);
}
WINAPI_FN(SHGetFolderPathA) {
    snprintf((char *)HP(ARG(4)), 260, "%s\\User", g_guest_root);
    RET(5, 0);
}

TABLE(system_imports,
    IMPORT(ADV, RegOpenKeyA), IMPORT(ADV, RegOpenKeyExA), IMPORT(ADV, RegCreateKeyA), IMPORT(ADV, RegCreateKeyExA),
    IMPORT(ADV, RegCloseKey), IMPORT(ADV, RegQueryValueExA), IMPORT(ADV, RegQueryValueA), IMPORT(ADV, RegSetValueExA),
    IMPORT(ADV, RegSetValueA), IMPORT(ADV, RegDeleteValueA), IMPORT(ADV, RegDeleteKeyA), IMPORT(ADV, RegEnumKeyExA),
    IMPORT(ADV, RegEnumKeyA), IMPORT(ADV, RegEnumValueA), IMPORT(ADV, RegFlushKey), IMPORT(ADV, RegQueryInfoKeyA),
    IMPORT(ADV, GetUserNameA), IMPORT("kernel32.dll", GetComputerNameA),
    IMPORT(WMM, timeGetTime), IMPORT(WMM, timeBeginPeriod), IMPORT(WMM, timeEndPeriod), IMPORT(WMM, timeGetDevCaps),
    IMPORT(WMM, timeGetSystemTime), IMPORT(WMM, timeSetEvent), IMPORT(WMM, timeKillEvent),
    IMPORT(WMM, waveOutGetNumDevs), IMPORT(WMM, waveInGetNumDevs), IMPORT(WMM, midiOutGetNumDevs),
    IMPORT(WMM, auxGetNumDevs), IMPORT(WMM, mixerGetNumDevs), IMPORT(WMM, waveOutOpen), IMPORT(WMM, waveOutGetDevCapsA),
    IMPORT(WMM, midiOutOpen), IMPORT(WMM, mixerOpen), IMPORT(WMM, mixerClose), IMPORT(WMM, mixerGetLineInfoA),
    IMPORT(WMM, mixerGetLineControlsA), IMPORT(WMM, mixerGetControlDetailsA), IMPORT(WMM, mixerSetControlDetails),
    IMPORT(WMM, mixerGetDevCapsA), IMPORT(WMM, auxGetVolume), IMPORT(WMM, auxSetVolume), IMPORT(WMM, mciSendCommandA),
    IMPORT(WMM, mciSendStringA), IMPORT(WMM, mciGetErrorStringA), IMPORT(WMM, PlaySoundA), IMPORT(WMM, sndPlaySoundA),
    IMPORT(WMM, joyGetNumDevs), IMPORT(WMM, joyGetPos), IMPORT(WMM, joyGetPosEx), IMPORT(WMM, joyGetDevCapsA),
    IMPORT(OLE, CoInitialize), IMPORT(OLE, CoInitializeEx), IMPORT(OLE, CoUninitialize), IMPORT(OLE, OleInitialize),
    IMPORT(OLE, OleUninitialize), IMPORT(OLE, CoCreateInstance), IMPORT(OLE, CoCreateGuid), IMPORT(OLE, CoTaskMemAlloc),
    IMPORT(OLE, CoTaskMemFree), IMPORT(OLE, CoFreeUnusedLibraries),
    IMPORT(VER, GetFileVersionInfoSizeA), IMPORT(VER, GetFileVersionInfoA), IMPORT(VER, VerQueryValueA),
    IMPORT(IMM, ImmGetContext), IMPORT(IMM, ImmReleaseContext), IMPORT(IMM, ImmAssociateContext),
    IMPORT(IMM, ImmGetOpenStatus), IMPORT(IMM, ImmSetOpenStatus), IMPORT(IMM, ImmNotifyIME),
    IMPORT(IMM, ImmGetDefaultIMEWnd), IMPORT(IMM, ImmGetCompositionStringA), IMPORT(IMM, ImmSetCompositionWindow),
    IMPORT(SHL, ShellExecuteA), IMPORT(SHL, SHGetSpecialFolderPathA), IMPORT(SHL, SHGetFolderPathA),
)
