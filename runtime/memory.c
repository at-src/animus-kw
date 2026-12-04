/* The guest address space: one arena, a heap, page-granular allocations and fixed areas. */
#include "win32.h"

#ifdef _WIN32
#include <windows.h>
#endif

static uint32_t g_misc_top = GUEST_MISC_LO;

int memory_init(void) {
    if (g_mem) return 0;
#ifdef _WIN32
    g_mem = VirtualAlloc(NULL, GUEST_ARENA_SIZE, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
#else
    g_mem = calloc(1, GUEST_ARENA_SIZE);
#endif
    if (!g_mem) {
        fprintf(stderr, "animus: cannot reserve %u MB of guest memory\n", GUEST_ARENA_SIZE >> 20);
        return -1;
    }
    g_mem_size = GUEST_ARENA_SIZE;
    return 0;
}

/* ------------------------------------------------------------------ heap
 *
 * Size classes of powers of two from 16 bytes to 1 MB with free lists; larger blocks come
 * from the bump pointer and go back to a list of large blocks. Each block has a 16-byte
 * header: size, magic, class, spare.
 */

#define HEAP_MAGIC 0xA11C0DEu
#define NCLASS 17                 /* 16 << 16 = 1 MB */

static volatile uint8_t g_heap_lock;
static uint32_t g_heap_top = GUEST_HEAP_LO;
static uint32_t g_free_lists[NCLASS + 1];

static void heap_enter(void) { while (__atomic_test_and_set(&g_heap_lock, __ATOMIC_ACQUIRE)) { } }
static void heap_leave(void) { __atomic_clear(&g_heap_lock, __ATOMIC_RELEASE); }

static int size_class(uint32_t size) {
    uint32_t s = 16;
    for (int k = 0; k < NCLASS; k++, s <<= 1)
        if (size <= s) return k;
    return NCLASS;
}

uint32_t heap_alloc(uint32_t size, int zero) {
    if (size == 0) size = 1;
    int k = size_class(size);
    uint32_t cap = k < NCLASS ? (16u << k) : ((size + 0xfffu) & ~0xfffu);
    heap_enter();
    uint32_t a = 0;
    if (k < NCLASS && g_free_lists[k]) {
        a = g_free_lists[k];
        g_free_lists[k] = R32(a);
    } else if (k == NCLASS) {
        uint32_t *prev = &g_free_lists[NCLASS];
        for (uint32_t b = *prev; b; prev = (uint32_t *)HP(b), b = *prev) {
            if (R32(b - 16) >= cap) {
                *prev = R32(b);
                a = b;
                cap = R32(b - 16);
                break;
            }
        }
    }
    if (!a) {
        if (g_heap_top + 16 + cap > GUEST_HEAP_HI) {
            heap_leave();
            log_event("heap", "{\"exhausted\":%u}", size);
            return 0;
        }
        a = g_heap_top + 16;
        g_heap_top += 16 + cap;
    }
    W32(a - 16, cap);
    W32(a - 12, HEAP_MAGIC);
    W32(a - 8, (uint32_t)k);
    W32(a - 4, size);
    heap_leave();
    if (zero) memset(HP(a), 0, cap);
    return a;
}

int heap_owns(uint32_t a) {
    return a >= GUEST_HEAP_LO + 16 && a < GUEST_HEAP_HI && R32(a - 12) == HEAP_MAGIC;
}

void heap_free(uint32_t a) {
    if (!a) return;
    if (!heap_owns(a)) {
        log_event("heap", "{\"free_foreign\":%u}", a);
        return;
    }
    int k = (int)R32(a - 8);
    heap_enter();
    W32(a - 12, 0);
    W32(a, g_free_lists[k]);
    g_free_lists[k] = a;
    heap_leave();
    W32(a - 12, 0);
}

uint32_t heap_size(uint32_t a) {
    return heap_owns(a) ? R32(a - 4) : 0;
}

uint32_t heap_realloc(uint32_t a, uint32_t size, int zero) {
    if (!a) return heap_alloc(size, zero);
    uint32_t old = heap_size(a);
    if (size <= R32(a - 16)) {
        if (zero && size > old) memset(HP(a + old), 0, size - old);
        W32(a - 4, size);
        return a;
    }
    uint32_t b = heap_alloc(size, 0);
    if (!b) return 0;
    memcpy(HP(b), HP(a), old < size ? old : size);
    if (zero && size > old) memset(HP(b + old), 0, size - old);
    heap_free(a);
    return b;
}

/* ------------------------------------------------------------------ page allocations */

#define MAX_REGIONS 4096

typedef struct { uint32_t base, size; } Region;
static Region g_regions[MAX_REGIONS];
static int g_region_count;
static uint32_t g_valloc_top = GUEST_VALLOC_LO;

uint32_t valloc_reserve(uint32_t addr, uint32_t size) {
    size = (size + 0xffffu) & ~0xffffu;       /* Windows reserves in 64 KB units */
    heap_enter();
    if (addr) {
        addr &= ~0xffffu;
        for (int i = 0; i < g_region_count; i++)
            if (addr >= g_regions[i].base && addr < g_regions[i].base + g_regions[i].size) {
                heap_leave();
                return addr;   /* commit inside an existing reservation */
            }
        if (addr < GUEST_VALLOC_LO || addr + size > GUEST_VALLOC_HI) addr = 0;
    }
    if (!addr) {
        /* The lowest free range: space released earlier is used again. */
        if (g_region_count >= MAX_REGIONS) { heap_leave(); return 0; }
        uint32_t best = 0;
        for (int c = -1; c < g_region_count; c++) {
            uint32_t at = c < 0 ? GUEST_VALLOC_LO : g_regions[c].base + g_regions[c].size;
            if (at < GUEST_VALLOC_LO || (uint64_t)at + size > GUEST_VALLOC_HI || (best && at >= best)) continue;
            int clear = 1;
            for (int i = 0; i < g_region_count && clear; i++)
                if (at < g_regions[i].base + g_regions[i].size && at + size > g_regions[i].base) clear = 0;
            if (clear) best = at;
        }
        if (!best) { heap_leave(); return 0; }
        addr = best;
        if (addr + size > g_valloc_top) g_valloc_top = addr + size;
    }
    g_regions[g_region_count].base = addr;
    g_regions[g_region_count].size = size;
    g_region_count++;
    heap_leave();
    memset(HP(addr), 0, size);
    return addr;
}

void valloc_release(uint32_t addr) {
    heap_enter();
    for (int i = 0; i < g_region_count; i++)
        if (g_regions[i].base == addr) {
            g_regions[i] = g_regions[--g_region_count];
            break;
        }
    heap_leave();
}

uint32_t valloc_query(uint32_t addr, uint32_t *base, uint32_t *size) {
    for (int i = 0; i < g_region_count; i++)
        if (addr >= g_regions[i].base && addr < g_regions[i].base + g_regions[i].size) {
            *base = g_regions[i].base;
            *size = g_regions[i].size;
            return 1;
        }
    return 0;
}

/* ------------------------------------------------------------------ fixed allocations */

uint32_t misc_alloc(uint32_t size) {
    heap_enter();
    uint32_t a = (g_misc_top + 15u) & ~15u;
    if (a + size > GUEST_MISC_HI) {
        heap_leave();
        fprintf(stderr, "animus: fixed guest area exhausted\n");
        abort();
    }
    g_misc_top = a + size;
    heap_leave();
    memset(HP(a), 0, size);
    return a;
}

uint32_t guest_strdup(const char *s) {
    uint32_t n = (uint32_t)strlen(s) + 1;
    uint32_t a = misc_alloc(n);
    memcpy(HP(a), s, n);
    return a;
}
