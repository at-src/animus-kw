/* Pixel shader 1.x to WGSL, for the GPU backend. The translation follows ps_run in
 * d3d_shader.c instruction for instruction, so both draw the same pixels: registers start as
 * the interpreter's do (t# holds the texture coordinates, r# zero), instructions run in order,
 * and the result is r0. Registers are named rr# and tr# in the WGSL. It is the body of `fn ps(v: VOut) -> vec4f`; the page's executor adds
 * the texture bindings (t0..t7 with samplers s0..s7) and the uniform block, whose `psc` holds
 * the eight pixel shader constants. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "d3d_shader.h"

/* Opcodes and register files, as d3d_shader.c numbers them. */
enum {
    OP_NOP = 0, OP_MOV = 1, OP_ADD = 2, OP_SUB = 3, OP_MAD = 4, OP_MUL = 5, OP_DP3 = 8, OP_DP4 = 9, OP_MIN = 10,
    OP_MAX = 11, OP_SLT = 12, OP_SGE = 13, OP_LRP = 18, OP_FRC = 19,
    OP_TEXCOORD = 64, OP_TEXKILL = 65, OP_TEX = 66, OP_CND = 80, OP_CMP = 88, OP_PHASE = 0xfffd,
};
enum { R_TEMP = 0, R_INPUT = 1, R_CONST = 2, R_ADDR_TEX = 3 };

typedef struct Out {
    char *buf;
    size_t len, cap;
    int failed;
} Out;

static void emitf(Out *o, const char *fmt, ...) {
    char tmp[512];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) { o->failed = 1; return; }
    if (o->len + (size_t)n + 1 > o->cap) {
        size_t cap = o->cap ? o->cap * 2 : 4096;
        while (cap < o->len + (size_t)n + 1) cap *= 2;
        char *p = realloc(o->buf, cap);
        if (!p) { o->failed = 1; return; }
        o->buf = p;
        o->cap = cap;
    }
    memcpy(o->buf + o->len, tmp, (size_t)n + 1);
    o->len += (size_t)n;
}

static const char LANE[4] = { 'x', 'y', 'z', 'w' };

/* A source operand with its swizzle and modifier, as a vec4f expression. */
static void src_expr(Out *o, const Shader *sh, const ShOperand *s, char *out, size_t n) {
    char reg[96];
    int i = s->index;
    switch (s->type) {
    case R_TEMP: snprintf(reg, sizeof reg, "rr%d", i < 12 ? i : 0); break;
    case R_INPUT: snprintf(reg, sizeof reg, "%s", (i & 1) ? "v.specular" : "v.diffuse"); break;
    case R_ADDR_TEX: snprintf(reg, sizeof reg, "tr%d", i & 7); break;
    case R_CONST:
        if (s->relative || i < 0 || i >= 96) snprintf(reg, sizeof reg, "vec4f(0.0)");
        else if (sh->has_def[i])
            snprintf(reg, sizeof reg, "vec4f(%.9g, %.9g, %.9g, %.9g)", sh->defs[i][0], sh->defs[i][1], sh->defs[i][2],
                     sh->defs[i][3]);
        else if (i < 8) snprintf(reg, sizeof reg, "u.psc[%d]", i);
        else snprintf(reg, sizeof reg, "vec4f(0.0)");
        break;
    default: o->failed = 1; snprintf(reg, sizeof reg, "vec4f(0.0)"); break;
    }
    char sw[160];
    snprintf(sw, sizeof sw, "(%s).%c%c%c%c", reg, LANE[s->swizzle[0]], LANE[s->swizzle[1]], LANE[s->swizzle[2]],
             LANE[s->swizzle[3]]);
    switch (s->modifier) {
    case 0: snprintf(out, n, "%s", sw); break;
    case 1: snprintf(out, n, "(-%s)", sw); break;
    case 2: snprintf(out, n, "(%s - vec4f(0.5))", sw); break;
    case 3: snprintf(out, n, "(-(%s - vec4f(0.5)))", sw); break;
    case 4: snprintf(out, n, "(2.0 * (%s - vec4f(0.5)))", sw); break;
    case 5: snprintf(out, n, "(-2.0 * (%s - vec4f(0.5)))", sw); break;
    case 6: snprintf(out, n, "(vec4f(1.0) - %s)", sw); break;
    case 7: snprintf(out, n, "(2.0 * %s)", sw); break;
    case 8: snprintf(out, n, "(-2.0 * %s)", sw); break;
    case 11: snprintf(out, n, "vec4f((%s).w)", sw); break;
    default: snprintf(out, n, "%s", sw); break;
    }
}

/* The destination register, or NULL when the instruction writes nowhere a pixel shader reads. */
static const char *dst_name(const ShOperand *d, char *buf, size_t n) {
    if (d->type == R_TEMP) { snprintf(buf, n, "rr%d", d->index < 12 ? d->index : 0); return buf; }
    if (d->type == R_ADDR_TEX) { snprintf(buf, n, "tr%d", d->index & 7); return buf; }
    return NULL;
}

static void write_dst(Out *o, const ShOperand *d) {
    char name[16];
    if (!dst_name(d, name, sizeof name)) return;
    float scale = d->shift ? (d->shift > 0 ? (float)(1 << d->shift) : 1.0f / (float)(1 << -d->shift)) : 1.0f;
    emitf(o, "    var w_ = d_ * %.9g;\n", scale);
    if (d->saturate) emitf(o, "    w_ = clamp(w_, vec4f(0.0), vec4f(1.0));\n");
    int mask = d->mask ? d->mask : 0xf;
    for (int i = 0; i < 4; i++)
        if (mask & (1 << i)) emitf(o, "    %s.%c = w_.%c;\n", name, LANE[i], LANE[i]);
}

static int translate(Out *o, const Shader *sh) {
    emitf(o, "fn ps(v: VOut) -> vec4f {\n");
    for (int i = 0; i < 12; i++) emitf(o, "  var rr%d = vec4f(0.0);\n", i);
    for (int i = 0; i < 8; i++) emitf(o, "  var tr%d = tcoord(v, %d);\n", i, i);
    int minor14 = sh->minor >= 4;
    for (int k = 0; k < sh->count && !o->failed; k++) {
        const ShInstr *in = &sh->code[k];
        char a[256] = "vec4f(0.0)", b[256] = "vec4f(0.0)", c[256] = "vec4f(0.0)";
        if (in->nsrc > 0) src_expr(o, sh, &in->src[0], a, sizeof a);
        if (in->nsrc > 1) src_expr(o, sh, &in->src[1], b, sizeof b);
        if (in->nsrc > 2) src_expr(o, sh, &in->src[2], c, sizeof c);
        int n = in->dst.index & 7;
        emitf(o, "  {\n    let a = %s;\n    let b = %s;\n    let c = %s;\n    var d_ = vec4f(0.0);\n", a, b, c);
        switch (in->op) {
        case OP_NOP: case OP_PHASE: emitf(o, "  }\n"); continue;
        case OP_MOV: emitf(o, "    d_ = a;\n"); break;
        case OP_ADD: emitf(o, "    d_ = a + b;\n"); break;
        case OP_SUB: emitf(o, "    d_ = a - b;\n"); break;
        case OP_MUL: emitf(o, "    d_ = a * b;\n"); break;
        case OP_MAD: emitf(o, "    d_ = a * b + c;\n"); break;
        case OP_LRP: emitf(o, "    d_ = a * b + (vec4f(1.0) - a) * c;\n"); break;
        case OP_MIN: emitf(o, "    d_ = min(a, b);\n"); break;
        case OP_MAX: emitf(o, "    d_ = max(a, b);\n"); break;
        case OP_SLT: emitf(o, "    d_ = select(vec4f(0.0), vec4f(1.0), a < b);\n"); break;
        case OP_SGE: emitf(o, "    d_ = select(vec4f(0.0), vec4f(1.0), a >= b);\n"); break;
        case OP_DP3: emitf(o, "    d_ = vec4f(dot(a.xyz, b.xyz));\n"); break;
        case OP_DP4: emitf(o, "    d_ = vec4f(dot(a, b));\n"); break;
        case OP_FRC: emitf(o, "    d_ = a - floor(a);\n"); break;
        case OP_CND:
            if (minor14) emitf(o, "    d_ = select(c, b, a > vec4f(0.5));\n");
            else emitf(o, "    d_ = select(c, b, vec4<bool>(a.w > 0.5));\n");
            break;
        case OP_CMP: emitf(o, "    d_ = select(c, b, a >= vec4f(0.0));\n"); break;
        case OP_TEXCOORD:
            if (minor14 && in->nsrc) emitf(o, "    d_ = vec4f(a.xyz, 1.0);\n");
            else emitf(o, "    d_ = vec4f(clamp(tcoord(v, %d).xyz, vec3f(0.0), vec3f(1.0)), 1.0);\n", n);
            break;
        case OP_TEX:
            if (minor14 && in->nsrc) emitf(o, "    d_ = tsample(%d, a.xy);\n", n);
            else emitf(o, "    d_ = tsample(%d, tcoord(v, %d).xy);\n", n, n);
            break;
        case OP_TEXKILL:
            if (in->dst.type == R_TEMP) emitf(o, "    if (any(rr%d.xyz < vec3f(0.0))) { discard; }\n  }\n", n);
            else emitf(o, "    if (any(tcoord(v, %d).xyz < vec3f(0.0))) { discard; }\n  }\n", n);
            continue;
        default:
            o->failed = 1;
            break;
        }
        write_dst(o, &in->dst);
        emitf(o, "  }\n");
    }
    emitf(o, "  return clamp(rr0, vec4f(0.0), vec4f(1.0));\n}\n");
    return !o->failed;
}

char *ps_to_wgsl(const Shader *sh, int *failed_op) {
    if (failed_op) *failed_op = -1;
    if (!sh || !sh->pixel || sh->unsupported) {
        if (failed_op && sh) *failed_op = sh->unsupported_op;
        return NULL;
    }
    Out o = { 0 };
    if (!translate(&o, sh)) {
        if (failed_op)
            for (int k = 0; k < sh->count; k++) {
                int op = sh->code[k].op;
                if (!(op <= OP_FRC || op == OP_TEXCOORD || op == OP_TEXKILL || op == OP_TEX || op == OP_CND ||
                      op == OP_CMP || op == OP_PHASE) || op == 6 || op == 7 || (op >= 14 && op <= 17)) {
                    *failed_op = op;
                    break;
                }
            }
        free(o.buf);
        return NULL;
    }
    return o.buf;
}
