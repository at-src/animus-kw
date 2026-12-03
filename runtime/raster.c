/* Reference software rasterizer. Triangles are scanned with edge functions over their
 * bounding box (top-left fill rule), attributes interpolated perspective-correct. */
#include "raster.h"

#include <math.h>
#include <string.h>

#include "cpu.h"

/* ------------------------------------------------------------------ pixel formats */

int r_bytes_per_pixel(int format) {
    switch (format) {
    case 21: case 22: return 4;
    case 20: return 3;
    case 23: case 24: case 25: case 26: return 2;
    default: return 4;
    }
}

uint32_t r_read_argb(uint32_t a, int format) {
    switch (format) {
    case 21: return R32(a);
    case 22: return R32(a) | 0xff000000u;
    case 20: return 0xff000000u | (uint32_t)R8(a) | (uint32_t)R8(a + 1) << 8 | (uint32_t)R8(a + 2) << 16;
    case 23: {
        uint32_t v = R16(a), r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
        return 0xff000000u | (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
    }
    case 24: case 25: {
        uint32_t v = R16(a), r = (v >> 10) & 31, g = (v >> 5) & 31, b = v & 31;
        uint32_t al = format == 25 ? ((v >> 15) ? 0xffu : 0u) : 0xffu;
        return al << 24 | (r << 3 | r >> 2) << 16 | (g << 3 | g >> 2) << 8 | (b << 3 | b >> 2);
    }
    case 26: {
        uint32_t v = R16(a);
        return ((v >> 12) & 15) * 0x11u << 24 | ((v >> 8) & 15) * 0x11u << 16 | ((v >> 4) & 15) * 0x11u << 8 | (v & 15) * 0x11u;
    }
    }
    return R32(a);
}

void r_write_argb(uint32_t a, int format, uint32_t c) {
    uint32_t r = (c >> 16) & 255, g = (c >> 8) & 255, b = c & 255, al = c >> 24;
    switch (format) {
    case 21: case 22: W32(a, c); break;
    case 20: W8(a, (uint8_t)b); W8(a + 1, (uint8_t)g); W8(a + 2, (uint8_t)r); break;
    case 23: W16(a, (uint16_t)((r >> 3) << 11 | (g >> 2) << 5 | (b >> 3))); break;
    case 24: W16(a, (uint16_t)(0x8000 | (r >> 3) << 10 | (g >> 3) << 5 | (b >> 3))); break;
    case 25: W16(a, (uint16_t)((al >= 128 ? 0x8000 : 0) | (r >> 3) << 10 | (g >> 3) << 5 | (b >> 3))); break;
    case 26: W16(a, (uint16_t)((al >> 4) << 12 | (r >> 4) << 8 | (g >> 4) << 4 | (b >> 4))); break;
    default: W32(a, c); break;
    }
}

static void unpack(uint32_t c, float o[4]) {
    o[0] = ((c >> 16) & 255) / 255.0f;
    o[1] = ((c >> 8) & 255) / 255.0f;
    o[2] = (c & 255) / 255.0f;
    o[3] = (c >> 24) / 255.0f;
}

static uint32_t pack(const float c[4]) {
    int v[4];
    for (int i = 0; i < 4; i++) {
        float x = c[i] < 0 ? 0 : c[i] > 1 ? 1 : c[i];
        v[i] = (int)(x * 255.0f + 0.5f);
    }
    return (uint32_t)v[3] << 24 | (uint32_t)v[0] << 16 | (uint32_t)v[1] << 8 | (uint32_t)v[2];
}

/* ------------------------------------------------------------------ texture sampling */

static int wrap(int i, int n, int mode) {
    switch (mode) {
    case 2: {   /* mirror */
        int p = ((i % (2 * n)) + 2 * n) % (2 * n);
        return p < n ? p : 2 * n - 1 - p;
    }
    case 3: case 4: return i < 0 ? 0 : i >= n ? n - 1 : i;   /* clamp (border treated as clamp) */
    default: return ((i % n) + n) % n;
    }
}

static void texel(const RTexture *t, int level, int x, int y, int au, int av, float o[4]) {
    int w = t->lw[level], h = t->lh[level];
    x = wrap(x, w, au);
    y = wrap(y, h, av);
    unpack(t->level[level][y * w + x], o);
}

void r_sample(const RStage *st, float u, float v, float lod, float out[4]) {
    const RTexture *t = st->texture;
    if (!t || !t->levels) { out[0] = out[1] = out[2] = out[3] = 1.0f; return; }
    int level = 0;
    if (st->mip && t->levels > 1 && lod > 0) {
        level = (int)(lod + 0.5f);
        if (level >= t->levels) level = t->levels - 1;
    }
    int w = t->lw[level], h = t->lh[level];
    int linear = (lod > 0 ? st->min : st->mag) >= 2;
    float fx = u * w - (linear ? 0.5f : 0.0f), fy = v * h - (linear ? 0.5f : 0.0f);
    if (!linear) {
        texel(t, level, (int)floorf(fx), (int)floorf(fy), st->address_u, st->address_v, out);
        return;
    }
    int x0 = (int)floorf(fx), y0 = (int)floorf(fy);
    float ax = fx - x0, ay = fy - y0;
    float a[4], b[4], c[4], d[4];
    texel(t, level, x0, y0, st->address_u, st->address_v, a);
    texel(t, level, x0 + 1, y0, st->address_u, st->address_v, b);
    texel(t, level, x0, y0 + 1, st->address_u, st->address_v, c);
    texel(t, level, x0 + 1, y0 + 1, st->address_u, st->address_v, d);
    for (int i = 0; i < 4; i++) {
        float top = a[i] + (b[i] - a[i]) * ax, bot = c[i] + (d[i] - c[i]) * ax;
        out[i] = top + (bot - top) * ay;
    }
}

/* ------------------------------------------------------------------ texture stages */

enum { TA_DIFFUSE = 0, TA_CURRENT = 1, TA_TEXTURE = 2, TA_TFACTOR = 3, TA_SPECULAR = 4, TA_TEMP = 5 };

static void stage_arg(int arg, const float *diffuse, const float *current, const float *texc, const float *tfactor,
                      const float *specular, const float *temp, float out[4]) {
    const float *src;
    switch (arg & 0xf) {
    case TA_DIFFUSE: src = diffuse; break;
    case TA_CURRENT: src = current; break;
    case TA_TEXTURE: src = texc; break;
    case TA_TFACTOR: src = tfactor; break;
    case TA_SPECULAR: src = specular; break;
    case TA_TEMP: src = temp; break;
    default: src = current; break;
    }
    for (int i = 0; i < 4; i++) out[i] = src[i];
    if (arg & 0x20) out[0] = out[1] = out[2] = out[3];            /* ALPHAREPLICATE */
    if (arg & 0x10) for (int i = 0; i < 4; i++) out[i] = 1.0f - out[i];   /* COMPLEMENT */
}

static float combine(int op, float a1, float a2, float a0, const float *diffuse, const float *current,
                     const float *texc, const float *tfactor, int comp) {
    switch (op) {
    case 2: return a1;                                  /* SELECTARG1 */
    case 3: return a2;                                  /* SELECTARG2 */
    case 4: return a1 * a2;                             /* MODULATE */
    case 5: return a1 * a2 * 2;                         /* MODULATE2X */
    case 6: return a1 * a2 * 4;                         /* MODULATE4X */
    case 7: return a1 + a2;                             /* ADD */
    case 8: return a1 + a2 - 0.5f;                      /* ADDSIGNED */
    case 9: return (a1 + a2 - 0.5f) * 2;                /* ADDSIGNED2X */
    case 10: return a1 - a2;                            /* SUBTRACT */
    case 11: return a1 + a2 - a1 * a2;                  /* ADDSMOOTH */
    case 12: return a1 * diffuse[3] + a2 * (1 - diffuse[3]);     /* BLENDDIFFUSEALPHA */
    case 13: return a1 * texc[3] + a2 * (1 - texc[3]);           /* BLENDTEXTUREALPHA */
    case 14: return a1 * tfactor[3] + a2 * (1 - tfactor[3]);     /* BLENDFACTORALPHA */
    case 15: return a1 + a2 * (1 - texc[3]);                     /* BLENDTEXTUREALPHAPM */
    case 16: return a1 * current[3] + a2 * (1 - current[3]);     /* BLENDCURRENTALPHA */
    case 25: return a0 + a1 * a2;                       /* MULTIPLYADD */
    case 26: return a0 * a1 + (1 - a0) * a2;            /* LERP */
    default: (void)comp; return a1;
    }
}

static float clamp01(float x) { return x < 0 ? 0 : x > 1 ? 1 : x; }

static void run_stages(const RState *s, const float *diffuse, const float *specular, const float (*tex)[4], float lod,
                       float out[4]) {
    float current[4], temp[4] = { 0, 0, 0, 0 }, tf[4];
    unpack(s->tfactor, tf);
    memcpy(current, diffuse, sizeof current);
    for (int i = 0; i < R_MAX_TEX; i++) {
        const RStage *st = &s->stage[i];
        if (st->colorop <= 1) break;                    /* DISABLE ends the cascade */
        float texc[4] = { 1, 1, 1, 1 };
        if (st->texture) {
            const float *tc = tex[st->texcoord & 7];
            r_sample(st, tc[0], tc[1], lod, texc);
        }
        float c1[4], c2[4], c0[4], a1[4], a2[4], a0[4], result[4];
        stage_arg(st->colorarg1, diffuse, current, texc, tf, specular, temp, c1);
        stage_arg(st->colorarg2, diffuse, current, texc, tf, specular, temp, c2);
        stage_arg(st->colorarg0, diffuse, current, texc, tf, specular, temp, c0);
        stage_arg(st->alphaarg1, diffuse, current, texc, tf, specular, temp, a1);
        stage_arg(st->alphaarg2, diffuse, current, texc, tf, specular, temp, a2);
        stage_arg(st->alphaarg0, diffuse, current, texc, tf, specular, temp, a0);
        if (st->colorop == 24) {                         /* DOTPRODUCT3 */
            float d = 4 * ((c1[0] - .5f) * (c2[0] - .5f) + (c1[1] - .5f) * (c2[1] - .5f) + (c1[2] - .5f) * (c2[2] - .5f));
            result[0] = result[1] = result[2] = result[3] = clamp01(d);
        } else {
            for (int k = 0; k < 3; k++)
                result[k] = clamp01(combine(st->colorop, c1[k], c2[k], c0[k], diffuse, current, texc, tf, k));
            result[3] = st->alphaop <= 1 ? current[3]
                                         : clamp01(combine(st->alphaop, a1[3], a2[3], a0[3], diffuse, current, texc, tf, 3));
        }
        if (st->result_temp) memcpy(temp, result, sizeof temp);
        else memcpy(current, result, sizeof current);
    }
    memcpy(out, current, sizeof current);
    if (s->specular) for (int k = 0; k < 3; k++) out[k] = clamp01(out[k] + specular[k]);
}

/* ------------------------------------------------------------------ depth, alpha, blending */

static int compare(int func, float a, float b) {
    switch (func) {
    case 1: return 0;
    case 2: return a < b;
    case 3: return a == b;
    case 4: return a <= b;
    case 5: return a > b;
    case 6: return a != b;
    case 7: return a >= b;
    default: return 1;
    }
}

static void blend_factor(int f, const float *src, const float *dst, float out[4]) {
    switch (f) {
    case 1: out[0] = out[1] = out[2] = out[3] = 0; break;
    case 2: out[0] = out[1] = out[2] = out[3] = 1; break;
    case 3: memcpy(out, src, 16); break;
    case 4: for (int i = 0; i < 4; i++) out[i] = 1 - src[i]; break;
    case 5: out[0] = out[1] = out[2] = out[3] = src[3]; break;
    case 6: out[0] = out[1] = out[2] = out[3] = 1 - src[3]; break;
    case 7: out[0] = out[1] = out[2] = out[3] = dst[3]; break;
    case 8: out[0] = out[1] = out[2] = out[3] = 1 - dst[3]; break;
    case 9: memcpy(out, dst, 16); break;
    case 10: for (int i = 0; i < 4; i++) out[i] = 1 - dst[i]; break;
    case 11: { float f2 = src[3] < 1 - dst[3] ? src[3] : 1 - dst[3]; out[0] = out[1] = out[2] = f2; out[3] = 1; break; }
    case 12: out[0] = out[1] = out[2] = out[3] = src[3]; break;
    case 13: out[0] = out[1] = out[2] = out[3] = 1 - src[3]; break;
    default: out[0] = out[1] = out[2] = out[3] = 1; break;
    }
}

static uint8_t stencil_op(int op, uint8_t v, uint32_t ref) {
    switch (op) {
    case 2: return 0;
    case 3: return (uint8_t)ref;
    case 4: return v == 0xff ? v : (uint8_t)(v + 1);
    case 5: return v == 0 ? v : (uint8_t)(v - 1);
    case 6: return (uint8_t)~v;
    case 7: return (uint8_t)(v + 1);
    case 8: return (uint8_t)(v - 1);
    default: return v;
    }
}

static void stencil_update(const RState *s, uint8_t *st, int op) {
    uint8_t w = (uint8_t)s->stencil_writemask;
    *st = (uint8_t)((*st & ~w) | (stencil_op(op, *st, s->stencil_ref) & w));
}

static void shade_pixel(const RTarget *t, const RState *s, int x, int y, float z, const float *diffuse,
                        const float *specular, const float (*tex)[4], float lod, float fog) {
    float *dz = t->depth ? &t->depth[y * t->w + x] : NULL;
    uint8_t *st = s->stencil && t->stencil ? &t->stencil[y * t->w + x] : NULL;
    /* Without a stencil test the depth test can run first and skip the shading. */
    if (!st && s->zenable && dz && !compare(s->zfunc, z, *dz)) return;
    float c[4];
    if (s->ps) {
        RPixelIn in = { diffuse, specular, tex, s->stage };
        if (!s->ps(s->ps_ctx, &in, c)) return;
    } else {
        run_stages(s, diffuse, specular, tex, lod, c);
    }
    if (s->alphatest && !compare(s->alphafunc, c[3] * 255.0f, (float)s->alpharef)) return;
    if (st) {
        /* Alpha test, then the stencil test, then the depth test, each step updating the
         * stencil value by its own operation. */
        uint32_t m = s->stencil_mask & 0xff;
        if (!compare(s->stencil_func, (float)(s->stencil_ref & m), (float)(*st & m))) {
            stencil_update(s, st, s->stencil_fail);
            return;
        }
        if (s->zenable && dz && !compare(s->zfunc, z, *dz)) {
            stencil_update(s, st, s->stencil_zfail);
            return;
        }
        stencil_update(s, st, s->stencil_pass);
    }
    if (s->fog) {
        float f = clamp01(fog);
        for (int k = 0; k < 3; k++) c[k] = c[k] * f + s->fog_color[k] * (1 - f);
    }
    uint32_t addr = t->color_addr + (uint32_t)(y * t->pitch) + (uint32_t)(x * r_bytes_per_pixel(t->format));
    if (s->alphablend) {
        float d[4], fs[4], fd[4];
        unpack(r_read_argb(addr, t->format), d);
        blend_factor(s->srcblend, c, d, fs);
        blend_factor(s->destblend, c, d, fd);
        for (int k = 0; k < 4; k++) {
            float v;
            switch (s->blendop) {
            case 2: v = c[k] * fs[k] - d[k] * fd[k]; break;        /* SUBTRACT */
            case 3: v = d[k] * fd[k] - c[k] * fs[k]; break;        /* REVSUBTRACT */
            case 4: v = c[k] < d[k] ? c[k] : d[k]; break;          /* MIN */
            case 5: v = c[k] > d[k] ? c[k] : d[k]; break;          /* MAX */
            default: v = c[k] * fs[k] + d[k] * fd[k]; break;
            }
            c[k] = v;
        }
    }
    if (s->color_write_mask != 0xf) {
        float d[4];
        unpack(r_read_argb(addr, t->format), d);
        if (!(s->color_write_mask & 1)) c[0] = d[0];
        if (!(s->color_write_mask & 2)) c[1] = d[1];
        if (!(s->color_write_mask & 4)) c[2] = d[2];
        if (!(s->color_write_mask & 8)) c[3] = d[3];
    }
    r_write_argb(addr, t->format, pack(c));
    if (s->zenable && s->zwrite && dz) *dz = z;
}

/* ------------------------------------------------------------------ triangles */

static float edge(float ax, float ay, float bx, float by, float px, float py) {
    return (bx - ax) * (py - ay) - (by - ay) * (px - ax);
}

static void ref_line(const RTarget *t, const RState *s, const RVertex *a, const RVertex *b);

/* Twice the signed screen area of a triangle, or 0 when it is degenerate or culled. Screen y
 * grows downwards: a positive area is clockwise on screen. */
float r_triangle_area(const RState *s, const RVertex *a, const RVertex *b, const RVertex *c) {
    float area = edge(a->x, a->y, b->x, b->y, c->x, c->y);
    if (area == 0 || area != area) return 0;
    if (s->cull == 2 && area > 0) return 0;
    if (s->cull == 3 && area < 0) return 0;
    return area;
}

/* Texture level of detail for a triangle: rough, from the texture-space area of stage 0's
 * coordinates against the screen area. */
float r_triangle_lod(const RState *s, const RVertex *a, const RVertex *b, const RVertex *c, float area) {
    const RStage *st0 = &s->stage[0];
    if (!st0->texture || !st0->mip) return 0;
    if (area < 0) area = -area;
    int tc = st0->texcoord & 7;
    float du1 = (b->tex[tc][0] - a->tex[tc][0]) * st0->texture->w, dv1 = (b->tex[tc][1] - a->tex[tc][1]) * st0->texture->h;
    float du2 = (c->tex[tc][0] - a->tex[tc][0]) * st0->texture->w, dv2 = (c->tex[tc][1] - a->tex[tc][1]) * st0->texture->h;
    float tarea = fabsf(du1 * dv2 - du2 * dv1);
    return tarea > area ? 0.5f * log2f(tarea / area) : 0;
}

static void ref_triangle(const RTarget *t, const RState *s, const RVertex *a, const RVertex *b, const RVertex *c) {
    float area = r_triangle_area(s, a, b, c);
    if (area == 0) return;
    if (s->fill_wireframe) { ref_line(t, s, a, b); ref_line(t, s, b, c); ref_line(t, s, c, a); return; }
    if (area < 0) { const RVertex *tmp = b; b = c; c = tmp; area = -area; }
    int x0 = t->vx, y0 = t->vy, x1 = t->vx + t->vw, y1 = t->vy + t->vh;
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > t->w) x1 = t->w;
    if (y1 > t->h) y1 = t->h;
    float minx = fminf(a->x, fminf(b->x, c->x)), maxx = fmaxf(a->x, fmaxf(b->x, c->x));
    float miny = fminf(a->y, fminf(b->y, c->y)), maxy = fmaxf(a->y, fmaxf(b->y, c->y));
    int bx0 = (int)floorf(minx), bx1 = (int)ceilf(maxx), by0 = (int)floorf(miny), by1 = (int)ceilf(maxy);
    if (bx0 < x0) bx0 = x0;
    if (by0 < y0) by0 = y0;
    if (bx1 > x1) bx1 = x1;
    if (by1 > y1) by1 = y1;
    if (bx0 >= bx1 || by0 >= by1) return;
    float inv = 1.0f / area;
    /* top-left rule: bias edges that are not top or left edges */
    float bias0 = ((c->y == b->y && c->x < b->x) || c->y > b->y) ? 0 : -1e-7f;
    float bias1 = ((a->y == c->y && a->x < c->x) || a->y > c->y) ? 0 : -1e-7f;
    float bias2 = ((b->y == a->y && b->x < a->x) || b->y > a->y) ? 0 : -1e-7f;
    float lod = r_triangle_lod(s, a, b, c, area);
    int ntex = R_MAX_TEX;
    float diffuse[4], specular[4], tex[R_MAX_TEX][4];
    for (int y = by0; y < by1; y++) {
        float py = y + 0.5f;
        for (int x = bx0; x < bx1; x++) {
            float px = x + 0.5f;
            float w0 = edge(b->x, b->y, c->x, c->y, px, py);
            float w1 = edge(c->x, c->y, a->x, a->y, px, py);
            float w2 = edge(a->x, a->y, b->x, b->y, px, py);
            if (w0 + bias0 < 0 || w1 + bias1 < 0 || w2 + bias2 < 0) continue;
            w0 *= inv; w1 *= inv; w2 *= inv;
            float z = w0 * a->z + w1 * b->z + w2 * c->z;
            float q0 = w0 * a->rhw, q1 = w1 * b->rhw, q2 = w2 * c->rhw;
            float qs = q0 + q1 + q2;
            if (qs != 0) { float iq = 1.0f / qs; q0 *= iq; q1 *= iq; q2 *= iq; }
            else { q0 = w0; q1 = w1; q2 = w2; }
            if (s->shade_flat) { memcpy(diffuse, a->diffuse, 16); memcpy(specular, a->specular, 16); }
            else for (int k = 0; k < 4; k++) {
                diffuse[k] = q0 * a->diffuse[k] + q1 * b->diffuse[k] + q2 * c->diffuse[k];
                specular[k] = q0 * a->specular[k] + q1 * b->specular[k] + q2 * c->specular[k];
            }
            for (int i = 0; i < ntex; i++)
                for (int k = 0; k < 4; k++) tex[i][k] = q0 * a->tex[i][k] + q1 * b->tex[i][k] + q2 * c->tex[i][k];
            float fog = q0 * a->fog + q1 * b->fog + q2 * c->fog;
            shade_pixel(t, s, x, y, z, diffuse, specular, (const float (*)[4])tex, lod, fog);
        }
    }
}

static void ref_line(const RTarget *t, const RState *s, const RVertex *a, const RVertex *b) {
    float dx = b->x - a->x, dy = b->y - a->y;
    int n = (int)fmaxf(fabsf(dx), fabsf(dy));
    if (n <= 0) n = 1;
    for (int i = 0; i <= n; i++) {
        float f = (float)i / n;
        int x = (int)(a->x + dx * f), y = (int)(a->y + dy * f);
        if (x < 0 || y < 0 || x >= t->w || y >= t->h) continue;
        float diffuse[4], specular[4], tex[R_MAX_TEX][4];
        for (int k = 0; k < 4; k++) {
            diffuse[k] = a->diffuse[k] + (b->diffuse[k] - a->diffuse[k]) * f;
            specular[k] = a->specular[k] + (b->specular[k] - a->specular[k]) * f;
        }
        for (int j = 0; j < R_MAX_TEX; j++)
            for (int k = 0; k < 4; k++) tex[j][k] = a->tex[j][k] + (b->tex[j][k] - a->tex[j][k]) * f;
        shade_pixel(t, s, x, y, a->z + (b->z - a->z) * f, diffuse, specular, (const float (*)[4])tex, 0,
                    a->fog + (b->fog - a->fog) * f);
    }
}

static void ref_point(const RTarget *t, const RState *s, const RVertex *a) {
    int x = (int)a->x, y = (int)a->y;
    if (x < 0 || y < 0 || x >= t->w || y >= t->h) return;
    shade_pixel(t, s, x, y, a->z, a->diffuse, a->specular, (const float (*)[4])a->tex, 0, a->fog);
}

static void ref_clear(const RTarget *t, int has_rect, int l, int tp, int r, int b, int color, uint32_t argb, int depth, float z,
             int stencil, uint8_t sval) {
    int x0 = t->vx, y0 = t->vy, x1 = t->vx + t->vw, y1 = t->vy + t->vh;
    if (has_rect) { if (l > x0) x0 = l; if (tp > y0) y0 = tp; if (r < x1) x1 = r; if (b < y1) y1 = b; }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > t->w) x1 = t->w;
    if (y1 > t->h) y1 = t->h;
    int bpp = r_bytes_per_pixel(t->format);
    for (int y = y0; y < y1; y++) {
        if (color) {
            uint32_t row = t->color_addr + (uint32_t)(y * t->pitch);
            if (bpp == 4) for (int x = x0; x < x1; x++) W32(row + 4u * (uint32_t)x, argb);
            else for (int x = x0; x < x1; x++) r_write_argb(row + (uint32_t)(x * bpp), t->format, argb);
        }
        if (depth && t->depth) for (int x = x0; x < x1; x++) t->depth[y * t->w + x] = z;
        if (stencil && t->stencil) memset(t->stencil + y * t->w + x0, sval, (size_t)(x1 - x0));
    }
}

/* ------------------------------------------------------------------ backends */

const RBackend r_reference = { ref_triangle, ref_line, ref_point, ref_clear, NULL, NULL, NULL };
static const RBackend *g_backend = &r_reference;

void r_set_backend(const RBackend *b) { g_backend = b ? b : &r_reference; }
const RBackend *r_backend(void) { return g_backend; }

void r_triangle(const RTarget *t, const RState *s, const RVertex *a, const RVertex *b, const RVertex *c) {
    g_backend->triangle(t, s, a, b, c);
}
void r_line(const RTarget *t, const RState *s, const RVertex *a, const RVertex *b) { g_backend->line(t, s, a, b); }
void r_point(const RTarget *t, const RState *s, const RVertex *a) { g_backend->point(t, s, a); }
void r_clear(const RTarget *t, int has_rect, int l, int tp, int r, int b, int color, uint32_t argb, int depth, float z,
             int stencil, uint8_t sval) {
    g_backend->clear(t, has_rect, l, tp, r, b, color, argb, depth, z, stencil, sval);
}
void r_present(const RTarget *t) { if (g_backend->present) g_backend->present(t); }
void r_surface_read(uint32_t addr) { if (addr && g_backend->surface_read) g_backend->surface_read(addr); }
void r_surface_written(uint32_t addr) { if (addr && g_backend->surface_written) g_backend->surface_written(addr); }