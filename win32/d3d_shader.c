/* Shader model 1.x interpreter (vs.1.0/1.1 and ps.1.0-1.4 basics). */
#include "d3d_shader.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

enum {
    OP_NOP = 0, OP_MOV, OP_ADD, OP_SUB, OP_MAD, OP_MUL, OP_RCP, OP_RSQ, OP_DP3, OP_DP4, OP_MIN, OP_MAX, OP_SLT,
    OP_SGE, OP_EXP, OP_LOG, OP_LIT, OP_DST, OP_LRP, OP_FRC, OP_M4X4, OP_M4X3, OP_M3X4, OP_M3X3, OP_M3X2,
    OP_TEXCOORD = 64, OP_TEXKILL, OP_TEX, OP_TEXBEM, OP_TEXBEML, OP_TEXREG2AR, OP_TEXREG2GB, OP_TEXM3X2PAD,
    OP_TEXM3X2TEX, OP_TEXM3X3PAD, OP_TEXM3X3TEX, OP_TEXM3X3DIFF, OP_TEXM3X3SPEC, OP_TEXM3X3VSPEC, OP_EXPP, OP_LOGP,
    OP_CND, OP_DEF, OP_TEXREG2RGB, OP_TEXDP3TEX, OP_TEXM3X2DEPTH, OP_TEXDP3, OP_TEXM3X3, OP_TEXDEPTH, OP_CMP,
    OP_BEM, OP_PHASE = 0xfffd, OP_COMMENT = 0xfffe, OP_END = 0xffff,
};

enum { R_TEMP = 0, R_INPUT = 1, R_CONST = 2, R_ADDR_TEX = 3, R_RASTOUT = 4, R_ATTROUT = 5, R_TEXCRDOUT = 6 };

static int src_count(int op) {
    switch (op) {
    case OP_NOP: case OP_PHASE: return 0;
    case OP_MOV: case OP_RCP: case OP_RSQ: case OP_EXP: case OP_LOG: case OP_LIT: case OP_FRC: case OP_EXPP:
    case OP_LOGP: case OP_TEXBEM: case OP_TEXBEML: case OP_TEXREG2AR: case OP_TEXREG2GB: case OP_TEXM3X2PAD:
    case OP_TEXM3X2TEX: case OP_TEXM3X3PAD: case OP_TEXM3X3TEX: case OP_TEXM3X3DIFF: case OP_TEXM3X3VSPEC:
    case OP_TEXREG2RGB: case OP_TEXDP3TEX: case OP_TEXM3X2DEPTH: case OP_TEXDP3: case OP_TEXM3X3: return 1;
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_DP3: case OP_DP4: case OP_MIN: case OP_MAX: case OP_SLT:
    case OP_SGE: case OP_DST: case OP_M4X4: case OP_M4X3: case OP_M3X4: case OP_M3X3: case OP_M3X2:
    case OP_TEXM3X3SPEC: case OP_BEM: return 2;
    case OP_MAD: case OP_LRP: case OP_CND: case OP_CMP: return 3;
    case OP_TEXCOORD: case OP_TEX: case OP_TEXKILL: case OP_TEXDEPTH: return 0;
    }
    return -1;
}

static void parse_dst(uint32_t tok, ShOperand *o) {
    o->index = (int)(tok & 0x7ff);
    o->type = (int)(((tok >> 28) & 7) | ((tok >> 8) & 0x18));
    o->mask = (int)((tok >> 16) & 0xf);
    o->saturate = (tok >> 20) & 1;
    int shift = (int)((tok >> 24) & 0xf);
    o->shift = shift >= 8 ? shift - 16 : shift;
}

static void parse_src(uint32_t tok, ShOperand *o) {
    o->index = (int)(tok & 0x7ff);
    o->type = (int)(((tok >> 28) & 7) | ((tok >> 8) & 0x18));
    for (int i = 0; i < 4; i++) o->swizzle[i] = (int)((tok >> (16 + 2 * i)) & 3);
    o->modifier = (int)((tok >> 24) & 0xf);
    o->relative = (tok >> 13) & 1;
}

Shader *shader_parse(const uint32_t *t, int max, int pixel) {
    if (!t || max < 2) return NULL;
    uint32_t ver = t[0];
    Shader *s = calloc(1, sizeof *s);
    static uint32_t serial;
    s->serial = ++serial;
    s->pixel = pixel;
    s->major = (int)((ver >> 8) & 0xff);
    s->minor = (int)(ver & 0xff);
    int cap = 256;
    s->code = calloc((size_t)cap, sizeof(ShInstr));
    int i = 1;
    while (i < max) {
        uint32_t tok = t[i];
        int op = (int)(tok & 0xffff);
        if (op == OP_END) break;
        if (op == OP_COMMENT) { i += 1 + (int)((tok >> 16) & 0x7fff); continue; }
        i++;
        if (s->count == cap) { cap *= 2; s->code = realloc(s->code, (size_t)cap * sizeof(ShInstr)); }
        ShInstr *in = &s->code[s->count];
        memset(in, 0, sizeof *in);
        in->op = op;
        in->coissue = (tok >> 30) & 1;
        if (op == OP_DEF) {
            parse_dst(t[i++], &in->dst);
            for (int k = 0; k < 4; k++) { float f; memcpy(&f, &t[i++], 4); in->def[k] = f; }
            if (in->dst.index < 96) { memcpy(s->defs[in->dst.index], in->def, 16); s->has_def[in->dst.index] = 1; }
            continue;
        }
        int n = src_count(op);
        if (n < 0) {
            s->unsupported = 1;
            s->unsupported_op = op;
            /* skip parameter tokens: in 1.x they have bit 31 set */
            while (i < max && (t[i] & 0x80000000u)) i++;
            continue;
        }
        if (op == OP_TEX && pixel && s->major == 1 && s->minor >= 4) n = 1;   /* texld r, t */
        if (op == OP_TEXCOORD && pixel && s->major == 1 && s->minor >= 4) n = 1;
        if (op != OP_NOP && op != OP_PHASE) parse_dst(t[i++], &in->dst);
        in->nsrc = n;
        for (int k = 0; k < n; k++) parse_src(t[i++], &in->src[k]);
        s->count++;
    }
    return s;
}

void shader_free(Shader *s) {
    if (!s) return;
    free(s->wgsl);
    free(s->code);
    free(s);
}

/* D3D8 vertex declaration tokens: STREAM selects a stream, REG maps the next data to a
 * register, SKIP skips dwords, CONSTMEM loads constants. */
void shader_set_declaration(Shader *s, const uint32_t *d, int max) {
    static const int type_size[8] = { 4, 8, 12, 16, 4, 4, 4, 8 };
    int stream = 0, offset = 0;
    for (int i = 0; i < max; i++) {
        uint32_t tok = d[i];
        if (tok == 0xffffffffu) break;
        int kind = (int)(tok >> 29);
        if (kind == 1) { stream = (int)(tok & 0xf); offset = 0; }
        else if (kind == 2) {
            if (tok & (1u << 28)) offset += 4 * (int)((tok >> 16) & 0xf);   /* SKIP */
            else if (s->input_count < 16) {
                int type = (int)((tok >> 16) & 0xf);
                s->inputs[s->input_count].stream = stream;
                s->inputs[s->input_count].offset = offset;
                s->inputs[s->input_count].type = type;
                s->inputs[s->input_count].reg = (int)(tok & 0x1f);
                s->input_count++;
                offset += type < 8 ? type_size[type] : 4;
            }
            if (offset > s->stream_stride[stream]) s->stream_stride[stream] = offset;
        } else if (kind == 4) {
            int count = (int)((tok >> 25) & 0xf), addr = (int)(tok & 0x7f);
            for (int k = 0; k < count && i + 4 < max; k++) {
                if (addr + k < 96) {
                    memcpy(s->decl_consts[addr + k], &d[i + 1], 16);
                    s->has_decl_const[addr + k] = 1;
                }
                i += 4;
            }
        }
    }
}

/* ------------------------------------------------------------------ the interpreter */

typedef struct Regs {
    float r[12][4];
    float a0[4];
    const float (*v)[4];
    const float (*c)[4];
    const Shader *sh;
    /* pixel shader */
    float t[8][4];
    float vcolor[2][4];
    VSOut *out;
} Regs;

static const float *reg_ptr(Regs *R, const ShOperand *o, float scratch[4]) {
    int idx = o->index;
    switch (o->type) {
    case R_TEMP: return R->r[idx < 12 ? idx : 0];
    case R_INPUT:
        if (R->sh->pixel) return R->vcolor[idx & 1];
        return R->v[idx & 15];
    case R_CONST: {
        if (o->relative) idx += (int)floorf(R->a0[0]);
        if (idx < 0 || idx >= 96) { memset(scratch, 0, 16); return scratch; }
        if (R->sh->has_def[idx]) return R->sh->defs[idx];
        return R->c[idx];
    }
    case R_ADDR_TEX:
        if (R->sh->pixel) return R->t[idx & 7];
        return R->a0;
    }
    memset(scratch, 0, 16);
    return scratch;
}

static void read_src(Regs *R, const ShOperand *o, float out[4]) {
    float scratch[4];
    const float *p = reg_ptr(R, o, scratch);
    for (int i = 0; i < 4; i++) out[i] = p[o->swizzle[i]];
    switch (o->modifier) {
    case 1: for (int i = 0; i < 4; i++) out[i] = -out[i]; break;                    /* neg */
    case 2: for (int i = 0; i < 4; i++) out[i] -= 0.5f; break;                      /* bias */
    case 3: for (int i = 0; i < 4; i++) out[i] = -(out[i] - 0.5f); break;          /* bias neg */
    case 4: for (int i = 0; i < 4; i++) out[i] = 2 * (out[i] - 0.5f); break;       /* bx2 */
    case 5: for (int i = 0; i < 4; i++) out[i] = -2 * (out[i] - 0.5f); break;      /* bx2 neg */
    case 6: for (int i = 0; i < 4; i++) out[i] = 1 - out[i]; break;                /* complement */
    case 7: for (int i = 0; i < 4; i++) out[i] *= 2; break;                        /* x2 */
    case 8: for (int i = 0; i < 4; i++) out[i] *= -2; break;                       /* x2 neg */
    case 11: { float a = out[3]; out[0] = out[1] = out[2] = out[3] = a; break; }   /* abs-ish: alpha replicate */
    }
}

static float *dst_ptr(Regs *R, const ShOperand *o, float scratch[4]) {
    int idx = o->index;
    if (R->sh->pixel) {
        if (o->type == R_TEMP) return R->r[idx < 12 ? idx : 0];
        if (o->type == R_ADDR_TEX) return R->t[idx & 7];
        return scratch;
    }
    switch (o->type) {
    case R_TEMP: return R->r[idx < 12 ? idx : 0];
    case R_ADDR_TEX: return R->a0;
    case R_RASTOUT:
        if (idx == 0) return R->out->pos;
        return scratch;   /* fog and point size: scalar, handled after the write */
    case R_ATTROUT: return idx ? R->out->d1 : R->out->d0;
    case R_TEXCRDOUT: return R->out->t[idx & 7];
    }
    return scratch;
}

static void write_dst(Regs *R, const ShOperand *o, const float v[4]) {
    float scratch[4] = { 0, 0, 0, 0 };
    float *p = dst_ptr(R, o, scratch);
    int mask = o->mask ? o->mask : 0xf;
    float scale = o->shift ? (o->shift > 0 ? (float)(1 << o->shift) : 1.0f / (float)(1 << -o->shift)) : 1.0f;
    for (int i = 0; i < 4; i++) {
        if (!(mask & (1 << i))) continue;
        float x = v[i] * scale;
        if (o->saturate) x = x < 0 ? 0 : x > 1 ? 1 : x;
        p[i] = x;
    }
    if (!R->sh->pixel && o->type == R_RASTOUT) {
        if (o->index == 1) R->out->fog = scratch[0];
        else if (o->index == 2) R->out->pts = scratch[0];
    }
}

static float dp(const float *a, const float *b, int n) {
    float s = 0;
    for (int i = 0; i < n; i++) s += a[i] * b[i];
    return s;
}

static void matrix(Regs *R, const ShInstr *in, int rows, int cols, float out[4]) {
    float v[4], row[4];
    read_src(R, &in->src[0], v);
    ShOperand m = in->src[1];
    for (int r = 0; r < rows; r++) {
        read_src(R, &m, row);
        out[r] = dp(v, row, cols);
        m.index++;
    }
    for (int r = rows; r < 4; r++) out[r] = 0;
}

/* Runs one instruction; returns 0 when a pixel is killed. */
static int step(Regs *R, const ShInstr *in, const RPixelIn *px) {
    float a[4] = {0}, b[4] = {0}, c[4] = {0}, d[4] = {0};
    if (in->op == OP_M4X4 || in->op == OP_M4X3 || in->op == OP_M3X4 || in->op == OP_M3X3 || in->op == OP_M3X2) {
        int rows = in->op == OP_M4X4 || in->op == OP_M3X4 ? 4 : in->op == OP_M3X2 ? 2 : 3;
        int cols = in->op == OP_M4X4 || in->op == OP_M4X3 ? 4 : 3;
        matrix(R, in, rows, cols, d);
        write_dst(R, &in->dst, d);
        return 1;
    }
    if (in->nsrc > 0) read_src(R, &in->src[0], a);
    if (in->nsrc > 1) read_src(R, &in->src[1], b);
    if (in->nsrc > 2) read_src(R, &in->src[2], c);
    switch (in->op) {
    case OP_NOP: case OP_PHASE: return 1;
    case OP_MOV:
        if (!R->sh->pixel && in->dst.type == R_ADDR_TEX) { for (int i = 0; i < 4; i++) d[i] = floorf(a[i] + 0.5f); break; }
        memcpy(d, a, 16); break;
    case OP_ADD: for (int i = 0; i < 4; i++) d[i] = a[i] + b[i]; break;
    case OP_SUB: for (int i = 0; i < 4; i++) d[i] = a[i] - b[i]; break;
    case OP_MUL: for (int i = 0; i < 4; i++) d[i] = a[i] * b[i]; break;
    case OP_MAD: for (int i = 0; i < 4; i++) d[i] = a[i] * b[i] + c[i]; break;
    case OP_LRP: for (int i = 0; i < 4; i++) d[i] = a[i] * b[i] + (1 - a[i]) * c[i]; break;
    case OP_MIN: for (int i = 0; i < 4; i++) d[i] = a[i] < b[i] ? a[i] : b[i]; break;
    case OP_MAX: for (int i = 0; i < 4; i++) d[i] = a[i] > b[i] ? a[i] : b[i]; break;
    case OP_SLT: for (int i = 0; i < 4; i++) d[i] = a[i] < b[i] ? 1.0f : 0.0f; break;
    case OP_SGE: for (int i = 0; i < 4; i++) d[i] = a[i] >= b[i] ? 1.0f : 0.0f; break;
    case OP_DP3: d[0] = d[1] = d[2] = d[3] = dp(a, b, 3); break;
    case OP_DP4: d[0] = d[1] = d[2] = d[3] = dp(a, b, 4); break;
    case OP_RCP: { float x = a[3]; float r = x == 0 ? INFINITY : 1.0f / x; d[0] = d[1] = d[2] = d[3] = r; break; }
    case OP_RSQ: { float x = fabsf(a[3]); float r = x == 0 ? INFINITY : 1.0f / sqrtf(x); d[0] = d[1] = d[2] = d[3] = r; break; }
    case OP_EXP: case OP_EXPP: { float x = a[3]; float fl = floorf(x);
        if (in->op == OP_EXPP) { d[0] = exp2f(fl); d[1] = x - fl; d[2] = exp2f(x); d[3] = 1; }
        else { d[0] = d[1] = d[2] = d[3] = exp2f(x); }
        break; }
    case OP_LOG: case OP_LOGP: { float x = fabsf(a[3]);
        if (x == 0) { d[0] = d[1] = d[2] = d[3] = -INFINITY; break; }
        if (in->op == OP_LOGP) { int e; float m = frexpf(x, &e); d[0] = (float)(e - 1); d[1] = m * 2; d[2] = log2f(x); d[3] = 1; }
        else { d[0] = d[1] = d[2] = d[3] = log2f(x); }
        break; }
    case OP_LIT: {
        float nl = a[0], nh = a[1], p = a[3];
        if (p < -127.9961f) p = -127.9961f;
        if (p > 127.9961f) p = 127.9961f;
        d[0] = 1; d[3] = 1;
        d[1] = nl > 0 ? nl : 0;
        d[2] = (nl > 0 && nh > 0) ? powf(nh, p) : 0;
        break; }
    case OP_DST: d[0] = 1; d[1] = a[1] * b[1]; d[2] = a[2]; d[3] = b[3]; break;
    case OP_FRC: for (int i = 0; i < 4; i++) d[i] = a[i] - floorf(a[i]); break;
    case OP_CND:
        if (R->sh->minor >= 4) for (int i = 0; i < 4; i++) d[i] = a[i] > 0.5f ? b[i] : c[i];
        else for (int i = 0; i < 4; i++) d[i] = a[3] > 0.5f ? b[i] : c[i];   /* ps.1.1-1.3: the source is r0.a */
        break;
    case OP_CMP: for (int i = 0; i < 4; i++) d[i] = a[i] >= 0 ? b[i] : c[i]; break;
    case OP_TEXCOORD: {
        int n = in->dst.index & 7;
        const float *tc = px ? px->tex[n] : R->t[n];
        if (R->sh->minor >= 4 && in->nsrc) { memcpy(d, a, 16); d[3] = 1; }
        else { d[0] = tc[0] < 0 ? 0 : tc[0] > 1 ? 1 : tc[0]; d[1] = tc[1] < 0 ? 0 : tc[1] > 1 ? 1 : tc[1];
               d[2] = tc[2] < 0 ? 0 : tc[2] > 1 ? 1 : tc[2]; d[3] = 1; }
        break; }
    case OP_TEX: {
        int n = in->dst.index & 7;
        const float *tc = px->tex[n];
        float uv[4] = { tc[0], tc[1], tc[2], tc[3] };
        if (R->sh->minor >= 4 && in->nsrc) { uv[0] = a[0]; uv[1] = a[1]; n = in->dst.index & 7; }
        r_sample(&px->stages[n], uv[0], uv[1], 0, d);
        break; }
    case OP_TEXKILL: {
        float scratch[4];
        const float *p = R->sh->pixel ? (in->dst.type == R_TEMP ? R->r[in->dst.index & 7] : px->tex[in->dst.index & 7]) : scratch;
        for (int i = 0; i < 3; i++) if (p[i] < 0) return 0;
        return 1; }
    case OP_TEXBEM: case OP_TEXBEML: {
        /* Samples without the bump perturbation (the bump-environment matrix is not modelled). */
        int n = in->dst.index & 7;
        const float *tc = px->tex[n];
        r_sample(&px->stages[n], tc[0], tc[1], 0, d);
        break; }
    default:
        return 1;   /* unsupported instructions were reported when the shader was created */
    }
    write_dst(R, &in->dst, d);
    return 1;
}

void vs_run(const Shader *s, const float (*consts)[4], const float (*inputs)[4], VSOut *out) {
    Regs R;
    memset(&R, 0, sizeof R);
    memset(out, 0, sizeof *out);
    out->d0[0] = out->d0[1] = out->d0[2] = out->d0[3] = 1.0f;
    R.v = inputs;
    R.c = consts;
    R.sh = s;
    R.out = out;
    for (int i = 0; i < s->count; i++) step(&R, &s->code[i], NULL);
}

int ps_run(void *ctx, const RPixelIn *in, float out[4]) {
    PSContext *p = ctx;
    Regs R;
    memset(&R, 0, sizeof R);
    R.c = p->consts;
    R.sh = p->shader;
    memcpy(R.vcolor[0], in->diffuse, 16);
    memcpy(R.vcolor[1], in->specular, 16);
    for (int i = 0; i < 8; i++) memcpy(R.t[i], in->tex[i], 16);
    for (int i = 0; i < p->shader->count; i++)
        if (!step(&R, &p->shader->code[i], in)) return 0;
    for (int i = 0; i < 4; i++) out[i] = R.r[0][i] < 0 ? 0 : R.r[0][i] > 1 ? 1 : R.r[0][i];
    return 1;
}
