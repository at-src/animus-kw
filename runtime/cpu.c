/* Runtime support for translated code: guest memory, x87 conversions, CPU queries. */
#include "cpu.h"
#include "dispatch.h"

#include <math.h>
#include <time.h>

uint8_t *g_mem;
uint32_t g_mem_size;
volatile uint8_t g_atomic_lock;

/* The calling guest thread's registers, set by the process code; NULL in programs without it. */
Cpu *(*cpu_current_hook)(void);

void mem_fault(uint32_t addr, uint32_t size, int write) {
    (void)size;
    static Cpu dummy;
    Cpu *c = cpu_current_hook ? cpu_current_hook() : NULL;
    runtime_fatal(c ? c : &dummy, write ? "write-fault" : "read-fault", addr, "outside guest memory");
}

void cpu_divide_error(Cpu *c) {
    runtime_fatal(c, "divide-error", 0, "integer divide by zero or overflow");
}

/* 80-bit extended real: 64-bit significand with an explicit integer bit, 15-bit exponent. */
double f80_to_double(const uint8_t *p) {
    uint64_t mant = 0;
    for (int i = 7; i >= 0; i--) mant = (mant << 8) | p[i];
    uint16_t se = (uint16_t)(p[8] | (p[9] << 8));
    int sign = se >> 15;
    int exp = se & 0x7fff;
    double v;
    if (exp == 0 && mant == 0) v = 0.0;
    else if (exp == 0x7fff) v = (mant << 1) ? NAN : INFINITY;
    else v = ldexp((double)mant, exp - 16383 - 63);
    return sign ? -v : v;
}

void double_to_f80(double v, uint8_t *p) {
    uint64_t mant = 0;
    int exp = 0, sign = signbit(v) ? 1 : 0;
    if (sign) v = -v;
    if (v == 0.0) {
        exp = 0; mant = 0;
    } else if (isinf(v)) {
        exp = 0x7fff; mant = 1ull << 63;
    } else if (isnan(v)) {
        exp = 0x7fff; mant = 3ull << 62;
    } else {
        int e;
        double m = frexp(v, &e);              /* v = m * 2^e, 0.5 <= m < 1 */
        mant = (uint64_t)ldexp(m, 64);        /* integer bit lands in bit 63 */
        exp = e - 1 + 16383;
    }
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(mant >> (8 * i));
    uint16_t se = (uint16_t)((sign << 15) | (exp & 0x7fff));
    p[8] = (uint8_t)se;
    p[9] = (uint8_t)(se >> 8);
}

int64_t fpu_round(const Cpu *c, double v) {
    switch ((c->fpu_cw >> 10) & 3) {
    case 0: return (int64_t)nearbyint(v);   /* round to nearest even (default mode) */
    case 1: return (int64_t)floor(v);
    case 2: return (int64_t)ceil(v);
    default: return (int64_t)trunc(v);
    }
}

/* fist/fistp/fisttp: the value rounded (or truncated) to a `bits`-bit integer. NaN, an
 * infinity or a result that does not fit stores the integer indefinite value, the most
 * negative number of that size, as the x87 does with the invalid-operation exception masked. */
uint64_t fpu_store_int(const Cpu *c, double v, int bits, int truncate) {
    double r = truncate ? trunc(v) : (double)0;
    if (!truncate) {
        switch ((c->fpu_cw >> 10) & 3) {
        case 0: r = nearbyint(v); break;
        case 1: r = floor(v); break;
        case 2: r = ceil(v); break;
        default: r = trunc(v); break;
        }
    }
    double lim = ldexp(1.0, bits - 1);
    uint64_t indefinite = (uint64_t)1 << (bits - 1);
    if (isnan(r) || r >= lim || r < -lim) return indefinite;
    return (uint64_t)(int64_t)r;
}

/* A Pentium II-class CPU with x87, TSC, CMOV and MMX; no SSE, so code takes its non-SSE paths.
 * MMX is reported because some code has no other path, video decoders among them. */
void cpu_cpuid(Cpu *c) {
    switch (c->eax) {
    case 0:
        c->eax = 1;
        c->ebx = 0x756e6547u; c->edx = 0x49656e69u; c->ecx = 0x6c65746eu;  /* "GenuineIntel" */
        break;
    case 1:
        c->eax = 0x00000633u;  /* family 6 */
        c->ebx = 0; c->ecx = 0;
        c->edx = (1u << 0) | (1u << 4) | (1u << 8) | (1u << 15) | (1u << 23);  /* FPU, TSC, CX8, CMOV, MMX */
        break;
    default:
        c->eax = c->ebx = c->ecx = c->edx = 0;
    }
}

uint64_t cpu_rdtsc(Cpu *c) {
    (void)c;
    struct timespec ts;
    timespec_get(&ts, TIME_UTC);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}
