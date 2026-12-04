/* Raw deflate decoder (RFC 1951): stored, fixed and dynamic Huffman blocks. It decodes a
 * whole stream into a growing buffer; callers that hand out output in pieces keep the
 * buffer and serve from it. */
#include <stdlib.h>
#include <string.h>

#include "override.h"

#define MAXBITS 15
#define MAXLCODES 286
#define MAXDCODES 30

typedef struct {
    const uint8_t *src;
    size_t len, pos;
    uint32_t bitbuf;
    int bitcnt;
    uint8_t *out;
    size_t outlen, outcap;
    int error;
} Inflater;

typedef struct {
    short count[MAXBITS + 1];
    short symbol[MAXLCODES];
} Huffman;

static int bits(Inflater *s, int need) {
    uint32_t val = s->bitbuf;
    while (s->bitcnt < need) {
        if (s->pos >= s->len) { s->error = -1; return 0; }
        val |= (uint32_t)s->src[s->pos++] << s->bitcnt;
        s->bitcnt += 8;
    }
    s->bitbuf = val >> need;
    s->bitcnt -= need;
    return (int)(val & ((1u << need) - 1));
}

static int emit(Inflater *s, uint8_t b) {
    if (s->outlen == s->outcap) {
        size_t cap = s->outcap ? s->outcap * 2 : 65536;
        uint8_t *p = realloc(s->out, cap);
        if (!p) { s->error = -3; return -1; }
        s->out = p, s->outcap = cap;
    }
    s->out[s->outlen++] = b;
    return 0;
}

static int build(Huffman *h, const short *length, int n) {
    short offs[MAXBITS + 1];
    memset(h->count, 0, sizeof h->count);
    for (int i = 0; i < n; i++) h->count[length[i]]++;
    if (h->count[0] == n) return 0;
    int left = 1;
    for (int len = 1; len <= MAXBITS; len++) {
        left <<= 1;
        left -= h->count[len];
        if (left < 0) return -1;        /* over-subscribed */
    }
    offs[1] = 0;
    for (int len = 1; len < MAXBITS; len++) offs[len + 1] = (short)(offs[len] + h->count[len]);
    for (int i = 0; i < n; i++)
        if (length[i]) h->symbol[offs[length[i]]++] = (short)i;
    return left;
}

static int decode(Inflater *s, const Huffman *h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= MAXBITS; len++) {
        code |= bits(s, 1);
        if (s->error) return -1;
        int count = h->count[len];
        if (code - count < first) return h->symbol[index + (code - first)];
        index += count;
        first += count;
        first <<= 1;
        code <<= 1;
    }
    s->error = -2;
    return -1;
}

static const short LBASE[29] = {3, 4, 5, 6, 7, 8, 9, 10, 11, 13, 15, 17, 19, 23, 27, 31,
                                35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const short LEXT[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2,
                               3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const short DBASE[30] = {1, 2, 3, 4, 5, 7, 9, 13, 17, 25, 33, 49, 65, 97, 129, 193, 257, 385,
                                513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
static const short DEXT[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6, 6, 7, 7,
                               8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static int codes(Inflater *s, const Huffman *lencode, const Huffman *distcode) {
    for (;;) {
        int sym = decode(s, lencode);
        if (s->error) return s->error;
        if (sym < 256) {
            if (emit(s, (uint8_t)sym)) return s->error;
        } else if (sym == 256) {
            return 0;
        } else {
            sym -= 257;
            if (sym >= 29) return -4;
            int len = LBASE[sym] + bits(s, LEXT[sym]);
            int dsym = decode(s, distcode);
            if (s->error) return s->error;
            if (dsym >= 30) return -4;
            size_t dist = (size_t)DBASE[dsym] + (size_t)bits(s, DEXT[dsym]);
            if (s->error) return s->error;
            if (dist > s->outlen) return -5;
            while (len--)
                if (emit(s, s->out[s->outlen - dist])) return s->error;
        }
    }
}

static int stored(Inflater *s) {
    s->bitbuf = 0, s->bitcnt = 0;
    if (s->pos + 4 > s->len) return -1;
    unsigned len = s->src[s->pos] | (s->src[s->pos + 1] << 8);
    unsigned nlen = s->src[s->pos + 2] | (s->src[s->pos + 3] << 8);
    s->pos += 4;
    if (len != (~nlen & 0xffffu)) return -6;
    if (s->pos + len > s->len) return -1;
    while (len--)
        if (emit(s, s->src[s->pos++])) return s->error;
    return 0;
}

static int fixed(Inflater *s) {
    /* Built per block: cheap, and safe when several threads decode at once. */
    Huffman lencode, distcode;
    {
        short lengths[288];
        int i = 0;
        for (; i < 144; i++) lengths[i] = 8;
        for (; i < 256; i++) lengths[i] = 9;
        for (; i < 280; i++) lengths[i] = 7;
        for (; i < 288; i++) lengths[i] = 8;
        build(&lencode, lengths, 288);
        for (i = 0; i < 30; i++) lengths[i] = 5;
        build(&distcode, lengths, 30);
    }
    return codes(s, &lencode, &distcode);
}

static int dynamic(Inflater *s) {
    static const short order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
    short lengths[MAXLCODES + MAXDCODES];
    Huffman lencode, distcode;
    int nlen = bits(s, 5) + 257, ndist = bits(s, 5) + 1, ncode = bits(s, 4) + 4;
    if (s->error) return s->error;
    if (nlen > MAXLCODES || ndist > MAXDCODES) return -7;
    int i = 0;
    for (; i < ncode; i++) lengths[order[i]] = (short)bits(s, 3);
    for (; i < 19; i++) lengths[order[i]] = 0;
    if (s->error) return s->error;
    if (build(&lencode, lengths, 19) != 0) return -8;
    for (i = 0; i < nlen + ndist;) {
        int sym = decode(s, &lencode);
        if (s->error) return s->error;
        if (sym < 16) {
            lengths[i++] = (short)sym;
            continue;
        }
        int len = 0, rep;
        if (sym == 16) {
            if (i == 0) return -9;
            len = lengths[i - 1];
            rep = 3 + bits(s, 2);
        } else if (sym == 17) {
            rep = 3 + bits(s, 3);
        } else {
            rep = 11 + bits(s, 7);
        }
        if (s->error) return s->error;
        if (i + rep > nlen + ndist) return -10;
        while (rep--) lengths[i++] = (short)len;
    }
    if (lengths[256] == 0) return -11;
    int err = build(&lencode, lengths, nlen);
    if (err < 0 || (err > 0 && nlen - lencode.count[0] != 1)) return -12;
    err = build(&distcode, lengths + nlen, ndist);
    if (err < 0 || (err > 0 && ndist - distcode.count[0] != 1)) return -13;
    return codes(s, &lencode, &distcode);
}

int inflate_raw(const uint8_t *src, size_t srclen, uint8_t **out, size_t *outlen, size_t *used) {
    Inflater s = {0};
    s.src = src, s.len = srclen;
    int last, err = 0;
    do {
        last = bits(&s, 1);
        int type = bits(&s, 2);
        if (s.error) { err = s.error; break; }
        err = type == 0 ? stored(&s) : type == 1 ? fixed(&s) : type == 2 ? dynamic(&s) : -14;
        if (!err && s.error) err = s.error;
    } while (!last && !err);
    if (err) {
        free(s.out);
        return err;
    }
    *out = s.out;
    *outlen = s.outlen;
    *used = s.pos;
    return 0;
}
