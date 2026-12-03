/* Dispatch: indirect calls and jumps find their target here. */
#include "dispatch.h"

#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>

#define THUNK_BASE 0xfff00000u   /* thunk addresses: one per host function, 4 bytes apart */
#define THUNK_MAX  16384u

static HostFn g_thunk_fns[THUNK_MAX];
static const char *g_thunk_names[THUNK_MAX];
static uint32_t g_thunk_count;

uint32_t g_current_thunk;           /* the thunk the current host call came through */
jmp_buf *g_fatal_recovery;           /* set by tests and the headless host */
const char *g_fatal_kind;
uint32_t g_fatal_addr;

uint32_t thunk_register(HostFn fn, const char *name) {
    if (g_thunk_count >= THUNK_MAX) {
        fprintf(stderr, "animus: too many host functions\n");
        abort();
    }
    g_thunk_fns[g_thunk_count] = fn;
    g_thunk_names[g_thunk_count] = name;
    return THUNK_BASE + 4u * g_thunk_count++;
}

static int is_thunk(uint32_t addr) {
    return addr >= THUNK_BASE && (addr - THUNK_BASE) / 4u < g_thunk_count && (addr & 3u) == 0;
}

const char *thunk_name(uint32_t addr) {
    return is_thunk(addr) ? g_thunk_names[(addr - THUNK_BASE) / 4u] : NULL;
}

GuestFn dispatch_lookup(uint32_t addr) {
    uint32_t lo = 0, hi = g_dispatch_count;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2;
        uint32_t a = g_dispatch_table[mid].addr;
        if (a == addr) return g_dispatch_table[mid].fn;
        if (a < addr) lo = mid + 1; else hi = mid;
    }
    return NULL;
}

static const char *json_safe(const char *s) {
    static char buf[512];
    size_t j = 0;
    for (; s && *s && j + 3 < sizeof buf; s++) {
        if (*s == '"' || *s == '\\') buf[j++] = '\\';
        buf[j++] = (unsigned char)*s < 0x20 ? ' ' : *s;
    }
    buf[j] = 0;
    return buf;
}

/* Values on the guest stack that are the start of a translated function or just after a
 * call into one: likely return addresses, newest first. */
int stack_trace(Cpu *c, uint32_t *out, int max) {
    int n = 0;
    if (!g_mem || c->esp == 0 || c->esp >= g_mem_size - 4096) return 0;
    for (uint32_t a = c->esp; a < c->esp + 4096 && a + 4 <= g_mem_size && n < max; a += 4) {
        uint32_t v = R32(a);
        if (v < 0x1000 || v >= 0x20000000u) continue;
        /* a return address follows a call instruction: e8 rel32 (5 bytes) or ff /2 (2-7 bytes) */
        if (v >= 5 && (R8(v - 5) == 0xe8 || R8(v - 2) == 0xff || R8(v - 3) == 0xff || R8(v - 6) == 0xff)) out[n++] = v;
    }
    return n;
}

void runtime_fatal(Cpu *c, const char *kind, uint32_t addr, const char *detail) {
    uint32_t trace[16];
    int n = stack_trace(c, trace, 16);
    char stack[16 * 12 + 4] = "";
    size_t o = 0;
    for (int i = 0; i < n; i++) o += (size_t)snprintf(stack + o, sizeof stack - o, "%s%u", i ? "," : "", trace[i]);
    fprintf(stderr, "{\"event\":\"fatal\",\"kind\":\"%s\",\"addr\":%u,\"detail\":\"%s\","
            "\"eax\":%u,\"ecx\":%u,\"edx\":%u,\"ebx\":%u,\"esp\":%u,\"ebp\":%u,\"esi\":%u,\"edi\":%u,\"stack\":[%s]}\n",
            kind, addr, json_safe(detail), c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi, stack);
    fflush(stderr);
    g_fatal_kind = kind;
    g_fatal_addr = addr;
    if (g_fatal_recovery) longjmp(*g_fatal_recovery, 1);
    exit(3);
}

/* Nonzero while a structured-exception handler runs: a call that misses the dispatch table
 * then is the handler continuing inside the function that registered its frame. */
static _Thread_local int t_seh_active;
void seh_active_enter(void) { t_seh_active++; }
void seh_active_leave(void) { t_seh_active--; }

/* ANIMUS_TRACE_CALLS=N in the environment writes the first N host calls to stderr, one
 * line each: the host function, the guest return address and the first four arguments. */
static long g_trace_left = -1;

static void call_host(Cpu *c, uint32_t target, uint32_t ret) {
    if (g_trace_left < 0) {
        const char *e = getenv("ANIMUS_TRACE_CALLS");
        g_trace_left = e ? atol(e) : 0;
    }
    if (g_trace_left > 0) {
        g_trace_left--;
        const char *name = g_thunk_names[(target - THUNK_BASE) / 4u];
        fprintf(stderr, "call %s from 0x%08x (%08x %08x %08x %08x)\n", name ? name : "?", ret,
                R32(c->esp + 4), R32(c->esp + 8), R32(c->esp + 12), R32(c->esp + 16));
    }
    g_current_thunk = target;
    g_thunk_fns[(target - THUNK_BASE) / 4u](c);
}

void call_indirect(Cpu *c, uint32_t target) {
    if (is_thunk(target)) {
        call_host(c, target, R32(c->esp));
        return;
    }
    GuestFn fn = dispatch_lookup(target);
    if (!fn) {
        char caller[16];
        snprintf(caller, sizeof caller, "%u", R32(c->esp));
        runtime_fatal(c, t_seh_active ? "seh-continue" : "dispatch-miss", target, caller);
        return;
    }
    fn(c);
}

void jump_indirect(Cpu *c, uint32_t target, uint32_t from) {
    if (is_thunk(target)) {
        call_host(c, target, R32(c->esp));
        return;
    }
    GuestFn fn = dispatch_lookup(target);
    if (!fn) {
        char caller[16];
        snprintf(caller, sizeof caller, "%u", from);
        runtime_fatal(c, t_seh_active ? "seh-continue" : "dispatch-miss", target, caller);
        return;
    }
    fn(c);
}

void guest_trap(Cpu *c, uint32_t addr, const char *what) {
    runtime_fatal(c, "trap", addr, what);
}
