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

void runtime_fatal(Cpu *c, const char *kind, uint32_t addr, const char *detail) {
    fprintf(stderr, "{\"event\":\"fatal\",\"kind\":\"%s\",\"addr\":%u,\"detail\":\"%s\","
            "\"eax\":%u,\"ecx\":%u,\"edx\":%u,\"ebx\":%u,\"esp\":%u,\"ebp\":%u,\"esi\":%u,\"edi\":%u}\n",
            kind, addr, json_safe(detail), c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi);
    g_fatal_kind = kind;
    g_fatal_addr = addr;
    if (g_fatal_recovery) longjmp(*g_fatal_recovery, 1);
    exit(3);
}

void call_indirect(Cpu *c, uint32_t target) {
    if (is_thunk(target)) {
        g_current_thunk = target;
        g_thunk_fns[(target - THUNK_BASE) / 4u](c);
        return;
    }
    GuestFn fn = dispatch_lookup(target);
    if (!fn) {
        char caller[16];
        snprintf(caller, sizeof caller, "%u", R32(c->esp));
        runtime_fatal(c, "dispatch-miss", target, caller);
        return;
    }
    fn(c);
}

void jump_indirect(Cpu *c, uint32_t target, uint32_t from) {
    if (is_thunk(target)) {
        g_current_thunk = target;
        g_thunk_fns[(target - THUNK_BASE) / 4u](c);
        return;
    }
    GuestFn fn = dispatch_lookup(target);
    if (!fn) {
        char caller[16];
        snprintf(caller, sizeof caller, "%u", from);
        runtime_fatal(c, "dispatch-miss", target, caller);
        return;
    }
    fn(c);
}

void guest_trap(Cpu *c, uint32_t addr, const char *what) {
    runtime_fatal(c, "trap", addr, what);
}
