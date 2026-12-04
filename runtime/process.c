/* Threads, the TIB, host-to-guest calls, handles, paths, logging and process exit. */
#include "win32.h"

#include <ctype.h>
#include <setjmp.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <direct.h>
#define mkdir_one(p) _mkdir(p)
#else
#include <dirent.h>
#define mkdir_one(p) mkdir((p), 0755)
#endif

_Thread_local GuestThread *t_self;
uint32_t g_exit_code;
int g_log_imports;
char g_game_root[1024] = ".";
char g_save_root[1024] = "save";
char g_guest_root[260] = "C:\\Game";
char g_exe_guest_path[260];   /* the executable's guest path, e.g. C:\Game\bin\game.exe */
char g_current_dir[260];      /* the guest's current directory; empty means g_guest_root */

static uint32_t g_next_thread_id = 0x100;
static uint32_t g_stack_top = GUEST_STACKS_HI;
static volatile uint8_t g_proc_lock;
static void lock(void) { while (__atomic_test_and_set(&g_proc_lock, __ATOMIC_ACQUIRE)) { } }
static void unlock(void) { __atomic_clear(&g_proc_lock, __ATOMIC_RELEASE); }

/* ------------------------------------------------------------------ logging */

static FILE *g_log_file;

void log_event(const char *kind, const char *fmt, ...) {
    FILE *f = g_log_file ? g_log_file : stderr;
    if (!g_log_file && !g_log_imports && strcmp(kind, "fatal") != 0) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(f, "{\"event\":\"%s\",\"data\":", kind);
    vfprintf(f, fmt, ap);
    fprintf(f, "}\n");
    fflush(f);
    va_end(ap);
}

const char *jesc(const char *s) {
    static _Thread_local char bufs[8][1100];
    static _Thread_local int next;
    char *out = bufs[next++ & 7];
    size_t j = 0;
    for (; s && *s && j + 7 < sizeof bufs[0]; s++) {
        unsigned char ch = (unsigned char)*s;
        if (ch == '"' || ch == '\\') { out[j++] = '\\'; out[j++] = (char)ch; }
        else if (ch < 0x20) j += (size_t)snprintf(out + j, 7, "\\u%04x", ch);
        else out[j++] = (char)ch;
    }
    out[j] = 0;
    return out;
}

void log_open(const char *path) {
    g_log_file = fopen(path, "w");
}

void log_import_first_call(const char *dll, const char *name) {
    log_event("import-call", "{\"dll\":\"%s\",\"name\":\"%s\"}", jesc(dll), jesc(name));
}

/* ------------------------------------------------------------------ threads and the TIB
 *
 * The TIB (fs:[0]) holds the exception chain head, the stack limits, a self pointer at
 * fs:[0x18], the thread id at fs:[0x24] and TLS slots at fs:[0xe10].
 */

#define TLS_SLOTS 64
static uint8_t g_tls_used[TLS_SLOTS];

static Cpu *cpu_current(void) { return t_self ? &t_self->cpu : NULL; }
extern Cpu *(*cpu_current_hook)(void);

GuestThread *thread_create_record(uint32_t stack_size) {
    cpu_current_hook = cpu_current;   /* faults report the faulting thread's registers */
    GuestThread *t = calloc(1, sizeof *t);
    stack_size = (stack_size + 0xffffu) & ~0xffffu;
    if (stack_size < 0x100000u) stack_size = 0x100000u;
    lock();
    t->id = g_next_thread_id += 4;
    t->stack_hi = g_stack_top;
    t->stack_lo = g_stack_top - stack_size;
    g_stack_top = t->stack_lo - 0x10000u;   /* guard gap */
    unlock();
    t->tib = misc_alloc(0x1000);
    W32(t->tib + 0x00, 0xffffffffu);        /* no exception handler */
    W32(t->tib + 0x04, t->stack_hi);
    W32(t->tib + 0x08, t->stack_lo);
    W32(t->tib + 0x18, t->tib);
    W32(t->tib + 0x20, 1);                   /* process id */
    W32(t->tib + 0x24, t->id);
    t->cpu.esp = t->stack_hi - 16;
    t->cpu.fs_base = t->tib;
    t->cpu.fpu_cw = 0x027f;                  /* Windows default: double precision, round to nearest */
    t->cpu.thread = t;
    return t;
}

uint32_t thread_tls_alloc(void) {
    lock();
    for (uint32_t i = 0; i < TLS_SLOTS; i++)
        if (!g_tls_used[i]) { g_tls_used[i] = 1; unlock(); return i; }
    unlock();
    return 0xffffffffu;
}


int thread_tls_free(uint32_t slot) {
    if (slot >= TLS_SLOTS) return 0;
    lock();
    g_tls_used[slot] = 0;
    unlock();
    return 1;
}

uint32_t thread_tls_get(uint32_t slot) {
    return slot < TLS_SLOTS && t_self ? R32(t_self->tib + 0xe10 + 4 * slot) : 0;
}

void thread_tls_set(uint32_t slot, uint32_t value) {
    if (slot < TLS_SLOTS && t_self) W32(t_self->tib + 0xe10 + 4 * slot, value);
}

/* ------------------------------------------------------------------ host to guest calls
 *
 * Arguments are pushed right to left, then a return address that no guest code uses. The
 * callee returns to the host when its `ret` pops that address; stdcall callees also pop the
 * arguments, cdecl callers expect the host to restore ESP, which it does either way.
 */

#define HOST_RETURN 0xfffffff0u

uint32_t guest_call(Cpu *c, uint32_t fn, int nargs, const uint32_t *args) {
    uint32_t saved_esp = c->esp;
    for (int i = nargs - 1; i >= 0; i--) PUSH32(c, args[i]);
    PUSH32(c, HOST_RETURN);
    call_indirect(c, fn);
    c->esp = saved_esp;
    return c->eax;
}

/* ------------------------------------------------------------------ handles */

#define MAX_HANDLES 4096
static WinHandle g_handles[MAX_HANDLES];

uint32_t handle_new(int kind, void *obj) {
    lock();
    for (uint32_t i = 16; i < MAX_HANDLES; i++)
        if (g_handles[i].kind == HK_FREE) {
            g_handles[i].kind = kind;
            g_handles[i].obj = obj;
            g_handles[i].path[0] = 0;
            unlock();
            return i * 4;
        }
    unlock();
    return 0;
}

WinHandle *handle_get(uint32_t h, int kind) {
    uint32_t i = h / 4;
    if (h & 3 || i >= MAX_HANDLES || g_handles[i].kind == HK_FREE) return NULL;
    if (kind != HK_FREE && g_handles[i].kind != kind) return NULL;
    return &g_handles[i];
}

int handle_close(uint32_t h) {
    WinHandle *w = handle_get(h, HK_FREE);
    if (!w) return 0;
    w->kind = HK_FREE;
    w->obj = NULL;
    return 1;
}

/* ------------------------------------------------------------------ paths */

static int exists(const char *p) {
    struct stat st;
    return stat(p, &st) == 0;
}

/* Finds `name` in directory `dir` ignoring case; writes the real name into `out`. */
static int find_ci(const char *dir, const char *name, char *out, size_t n) {
#ifdef _WIN32
    (void)dir;
    snprintf(out, n, "%s", name);   /* the host file system already ignores case */
    return 1;
#else
    DIR *d = opendir(dir);
    if (!d) return 0;
    struct dirent *e;
    while ((e = readdir(d))) {
        const char *a = e->d_name, *b = name;
        while (*a && *b && tolower((unsigned char)*a) == tolower((unsigned char)*b)) a++, b++;
        if (!*a && !*b) { snprintf(out, n, "%s", e->d_name); closedir(d); return 1; }
    }
    closedir(d);
    return 0;
#endif
}

/* Turns a guest path into one relative to the game root: strips the guest install root, a
 * drive letter and leading separators, and uses '/' as the separator. */
static void guest_relative(const char *guest, char *rel, size_t n) {
    size_t rootlen = strlen(g_guest_root);
    char full[1024];
    if (guest[0] && guest[1] != ':' && guest[0] != '\\' && guest[0] != '/') {
        /* A relative path is relative to the current directory. */
        snprintf(full, sizeof full, "%s\\%s", g_current_dir[0] ? g_current_dir : g_guest_root, guest);
        guest = full;
    }
    const char *p = guest;
    if (rootlen && strncasecmp_portable(p, g_guest_root, rootlen) == 0) p += rootlen;
    else if (isalpha((unsigned char)p[0]) && p[1] == ':') p += 2;
    while (*p == '\\' || *p == '/') p++;
    size_t i = 0;
    for (; *p && i + 1 < n; p++) rel[i++] = *p == '\\' ? '/' : *p;
    rel[i] = 0;
}

int strncasecmp_portable(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int x = tolower((unsigned char)a[i]), y = tolower((unsigned char)b[i]);
        if (x != y) return x - y;
        if (!x) return 0;
    }
    return 0;
}

static void resolve_under(const char *root, const char *rel, char *out, size_t n) {
    char cur[1024];
    snprintf(cur, sizeof cur, "%s", root);
    const size_t rootlen = strlen(cur);
    const char *p = rel;
    while (*p) {
        const char *slash = strchr(p, '/');
        size_t len = slash ? (size_t)(slash - p) : strlen(p);
        char part[260], real[260];
        if (len >= sizeof part) len = sizeof part - 1;
        memcpy(part, p, len);
        part[len] = 0;
        if (strcmp(part, "..") == 0) {
            /* Up one folder, but never above the root: a guest path stays inside it. */
            char *last = strrchr(cur, '/');
            if (strlen(cur) > rootlen && last && (size_t)(last - cur) >= rootlen) *last = 0;
        } else if (len && strcmp(part, ".") != 0) {
            if (!find_ci(cur, part, real, sizeof real)) snprintf(real, sizeof real, "%s", part);
            size_t l = strlen(cur);
            snprintf(cur + l, sizeof cur - l, "/%s", real);
        }
        p += len;
        if (*p == '/') p++;
    }
    snprintf(out, n, "%s", cur);
}

static void make_parents(const char *path) {
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/' || *p == '\\') {
            char save = *p;
            *p = 0;
            mkdir_one(tmp);
            *p = save;
        }
}

/* The disc drive: a host folder that guest paths on g_cd_drive read from. Empty when the
 * game has no disc; the drive is then mapped like any other. */
char g_cd_root[1024];
extern char g_cd_drive;

int path_map(const char *guest, char *host, size_t n, int for_write) {
    char rel[1024];
    guest_relative(guest, rel, sizeof rel);
    if (g_cd_root[0] && toupper((unsigned char)guest[0]) == toupper((unsigned char)g_cd_drive) && guest[1] == ':') {
        if (for_write) {                              /* a disc is read-only: no host path */
            if (n) host[0] = 0;
            return 0;
        }
        resolve_under(g_cd_root, rel, host, n);
        return exists(host);
    }
    char saved[1024];
    resolve_under(g_save_root, rel, saved, sizeof saved);
    if (for_write) {
        make_parents(saved);
        snprintf(host, n, "%s", saved);
        return 1;
    }
    if (exists(saved)) {
        snprintf(host, n, "%s", saved);
        return 1;
    }
    resolve_under(g_game_root, rel, host, n);
    return exists(host);
}

/* ------------------------------------------------------------------ process exit */

jmp_buf *g_exit_jump;

void process_exit(uint32_t code) {
    g_exit_code = code;
    log_event("exit", "{\"code\":%u}", code);
    if (g_exit_jump) longjmp(*g_exit_jump, 1);
    exit((int)code);
}
