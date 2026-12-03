/* Stand-ins for exports of a DLL the game ships but that cannot run here (a setup or
 * licence dialog, for instance). The profile lists each export with its DLL, calling
 * convention, argument count and the value it returns; LoadLibrary gives the DLL a handle
 * and GetProcAddress hands out a host function that returns that value.
 *
 * File format, one export per line:  dll|export|cdecl or stdcall|arguments|value
 */
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "win32.h"

#define MAX_STAND_INS 16

typedef struct StandIn {
    char dll[64];
    char name[64];
    int cdecl_conv;
    int nargs;
    uint32_t value;
    uint32_t thunk;
} StandIn;

static StandIn g_si[MAX_STAND_INS];
static int g_si_count;

static void lower_dll(char *out, size_t n, const char *name) {
    const char *slash = strrchr(name, '\\');
    const char *fwd = strrchr(name, '/');
    if (fwd && (!slash || fwd > slash)) slash = fwd;
    snprintf(out, n, "%s", slash ? slash + 1 : name);
    for (char *p = out; *p; p++) *p = (char)tolower((unsigned char)*p);
    if (!strchr(out, '.')) strncat(out, ".dll", n - strlen(out) - 1);
}

int standin_load(const char *file) {
    FILE *f = fopen(file, "r");
    if (!f) return -1;
    char line[512];
    while (fgets(line, sizeof line, f) && g_si_count < MAX_STAND_INS) {
        char dll[64], name[64], conv[16];
        int nargs;
        long long value;
        if (sscanf(line, "%63[^|]|%63[^|]|%15[^|]|%d|%lld", dll, name, conv, &nargs, &value) != 5) continue;
        StandIn *s = &g_si[g_si_count++];
        memset(s, 0, sizeof *s);
        lower_dll(s->dll, sizeof s->dll, dll);
        snprintf(s->name, sizeof s->name, "%s", name);
        s->cdecl_conv = strcmp(conv, "stdcall") != 0;
        s->nargs = nargs;
        s->value = (uint32_t)value;
    }
    fclose(f);
    return 0;
}

static void standin_run(Cpu *c, int i) {
    const StandIn *s = &g_si[i];
    log_event("stand-in", "{\"dll\":\"%s\",\"export\":\"%s\",\"value\":%u}", jesc(s->dll), jesc(s->name), s->value);
    c->eax = s->value;
    c->esp += 4u + (s->cdecl_conv ? 0u : 4u * (uint32_t)s->nargs);
}

#define SI(n) static void si_##n(Cpu *c) { standin_run(c, n); }
SI(0) SI(1) SI(2) SI(3) SI(4) SI(5) SI(6) SI(7) SI(8) SI(9) SI(10) SI(11) SI(12) SI(13) SI(14) SI(15)
static const HostFn g_si_fn[MAX_STAND_INS] = {si_0, si_1, si_2, si_3, si_4, si_5, si_6, si_7,
                                              si_8, si_9, si_10, si_11, si_12, si_13, si_14, si_15};

#define STAND_IN_BASE 0x7e000000u

/* The handle of a DLL that has stand-ins, or 0. */
uint32_t standin_handle(const char *name) {
    char want[64];
    lower_dll(want, sizeof want, name);
    for (int i = 0; i < g_si_count; i++)
        if (strcmp(g_si[i].dll, want) == 0) return STAND_IN_BASE + 0x10000u * (uint32_t)i;
    return 0;
}

int standin_is_handle(uint32_t h) {
    return h >= STAND_IN_BASE && h < STAND_IN_BASE + 0x10000u * MAX_STAND_INS && !(h & 0xffffu) &&
           (int)((h - STAND_IN_BASE) >> 16) < g_si_count;
}

/* GetProcAddress on a stand-in DLL: the export's host function, or 0. */
uint32_t standin_proc(uint32_t h, const char *name) {
    if (!standin_is_handle(h) || !name) return 0;
    const char *dll = g_si[(h - STAND_IN_BASE) >> 16].dll;
    for (int i = 0; i < g_si_count; i++)
        if (strcmp(g_si[i].dll, dll) == 0 && strcmp(g_si[i].name, name) == 0) {
            if (!g_si[i].thunk) {
                char *full = malloc(140);
                snprintf(full, 140, "%s!%s", g_si[i].dll, g_si[i].name);
                g_si[i].thunk = thunk_register(g_si_fn[i], full);
            }
            return g_si[i].thunk;
        }
    return 0;
}
