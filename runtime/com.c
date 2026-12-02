/* Host COM objects: vtables of thunks and a table of host records. */
#include "com.h"

#include <ctype.h>

#define MAX_COM 16384
static void *g_com_host[MAX_COM];
static uint32_t g_com_count = 1;
static volatile uint8_t g_com_lock;

static void lock(void) { while (__atomic_test_and_set(&g_com_lock, __ATOMIC_ACQUIRE)) { } }
static void unlock(void) { __atomic_clear(&g_com_lock, __ATOMIC_RELEASE); }

extern uint32_t g_current_thunk;

void com_method_missing(Cpu *c) {
    const char *name = thunk_name(g_current_thunk);
    runtime_fatal(c, "unimplemented-method", g_current_thunk, name ? name : "?");
}

uint32_t com_vtable(const char *iface, const ComMethod *methods, int count) {
    uint32_t vt = misc_alloc(4u * (uint32_t)count);
    for (int i = 0; i < count; i++) {
        char *full = malloc(128);
        snprintf(full, 128, "%s::%s", iface, methods[i].name ? methods[i].name : "?");
        W32(vt + 4u * (uint32_t)i, thunk_register(methods[i].fn ? methods[i].fn : com_method_missing, full));
    }
    return vt;
}

uint32_t com_object(uint32_t vtable, void *host) {
    lock();
    uint32_t idx = 0;
    for (uint32_t i = 1; i < MAX_COM; i++) {
        uint32_t k = (g_com_count + i) % MAX_COM;
        if (k && !g_com_host[k]) { idx = k; break; }
    }
    if (idx) { g_com_host[idx] = host; g_com_count = idx; }
    unlock();
    if (!idx) return 0;
    uint32_t obj = heap_alloc(16, 1);
    W32(obj, vtable);
    W32(obj + 4, idx);
    W32(obj + 8, 0xc0e0c0e0u);
    return obj;
}

void *com_host(uint32_t obj) {
    if (!obj || !heap_owns(obj) || R32(obj + 8) != 0xc0e0c0e0u) return NULL;
    uint32_t idx = R32(obj + 4);
    return idx < MAX_COM ? g_com_host[idx] : NULL;
}

void com_object_free(uint32_t obj) {
    if (!com_host(obj)) return;
    uint32_t idx = R32(obj + 4);
    lock();
    g_com_host[idx] = NULL;
    unlock();
    W32(obj + 8, 0);
    heap_free(obj);
}

static int hexval(int ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    ch = tolower(ch);
    return ch >= 'a' && ch <= 'f' ? ch - 'a' + 10 : 0;
}

void guid_parse(const char *t, uint8_t out[16]) {
    uint8_t raw[16];
    int n = 0;
    for (const char *p = t; *p && n < 32; p++) {
        if (*p == '-' || *p == '{' || *p == '}') continue;
        if (n % 2 == 0) raw[n / 2] = (uint8_t)(hexval(*p) << 4); else raw[n / 2] |= (uint8_t)hexval(*p);
        n++;
    }
    /* Data1, Data2 and Data3 are little-endian in memory; Data4 is a byte array. */
    out[0] = raw[3]; out[1] = raw[2]; out[2] = raw[1]; out[3] = raw[0];
    out[4] = raw[5]; out[5] = raw[4];
    out[6] = raw[7]; out[7] = raw[6];
    memcpy(out + 8, raw + 8, 8);
}

int guid_eq(uint32_t guest_guid, const char *text) {
    if (!guest_guid) return 0;
    uint8_t g[16];
    guid_parse(text, g);
    return memcmp(HP(guest_guid), g, 16) == 0;
}
