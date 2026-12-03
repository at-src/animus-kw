/* The host side of the Windows API: what every Windows-layer file shares.
 *
 * Every host implementation of an import is reached by `call [IAT]`: the guest return address
 * is at [esp] and the arguments follow it. Windows API functions are stdcall, so the host pops
 * the arguments before returning; C runtime functions are cdecl and leave them.
 */
#ifndef ANIMUS_WIN32_H
#define ANIMUS_WIN32_H

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu.h"
#include "dispatch.h"

#define ARG(i) R32(c->esp + 4 + 4 * (i))
#define RET(nargs, value) do { c->eax = (uint32_t)(value); c->esp += 4 + 4 * (nargs); return; } while (0)
#define RET_CDECL(value) do { c->eax = (uint32_t)(value); c->esp += 4; return; } while (0)

#define GSTR(a) ((const char *)HP(a))

/* ------------------------------------------------------------------ registration */

typedef struct ImportDef {
    const char *dll;      /* lower case, with .dll */
    const char *name;
    HostFn fn;
} ImportDef;

typedef struct ImportTable {
    const ImportDef *defs;
    uint32_t count;
} ImportTable;

/* Defines `void w_<name>(Cpu *c)`; the generator collects these into the registry. */
#define WINAPI_FN(name) void w_##name(Cpu *c)
#define IMPORT(dll, name) { dll, #name, w_##name }
#define TABLE(var, ...) \
    static const ImportDef var##_defs[] = { __VA_ARGS__ }; \
    const ImportTable var = { var##_defs, sizeof var##_defs / sizeof var##_defs[0] };

HostFn import_lookup(const char *dll, const char *name);
void import_register_table(const ImportTable *t);

/* ------------------------------------------------------------------ guest memory map */

#define GUEST_IMAGES_HI   0x20000000u   /* images load below this */
#define GUEST_HEAP_LO     0x20000000u
#define GUEST_HEAP_HI     0x40000000u
#define GUEST_VALLOC_LO   0x40000000u
#define GUEST_VALLOC_HI   0x58000000u
#define GUEST_STACKS_LO   0x58000000u
#define GUEST_STACKS_HI   0x5c000000u
#define GUEST_MISC_LO     0x5c000000u   /* TIBs, strings the host hands to the guest */
#define GUEST_MISC_HI     0x60000000u
#define GUEST_ARENA_SIZE  0x60000000u

int memory_init(void);

uint32_t heap_alloc(uint32_t size, int zero);
void heap_free(uint32_t a);
uint32_t heap_realloc(uint32_t a, uint32_t size, int zero);
uint32_t heap_size(uint32_t a);
int heap_owns(uint32_t a);

uint32_t valloc_reserve(uint32_t addr, uint32_t size);   /* returns 0 if it cannot */
void valloc_release(uint32_t addr);
uint32_t valloc_query(uint32_t addr, uint32_t *base, uint32_t *size);

uint32_t misc_alloc(uint32_t size);                       /* never freed */
uint32_t guest_strdup(const char *s);

/* ------------------------------------------------------------------ images */

typedef struct LoadedImage {
    char name[260];
    uint32_t base;
    uint32_t size;
    uint32_t entry;
    uint32_t imports_total;
    uint32_t imports_missing;
    int is_dll;
} LoadedImage;

/* Maps a PE file from the host path at its preferred base and binds its imports. */
int image_load(const char *host_path, LoadedImage *out);
const LoadedImage *image_main(void);
const LoadedImage *image_find(const char *name);   /* by file name, case-insensitive */
const LoadedImage *image_by_base(uint32_t base);
uint32_t image_proc_address(const LoadedImage *img, const char *name);

/* ------------------------------------------------------------------ threads */

typedef struct GuestThread {
    Cpu cpu;
    uint32_t id;
    uint32_t tib;
    uint32_t stack_lo, stack_hi;
    uint32_t last_error;
} GuestThread;

extern _Thread_local GuestThread *t_self;
GuestThread *thread_create_record(uint32_t stack_size);
uint32_t thread_tls_alloc(void);
int thread_tls_free(uint32_t slot);
uint32_t thread_tls_get(uint32_t slot);
void thread_tls_set(uint32_t slot, uint32_t value);

/* Calls a guest stdcall/cdecl function from the host and returns EAX. */
uint32_t guest_call(Cpu *c, uint32_t fn, int nargs, const uint32_t *args);

/* ------------------------------------------------------------------ handles */

enum HandleKind {
    HK_FREE, HK_FILE, HK_FIND, HK_MAPPING, HK_EVENT, HK_MUTEX, HK_SEMAPHORE, HK_THREAD, HK_STD, HK_OTHER
};

typedef struct WinHandle {
    int kind;
    void *obj;
    char path[1024];
} WinHandle;

uint32_t handle_new(int kind, void *obj);
WinHandle *handle_get(uint32_t h, int kind);
int handle_close(uint32_t h);

/* ------------------------------------------------------------------ paths */

extern char g_game_root[1024];    /* host folder with the game's files */
extern char g_save_root[1024];    /* host folder for files the game writes */
extern char g_exe_guest_path[260];/* the executable's guest path; set at start */
extern char g_current_dir[260];   /* the guest's current directory; empty means g_guest_root */
extern char g_guest_root[260];    /* where the game thinks it is installed, e.g. C:\Game */

/* Maps a guest Windows path to a host path. Writes go under g_save_root; reads look there
 * first and then in the game folder, matching names case-insensitively. Paths on the disc
 * drive read from g_cd_root when it is set, and cannot be written (returns 0, no path). */
int path_map(const char *guest, char *host, size_t n, int for_write);
int strncasecmp_portable(const char *a, const char *b, size_t n);
void log_open(const char *path);

/* ------------------------------------------------------------------ logging */

extern int g_log_imports;
void log_event(const char *kind, const char *fmt, ...);
void log_import_first_call(const char *dll, const char *name);
/* Escapes a string for a JSON value; the result is valid until 8 more calls on this thread. */
const char *jesc(const char *s);

/* ------------------------------------------------------------------ process */

void process_exit(uint32_t code);  /* ends the guest process */
extern uint32_t g_exit_code;

#endif
