/* Guest CPU state, guest memory access and flag arithmetic used by translated code.
 *
 * Every translated guest function is `void g_XXXXXXXX(Cpu *c)`. The guest stack is in guest
 * memory and a guest `call` pushes the real return address, so code that reads its own
 * arguments or return address through ESP sees what it expects.
 */
#ifndef ANIMUS_CPU_H
#define ANIMUS_CPU_H

#include <stdint.h>
#include <string.h>

#include "mmx.h"

typedef struct Cpu {
    uint32_t eax, ecx, edx, ebx, esp, ebp, esi, edi;
    /* Each flag is one byte holding 0 or 1. PF is computed from the low byte of the last result. */
    uint8_t cf, zf, sf, of, af, df;
    uint8_t pf_src;
    uint8_t id_flag;           /* EFLAGS.ID, toggled by code that probes for CPUID */
    /* x87: values are host doubles; st[] is indexed through top. */
    double st[8];
    uint32_t top;
    uint16_t fpu_cw, fpu_sw, fpu_tw;
    uint32_t fs_base;          /* guest address of the thread information block */
    void *thread;              /* host thread record */
    uint64_t mm[8];            /* MMX registers (runtime/mmx.h) */
} Cpu;

/* ------------------------------------------------------------------ guest memory */

extern uint8_t *g_mem;          /* host address of guest address 0 */
extern uint32_t g_mem_size;     /* bytes of guest address space backed by g_mem */

#ifdef ANIMUS_CHECKED
void mem_fault(uint32_t addr, uint32_t size, int write);
#define MEMCHK(a, n, w) do { if ((uint64_t)(a) + (n) > g_mem_size) mem_fault((a), (n), (w)); } while (0)
#else
#define MEMCHK(a, n, w) do { } while (0)
#endif

static inline uint8_t *HP(uint32_t a) { return g_mem + a; }

static inline uint8_t  R8(uint32_t a)  { MEMCHK(a, 1, 0); return g_mem[a]; }
static inline uint16_t R16(uint32_t a) { uint16_t v; MEMCHK(a, 2, 0); memcpy(&v, g_mem + a, 2); return v; }
static inline uint32_t R32(uint32_t a) { uint32_t v; MEMCHK(a, 4, 0); memcpy(&v, g_mem + a, 4); return v; }
static inline uint64_t R64(uint32_t a) { uint64_t v; MEMCHK(a, 8, 0); memcpy(&v, g_mem + a, 8); return v; }
static inline float    RF32(uint32_t a) { float v; MEMCHK(a, 4, 0); memcpy(&v, g_mem + a, 4); return v; }
static inline double   RF64(uint32_t a) { double v; MEMCHK(a, 8, 0); memcpy(&v, g_mem + a, 8); return v; }

static inline void W8(uint32_t a, uint8_t v)   { MEMCHK(a, 1, 1); g_mem[a] = v; }
static inline void W16(uint32_t a, uint16_t v) { MEMCHK(a, 2, 1); memcpy(g_mem + a, &v, 2); }
static inline void W32(uint32_t a, uint32_t v) { MEMCHK(a, 4, 1); memcpy(g_mem + a, &v, 4); }
static inline void W64(uint32_t a, uint64_t v) { MEMCHK(a, 8, 1); memcpy(g_mem + a, &v, 8); }
static inline void WF32(uint32_t a, float v)   { MEMCHK(a, 4, 1); memcpy(g_mem + a, &v, 4); }
static inline void WF64(uint32_t a, double v)  { MEMCHK(a, 8, 1); memcpy(g_mem + a, &v, 8); }

/* 80-bit extended reals, converted to and from double. */
double f80_to_double(const uint8_t *p);
void double_to_f80(double v, uint8_t *p);
static inline double RF80(uint32_t a) { MEMCHK(a, 10, 0); return f80_to_double(g_mem + a); }
static inline void WF80(uint32_t a, double v) { MEMCHK(a, 10, 1); double_to_f80(v, g_mem + a); }

/* One lock for the x86 atomic forms (lock prefix, xchg with memory) and Interlocked* imports. */
extern volatile uint8_t g_atomic_lock;
static inline void atomic_enter(void) { while (__atomic_test_and_set(&g_atomic_lock, __ATOMIC_ACQUIRE)) { } }
static inline void atomic_leave(void) { __atomic_clear(&g_atomic_lock, __ATOMIC_RELEASE); }

static inline void PUSH32(Cpu *c, uint32_t v) { c->esp -= 4; W32(c->esp, v); }
static inline uint32_t POP32(Cpu *c) { uint32_t v = R32(c->esp); c->esp += 4; return v; }
static inline void PUSH16(Cpu *c, uint16_t v) { c->esp -= 2; W16(c->esp, v); }
static inline uint16_t POP16(Cpu *c) { uint16_t v = R16(c->esp); c->esp += 2; return v; }

/* ------------------------------------------------------------------ flags */

static inline int PF(const Cpu *c) { return !__builtin_parity(c->pf_src); }

static inline void set_szp(Cpu *c, uint32_t r, int bits) {
    uint32_t sign = 1u << (bits - 1);
    uint32_t mask = bits == 32 ? 0xffffffffu : ((1u << bits) - 1);
    c->zf = (r & mask) == 0;
    c->sf = (r & sign) != 0;
    c->pf_src = (uint8_t)r;
}

/* Arithmetic for 8, 16 and 32 bits. Each returns the result and sets the flags x86 sets. */
#define ANIMUS_ARITH(N, T)                                                                        \
    static inline T add##N(Cpu *c, T a, T b) {                                                    \
        T r = (T)(a + b);                                                                         \
        c->cf = r < a;                                                                            \
        c->of = (T)((a ^ r) & (b ^ r)) >> (N - 1);                                                \
        c->af = ((a ^ b ^ r) >> 4) & 1;                                                           \
        set_szp(c, r, N); return r;                                                               \
    }                                                                                             \
    static inline T adc##N(Cpu *c, T a, T b) {                                                    \
        T carry = c->cf; T r = (T)(a + b + carry);                                                \
        c->cf = carry ? r <= a : r < a;                                                           \
        c->of = (T)((a ^ r) & (b ^ r)) >> (N - 1);                                                \
        c->af = ((a ^ b ^ r) >> 4) & 1;                                                           \
        set_szp(c, r, N); return r;                                                               \
    }                                                                                             \
    static inline T sub##N(Cpu *c, T a, T b) {                                                    \
        T r = (T)(a - b);                                                                         \
        c->cf = a < b;                                                                            \
        c->of = (T)((a ^ b) & (a ^ r)) >> (N - 1);                                                \
        c->af = ((a ^ b ^ r) >> 4) & 1;                                                           \
        set_szp(c, r, N); return r;                                                               \
    }                                                                                             \
    static inline T sbb##N(Cpu *c, T a, T b) {                                                    \
        T borrow = c->cf; T r = (T)(a - b - borrow);                                              \
        c->cf = borrow ? a <= b : a < b;                                                          \
        c->of = (T)((a ^ b) & (a ^ r)) >> (N - 1);                                                \
        c->af = ((a ^ b ^ r) >> 4) & 1;                                                           \
        set_szp(c, r, N); return r;                                                               \
    }                                                                                             \
    static inline T logic##N(Cpu *c, T r) {                                                       \
        c->cf = 0; c->of = 0; c->af = 0; set_szp(c, r, N); return r;                              \
    }                                                                                             \
    static inline T inc##N(Cpu *c, T a) {                                                         \
        T r = (T)(a + 1);                                                                         \
        c->of = r == (T)((T)1 << (N - 1)); c->af = (r & 0xf) == 0;                                \
        set_szp(c, r, N); return r;                                                               \
    }                                                                                             \
    static inline T dec##N(Cpu *c, T a) {                                                         \
        T r = (T)(a - 1);                                                                         \
        c->of = a == (T)((T)1 << (N - 1)); c->af = (a & 0xf) == 0;                                \
        set_szp(c, r, N); return r;                                                               \
    }                                                                                             \
    static inline T neg##N(Cpu *c, T a) {                                                         \
        T r = (T)(0 - a);                                                                         \
        c->cf = a != 0; c->of = a == (T)((T)1 << (N - 1)); c->af = (a & 0xf) != 0;                \
        set_szp(c, r, N); return r;                                                               \
    }                                                                                             \
    static inline T shl##N(Cpu *c, T a, uint32_t n) {                                             \
        n &= 31; if (!n) return a;                                                                \
        T r = n >= N ? 0 : (T)(a << n);                                                           \
        c->cf = n <= N ? (T)(a >> (N - n)) & 1 : 0;                                               \
        c->of = ((r >> (N - 1)) & 1) ^ c->cf; c->af = 0;                                          \
        set_szp(c, r, N); return r;                                                               \
    }                                                                                             \
    static inline T shr##N(Cpu *c, T a, uint32_t n) {                                             \
        n &= 31; if (!n) return a;                                                                \
        T r = n >= N ? 0 : (T)(a >> n);                                                           \
        c->cf = n <= N ? (T)(a >> (n - 1)) & 1 : 0;                                               \
        c->of = (a >> (N - 1)) & 1; c->af = 0;                                                    \
        set_szp(c, r, N); return r;                                                               \
    }                                                                                             \
    static inline T sar##N(Cpu *c, T a, uint32_t n) {                                             \
        n &= 31; if (!n) return a;                                                                \
        typedef int##N##_t S;                                                                     \
        uint32_t k = n >= N ? N - 1 : n;                                                          \
        T r = (T)((S)a >> k);                                                                     \
        c->cf = n >= N ? (a >> (N - 1)) & 1 : (T)((S)a >> (n - 1)) & 1;                           \
        c->of = 0; c->af = 0;                                                                     \
        set_szp(c, r, N); return r;                                                               \
    }                                                                                             \
    static inline T rol##N(Cpu *c, T a, uint32_t n) {                                             \
        n &= 31; if (!n) return a;                                                                \
        uint32_t k = n % N; T r = k ? (T)((a << k) | (a >> (N - k))) : a;                         \
        c->cf = r & 1; c->of = ((r >> (N - 1)) & 1) ^ c->cf; return r;                            \
    }                                                                                             \
    static inline T ror##N(Cpu *c, T a, uint32_t n) {                                             \
        n &= 31; if (!n) return a;                                                                \
        uint32_t k = n % N; T r = k ? (T)((a >> k) | (a << (N - k))) : a;                         \
        c->cf = (r >> (N - 1)) & 1; c->of = c->cf ^ ((r >> (N - 2)) & 1); return r;              \
    }                                                                                             \
    static inline T rcl##N(Cpu *c, T a, uint32_t n) {                                             \
        n = (n & 31) % (N + 1);                                                                   \
        for (uint32_t i = 0; i < n; i++) {                                                        \
            uint8_t out = (a >> (N - 1)) & 1; a = (T)((a << 1) | c->cf); c->cf = out;             \
        }                                                                                         \
        if (n) c->of = ((a >> (N - 1)) & 1) ^ c->cf;                                              \
        return a;                                                                                 \
    }                                                                                             \
    static inline T rcr##N(Cpu *c, T a, uint32_t n) {                                             \
        n = (n & 31) % (N + 1);                                                                   \
        if (n) c->of = ((a >> (N - 1)) & 1) ^ c->cf;                                              \
        for (uint32_t i = 0; i < n; i++) {                                                        \
            uint8_t out = a & 1; a = (T)((a >> 1) | ((T)c->cf << (N - 1))); c->cf = out;          \
        }                                                                                         \
        return a;                                                                                 \
    }

ANIMUS_ARITH(8, uint8_t)
ANIMUS_ARITH(16, uint16_t)
ANIMUS_ARITH(32, uint32_t)

static inline uint32_t shld32(Cpu *c, uint32_t d, uint32_t s, uint32_t n) {
    n &= 31; if (!n) return d;
    uint32_t r = (d << n) | (s >> (32 - n));
    c->cf = (d >> (32 - n)) & 1;
    c->of = ((r ^ d) >> 31) & 1;
    set_szp(c, r, 32); return r;
}

static inline uint32_t shrd32(Cpu *c, uint32_t d, uint32_t s, uint32_t n) {
    n &= 31; if (!n) return d;
    uint32_t r = (d >> n) | (s << (32 - n));
    c->cf = (d >> (n - 1)) & 1;
    c->of = ((r ^ d) >> 31) & 1;
    set_szp(c, r, 32); return r;
}

static inline uint16_t shld16(Cpu *c, uint16_t d, uint16_t s, uint32_t n) {
    n &= 31; if (!n) return d;
    uint32_t wide = ((uint32_t)d << 16) | s;
    uint32_t r32 = n < 32 ? wide << n : 0;
    uint16_t r = (uint16_t)(r32 >> 16);
    c->cf = n <= 16 ? (d >> (16 - n)) & 1 : 0;
    c->of = ((r ^ d) >> 15) & 1;
    set_szp(c, r, 16); return r;
}

static inline uint16_t shrd16(Cpu *c, uint16_t d, uint16_t s, uint32_t n) {
    n &= 31; if (!n) return d;
    uint32_t wide = ((uint32_t)s << 16) | d;
    uint16_t r = (uint16_t)(n < 32 ? wide >> n : 0);
    c->cf = (d >> (n - 1)) & 1;
    c->of = ((r ^ d) >> 15) & 1;
    set_szp(c, r, 16); return r;
}

/* EFLAGS as a 32-bit value (pushfd, lahf) and back (popfd, sahf). */
static inline uint32_t get_eflags(const Cpu *c) {
    return (uint32_t)c->cf | 0x2u | ((uint32_t)PF(c) << 2) | ((uint32_t)c->af << 4) |
           ((uint32_t)c->zf << 6) | ((uint32_t)c->sf << 7) | 0x200u | ((uint32_t)c->df << 10) |
           ((uint32_t)c->of << 11) | ((uint32_t)c->id_flag << 21);
}

static inline void set_eflags(Cpu *c, uint32_t f) {
    c->cf = f & 1; c->af = (f >> 4) & 1; c->zf = (f >> 6) & 1; c->sf = (f >> 7) & 1;
    c->df = (f >> 10) & 1; c->of = (f >> 11) & 1; c->id_flag = (f >> 21) & 1;
    c->pf_src = (f >> 2) & 1 ? 0 : 1;   /* a byte whose parity gives the stored PF */
}

/* ------------------------------------------------------------------ multiply and divide */

void cpu_divide_error(Cpu *c);

static inline void mul32(Cpu *c, uint32_t v) {
    uint64_t r = (uint64_t)c->eax * v;
    c->eax = (uint32_t)r; c->edx = (uint32_t)(r >> 32);
    c->cf = c->of = c->edx != 0;
}

static inline void imul1_32(Cpu *c, uint32_t v) {
    int64_t r = (int64_t)(int32_t)c->eax * (int32_t)v;
    c->eax = (uint32_t)r; c->edx = (uint32_t)((uint64_t)r >> 32);
    c->cf = c->of = r != (int64_t)(int32_t)r;
}

static inline uint32_t imul32(Cpu *c, uint32_t a, uint32_t b) {
    int64_t r = (int64_t)(int32_t)a * (int32_t)b;
    c->cf = c->of = r != (int64_t)(int32_t)r;
    return (uint32_t)r;
}

static inline uint16_t imul16(Cpu *c, uint16_t a, uint16_t b) {
    int32_t r = (int32_t)(int16_t)a * (int16_t)b;
    c->cf = c->of = r != (int32_t)(int16_t)r;
    return (uint16_t)r;
}

static inline void mul16(Cpu *c, uint16_t v) {
    uint32_t r = (uint32_t)(uint16_t)c->eax * v;
    c->eax = (c->eax & 0xffff0000u) | (r & 0xffff);
    c->edx = (c->edx & 0xffff0000u) | (r >> 16);
    c->cf = c->of = (r >> 16) != 0;
}

static inline void imul1_16(Cpu *c, uint16_t v) {
    int32_t r = (int32_t)(int16_t)c->eax * (int16_t)v;
    c->eax = (c->eax & 0xffff0000u) | ((uint32_t)r & 0xffff);
    c->edx = (c->edx & 0xffff0000u) | (((uint32_t)r >> 16) & 0xffff);
    c->cf = c->of = r != (int32_t)(int16_t)r;
}

static inline void mul8(Cpu *c, uint8_t v) {
    uint16_t r = (uint16_t)((uint8_t)c->eax * v);
    c->eax = (c->eax & 0xffff0000u) | r;
    c->cf = c->of = (r >> 8) != 0;
}

static inline void imul1_8(Cpu *c, uint8_t v) {
    int16_t r = (int16_t)((int8_t)c->eax * (int8_t)v);
    c->eax = (c->eax & 0xffff0000u) | (uint16_t)r;
    c->cf = c->of = r != (int16_t)(int8_t)r;
}

static inline void div32(Cpu *c, uint32_t v) {
    uint64_t n = ((uint64_t)c->edx << 32) | c->eax;
    if (v == 0 || n / v > 0xffffffffull) { cpu_divide_error(c); return; }
    c->eax = (uint32_t)(n / v); c->edx = (uint32_t)(n % v);
}

static inline void idiv32(Cpu *c, uint32_t v) {
    int64_t n = (int64_t)(((uint64_t)c->edx << 32) | c->eax);
    if (v == 0 || (n == INT64_MIN && (int32_t)v == -1)) { cpu_divide_error(c); return; }
    int64_t q = n / (int32_t)v;
    if (q != (int64_t)(int32_t)q) { cpu_divide_error(c); return; }
    c->eax = (uint32_t)q; c->edx = (uint32_t)(n % (int32_t)v);
}

static inline void div16(Cpu *c, uint16_t v) {
    uint32_t n = ((c->edx & 0xffff) << 16) | (c->eax & 0xffff);
    if (v == 0 || n / v > 0xffff) { cpu_divide_error(c); return; }
    c->eax = (c->eax & 0xffff0000u) | (n / v);
    c->edx = (c->edx & 0xffff0000u) | (n % v);
}

static inline void idiv16(Cpu *c, uint16_t v) {
    int64_t n = (int32_t)(((c->edx & 0xffff) << 16) | (c->eax & 0xffff));
    if (v == 0) { cpu_divide_error(c); return; }
    int64_t q = n / (int16_t)v;   /* 64-bit, so INT32_MIN / -1 is a quotient out of range, not undefined */
    if (q != (int16_t)q) { cpu_divide_error(c); return; }
    c->eax = (c->eax & 0xffff0000u) | ((uint32_t)q & 0xffff);
    c->edx = (c->edx & 0xffff0000u) | ((uint32_t)(n % (int16_t)v) & 0xffff);
}

static inline void div8(Cpu *c, uint8_t v) {
    uint16_t n = (uint16_t)c->eax;
    if (v == 0 || n / v > 0xff) { cpu_divide_error(c); return; }
    c->eax = (c->eax & 0xffff0000u) | ((uint32_t)(n % v) << 8) | (n / v);
}

static inline void idiv8(Cpu *c, uint8_t v) {
    int16_t n = (int16_t)c->eax;
    if (v == 0) { cpu_divide_error(c); return; }
    int16_t q = n / (int8_t)v;
    if (q != (int8_t)q) { cpu_divide_error(c); return; }
    c->eax = (c->eax & 0xffff0000u) | ((uint32_t)(uint8_t)(n % (int8_t)v) << 8) | (uint8_t)q;
}

/* ------------------------------------------------------------------ x87 */

#define ST(c, i) ((c)->st[((c)->top + (i)) & 7])

static inline void fpush(Cpu *c, double v) { c->top = (c->top - 1) & 7; c->st[c->top] = v; }
static inline double fpop(Cpu *c) { double v = c->st[c->top]; c->top = (c->top + 1) & 7; return v; }

/* Status word with TOP in bits 11-13. */
static inline uint16_t fpu_status(const Cpu *c) {
    return (uint16_t)((c->fpu_sw & ~0x3800u) | ((c->top & 7) << 11));
}

/* Compare a with b and set C0/C2/C3 as fcom does. */
static inline void fcom_set(Cpu *c, double a, double b) {
    c->fpu_sw &= ~0x4500u;
    if (a != a || b != b) c->fpu_sw |= 0x4500u;
    else if (a < b) c->fpu_sw |= 0x0100u;
    else if (a == b) c->fpu_sw |= 0x4000u;
}

/* Compare a with b and set ZF/PF/CF as fcomi does. */
static inline void fcomi_set(Cpu *c, double a, double b) {
    c->of = 0; c->sf = 0; c->af = 0;
    /* pf_src holds a byte whose parity gives PF: 0 gives PF=1, 1 gives PF=0. */
    if (a != a || b != b) { c->zf = 1; c->cf = 1; c->pf_src = 0; }
    else { c->zf = a == b; c->cf = a < b; c->pf_src = 1; }
}

int64_t fpu_round(const Cpu *c, double v);   /* rounds by the control word's RC bits */
uint64_t fpu_store_int(const Cpu *c, double v, int bits, int truncate);   /* fist/fisttp, indefinite when out of range */

/* ------------------------------------------------------------------ runtime entry points */

typedef void (*GuestFn)(Cpu *c);

void call_indirect(Cpu *c, uint32_t target);                 /* return address already pushed */
void jump_indirect(Cpu *c, uint32_t target, uint32_t from);  /* tail transfer to target */
void guest_trap(Cpu *c, uint32_t addr, const char *what);
void cpu_cpuid(Cpu *c);
uint64_t cpu_rdtsc(Cpu *c);

#endif
