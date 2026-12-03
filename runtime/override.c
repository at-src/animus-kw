/* Host routines that take the place of a guest function (see override.h). */
#include <stdlib.h>
#include <string.h>

#include "dispatch.h"
#include "override.h"

uint32_t override_arg(const Cpu *c, const Override *o, int i) {
    return R32(c->esp + 4u + 4u * (uint32_t)o->slot[i]);
}

/* ------------------------------------------------------------------ raw-inflate-step
 *
 * A resumable raw-deflate step, called repeatedly on one stream.
 *   arguments: input, input_offset, input_length (pointer), output, output_offset,
 *              output_length (pointer), state
 *   values:    state_flag (offset in state of a word that is 0 for a new stream),
 *              running (written there once the stream starts), done, more, error
 * input + input_offset up to *input_length is the compressed data. Up to *output_length
 * bytes go to output + output_offset. On return *input_length holds the bytes this call
 * consumed and *output_length the bytes it produced; the result is `done` at the end of
 * the stream, `more` when the output space ran out first and `error` for bad data.
 * The whole stream is decoded on the first call and handed out from a host buffer. */

#define MAX_STREAMS 32

static struct {
    uint32_t state;
    uint8_t *data;
    size_t len, served, used;
    int live;
} g_streams[MAX_STREAMS];

static void stream_drop(int i) {
    free(g_streams[i].data);
    memset(&g_streams[i], 0, sizeof g_streams[i]);
}

static uint32_t raw_inflate_step(Cpu *c, const Override *o) {
    uint32_t in = override_arg(c, o, 0), in_off = override_arg(c, o, 1), p_in = override_arg(c, o, 2);
    uint32_t out = override_arg(c, o, 3), out_off = override_arg(c, o, 4), p_out = override_arg(c, o, 5);
    uint32_t state = override_arg(c, o, 6);
    uint32_t flag = state + (uint32_t)o->value[0];
    uint32_t in_len = R32(p_in), out_len = R32(p_out);
    int fresh = R32(flag) == 0;
    int i = -1;
    for (int k = 0; k < MAX_STREAMS; k++)
        if (g_streams[k].live && g_streams[k].state == state) {
            if (fresh) stream_drop(k);
            else i = k;
            break;
        }
    if (i < 0) {
        for (int k = 0; k < MAX_STREAMS && i < 0; k++)
            if (!g_streams[k].live) i = k;
        size_t avail = in_len > in_off ? in_len - in_off : 0;
        if (i < 0 || (avail && (uint64_t)in + in_off + avail > g_mem_size)) goto fail;
        uint8_t *data = NULL;
        size_t len = 0, used = 0;
        if (inflate_raw(HP(in + in_off), avail, &data, &len, &used) != 0) goto fail;
        g_streams[i].state = state, g_streams[i].data = data, g_streams[i].len = len;
        g_streams[i].used = used, g_streams[i].served = 0, g_streams[i].live = 1;
        W32(flag, (uint32_t)o->value[1]);
    }
    size_t left = g_streams[i].len - g_streams[i].served;
    size_t n = left < out_len ? left : out_len;
    if (n) {
        MEMCHK(out + out_off, n, 1);
        memcpy(HP(out + out_off), g_streams[i].data + g_streams[i].served, n);
    }
    g_streams[i].served += n;
    W32(p_out, (uint32_t)n);
    if (g_streams[i].served == g_streams[i].len) {
        W32(p_in, (uint32_t)g_streams[i].used);
        stream_drop(i);
        return (uint32_t)o->value[2];
    }
    W32(p_in, 0);
    return (uint32_t)o->value[3];
fail:
    W32(p_in, 0);
    W32(p_out, 0);
    return (uint32_t)o->value[4];
}

/* ------------------------------------------------------------------ the routines */

static const struct {
    const char *name;
    uint32_t (*fn)(Cpu *c, const Override *o);
} g_routines[] = {
    {"raw-inflate-step", raw_inflate_step},
};

void override_call(Cpu *c, const Override *o) {
    for (size_t i = 0; i < sizeof g_routines / sizeof g_routines[0]; i++)
        if (strcmp(g_routines[i].name, o->routine) == 0) {
            c->eax = g_routines[i].fn(c, o);
            c->esp += 4u + (o->stdcall_args > 0 ? 4u * (uint32_t)o->stdcall_args : 0u);
            return;
        }
    runtime_fatal(c, "override-unknown", o->address, o->routine);
}
