/* MMX: the eight 64-bit registers' lane arithmetic, used by translated code.
 *
 * The registers live in Cpu.mm[]. On hardware they share storage with the x87 stack; code
 * that switches between the two runs EMMS first, so keeping them apart is invisible to it.
 * Every operation takes and returns whole 64-bit values; lanes are little-endian.
 */
#ifndef ANIMUS_MMX_H
#define ANIMUS_MMX_H

#include <stdint.h>

typedef union {
    uint64_t q;
    uint32_t d[2]; int32_t sd[2];
    uint16_t w[4]; int16_t sw[4];
    uint8_t  b[8]; int8_t  sb[8];
} MmxLanes;

static inline int16_t mmx_sat16(int32_t v) { return (int16_t)(v > 32767 ? 32767 : v < -32768 ? -32768 : v); }
static inline int8_t  mmx_sat8(int32_t v)  { return (int8_t)(v > 127 ? 127 : v < -128 ? -128 : v); }
static inline uint16_t mmx_usat16(int32_t v) { return (uint16_t)(v > 65535 ? 65535 : v < 0 ? 0 : v); }
static inline uint8_t  mmx_usat8(int32_t v)  { return (uint8_t)(v > 255 ? 255 : v < 0 ? 0 : v); }

/* A lane-wise operation: NAME(a, b) applies EXPR to each lane L of x and y. */
#define MMX_LANES(NAME, LANE, COUNT, EXPR)                                         \
    static inline uint64_t NAME(uint64_t a, uint64_t b) {                          \
        MmxLanes x = {a}, y = {b}, r;                                              \
        for (int i = 0; i < COUNT; i++) r.LANE[i] = EXPR;                          \
        return r.q;                                                                \
    }

MMX_LANES(mmx_paddb, b, 8, (uint8_t)(x.b[i] + y.b[i]))
MMX_LANES(mmx_paddw, w, 4, (uint16_t)(x.w[i] + y.w[i]))
MMX_LANES(mmx_paddd, d, 2, x.d[i] + y.d[i])
MMX_LANES(mmx_psubb, b, 8, (uint8_t)(x.b[i] - y.b[i]))
MMX_LANES(mmx_psubw, w, 4, (uint16_t)(x.w[i] - y.w[i]))
MMX_LANES(mmx_psubd, d, 2, x.d[i] - y.d[i])
MMX_LANES(mmx_paddsb, sb, 8, mmx_sat8(x.sb[i] + y.sb[i]))
MMX_LANES(mmx_paddsw, sw, 4, mmx_sat16(x.sw[i] + y.sw[i]))
MMX_LANES(mmx_psubsb, sb, 8, mmx_sat8(x.sb[i] - y.sb[i]))
MMX_LANES(mmx_psubsw, sw, 4, mmx_sat16(x.sw[i] - y.sw[i]))
MMX_LANES(mmx_paddusb, b, 8, mmx_usat8(x.b[i] + y.b[i]))
MMX_LANES(mmx_paddusw, w, 4, mmx_usat16(x.w[i] + y.w[i]))
MMX_LANES(mmx_psubusb, b, 8, mmx_usat8(x.b[i] - y.b[i]))
MMX_LANES(mmx_psubusw, w, 4, mmx_usat16(x.w[i] - y.w[i]))
MMX_LANES(mmx_pmullw, w, 4, (uint16_t)((int32_t)x.sw[i] * y.sw[i]))
MMX_LANES(mmx_pmulhw, w, 4, (uint16_t)(((int32_t)x.sw[i] * y.sw[i]) >> 16))
MMX_LANES(mmx_pcmpeqb, b, 8, x.b[i] == y.b[i] ? 0xff : 0)
MMX_LANES(mmx_pcmpeqw, w, 4, x.w[i] == y.w[i] ? 0xffff : 0)
MMX_LANES(mmx_pcmpeqd, d, 2, x.d[i] == y.d[i] ? 0xffffffffu : 0)
MMX_LANES(mmx_pcmpgtb, b, 8, x.sb[i] > y.sb[i] ? 0xff : 0)
MMX_LANES(mmx_pcmpgtw, w, 4, x.sw[i] > y.sw[i] ? 0xffff : 0)
MMX_LANES(mmx_pcmpgtd, d, 2, x.sd[i] > y.sd[i] ? 0xffffffffu : 0)

static inline uint64_t mmx_paddq(uint64_t a, uint64_t b) { return a + b; }
static inline uint64_t mmx_psubq(uint64_t a, uint64_t b) { return a - b; }

static inline uint64_t mmx_pmaddwd(uint64_t a, uint64_t b) {
    MmxLanes x = {a}, y = {b}, r;
    for (int i = 0; i < 2; i++)
        r.d[i] = (uint32_t)((int32_t)x.sw[2 * i] * y.sw[2 * i] + (int32_t)x.sw[2 * i + 1] * y.sw[2 * i + 1]);
    return r.q;
}

/* Shifts take the count from a 64-bit operand or an immediate; counts past the lane width
 * clear the lane (logical) or fill it with the sign (arithmetic). */
#define MMX_SHIFT(NAME, LANE, COUNT, WIDTH, EXPR, OVER)                            \
    static inline uint64_t NAME(uint64_t a, uint64_t n) {                          \
        MmxLanes x = {a}, r;                                                       \
        for (int i = 0; i < COUNT; i++) r.LANE[i] = n >= WIDTH ? OVER : EXPR;      \
        return r.q;                                                                \
    }

MMX_SHIFT(mmx_psllw, w, 4, 16, (uint16_t)(x.w[i] << n), 0)
MMX_SHIFT(mmx_pslld, d, 2, 32, x.d[i] << n, 0)
MMX_SHIFT(mmx_psrlw, w, 4, 16, (uint16_t)(x.w[i] >> n), 0)
MMX_SHIFT(mmx_psrld, d, 2, 32, x.d[i] >> n, 0)
MMX_SHIFT(mmx_psraw, sw, 4, 16, (int16_t)(x.sw[i] >> n), (int16_t)(x.sw[i] >> 15))
MMX_SHIFT(mmx_psrad, sd, 2, 32, x.sd[i] >> n, x.sd[i] >> 31)

static inline uint64_t mmx_psllq(uint64_t a, uint64_t n) { return n >= 64 ? 0 : a << n; }
static inline uint64_t mmx_psrlq(uint64_t a, uint64_t n) { return n >= 64 ? 0 : a >> n; }

/* Packs: a's lanes become the low half of the result, b's the high half. */
static inline uint64_t mmx_packsswb(uint64_t a, uint64_t b) {
    MmxLanes x = {a}, y = {b}, r;
    for (int i = 0; i < 4; i++) { r.sb[i] = mmx_sat8(x.sw[i]); r.sb[i + 4] = mmx_sat8(y.sw[i]); }
    return r.q;
}
static inline uint64_t mmx_packuswb(uint64_t a, uint64_t b) {
    MmxLanes x = {a}, y = {b}, r;
    for (int i = 0; i < 4; i++) { r.b[i] = mmx_usat8(x.sw[i]); r.b[i + 4] = mmx_usat8(y.sw[i]); }
    return r.q;
}
static inline uint64_t mmx_packssdw(uint64_t a, uint64_t b) {
    MmxLanes x = {a}, y = {b}, r;
    for (int i = 0; i < 2; i++) { r.sw[i] = mmx_sat16(x.sd[i]); r.sw[i + 2] = mmx_sat16(y.sd[i]); }
    return r.q;
}

/* Unpacks interleave the low (or high) halves of a and b, a's lane first. */
#define MMX_UNPACK(NAME, LANE, HALF, OFF)                                          \
    static inline uint64_t NAME(uint64_t a, uint64_t b) {                          \
        MmxLanes x = {a}, y = {b}, r;                                              \
        for (int i = 0; i < HALF; i++) {                                           \
            r.LANE[2 * i] = x.LANE[i + OFF]; r.LANE[2 * i + 1] = y.LANE[i + OFF];  \
        }                                                                          \
        return r.q;                                                                \
    }

MMX_UNPACK(mmx_punpcklbw, b, 4, 0)
MMX_UNPACK(mmx_punpckhbw, b, 4, 4)
MMX_UNPACK(mmx_punpcklwd, w, 2, 0)
MMX_UNPACK(mmx_punpckhwd, w, 2, 2)
MMX_UNPACK(mmx_punpckldq, d, 1, 0)
MMX_UNPACK(mmx_punpckhdq, d, 1, 1)

#endif
