/* Direct3D 8: IDirect3D8, IDirect3DDevice8 and its resources, drawn through the rasterizer
 * backend (runtime/raster.c: the reference rasterizer unless the host installs another). Vertices go through the fixed-function pipeline (FVF,
 * transforms, lighting, texture coordinates, fog) or a vertex shader; pixels through the
 * texture stages or a pixel shader. */
#include <math.h>

#include "com.h"
#include "d3d_shader.h"
#include "display.h"
#include "raster.h"

#define D8 "d3d8.dll"

#define D3D_OK 0u
#define D3DERR_INVALIDCALL 0x8876086cu
#define D3DERR_NOTAVAILABLE 0x8876086au
#define D3DERR_NOTFOUND 0x88760866u

enum {
    FMT_R8G8B8 = 20, FMT_A8R8G8B8 = 21, FMT_X8R8G8B8 = 22, FMT_R5G6B5 = 23, FMT_X1R5G5B5 = 24, FMT_A1R5G5B5 = 25,
    FMT_A4R4G4B4 = 26, FMT_A8 = 28, FMT_X4R4G4B4 = 30, FMT_P8 = 41, FMT_L8 = 50, FMT_A8L8 = 51, FMT_A4L4 = 52,
    FMT_D16_LOCKABLE = 70, FMT_D32 = 71, FMT_D15S1 = 73, FMT_D24S8 = 75, FMT_D16 = 80, FMT_D24X8 = 77,
    FMT_D24X4S4 = 79, FMT_INDEX16 = 101, FMT_INDEX32 = 102,
};
#define FMT_DXT1 0x31545844u
#define FMT_DXT2 0x32545844u
#define FMT_DXT3 0x33545844u
#define FMT_DXT4 0x34545844u
#define FMT_DXT5 0x35545844u

static int is_dxt(uint32_t f) { return f >= FMT_DXT1 && f <= FMT_DXT5; }
static int is_depth(uint32_t f) { return f >= 70 && f <= 80; }

static int fmt_bytes(uint32_t f) {
    switch (f) {
    case FMT_A8R8G8B8: case FMT_X8R8G8B8: case FMT_D32: case FMT_D24S8: case FMT_D24X8: case FMT_D24X4S4: return 4;
    case FMT_R8G8B8: return 3;
    case FMT_R5G6B5: case FMT_X1R5G5B5: case FMT_A1R5G5B5: case FMT_A4R4G4B4: case FMT_X4R4G4B4: case FMT_A8L8:
    case FMT_D16: case FMT_D16_LOCKABLE: case FMT_D15S1: return 2;
    case FMT_A8: case FMT_P8: case FMT_L8: case FMT_A4L4: return 1;
    }
    return 4;
}

/* ------------------------------------------------------------------ resources */

enum { RT_SURFACE = 1, RT_VOLUME, RT_TEXTURE, RT_VOLUMETEXTURE, RT_CUBETEXTURE, RT_VERTEXBUFFER, RT_INDEXBUFFER };

typedef struct Res Res;

typedef struct D3DSurf {
    uint32_t mem;             /* guest pixels */
    uint32_t w, h, pitch, format, usage, pool;
    float *depth;             /* depth surfaces: host depth values */
    uint8_t *stencil;         /* depth surfaces: host stencil values */
    Res *container;
    int level;
} D3DSurf;

struct Res {
    int refs;
    int kind;
    uint32_t obj;
    uint32_t usage, pool, format;
    /* surfaces */
    D3DSurf surf;
    /* textures: levels (and faces for cube maps) */
    int levels, faces;
    Res *sub[6][16];
    RTexture decoded;
    int dirty;
    uint32_t palette;         /* current texture palette at decode time */
    /* buffers */
    uint32_t mem, size, fvf;
};

static uint32_t g_vt_d3d, g_vt_dev, g_vt_surf, g_vt_tex, g_vt_cube, g_vt_vb, g_vt_ib;

/* ------------------------------------------------------------------ device state */

typedef struct Light { uint8_t raw[104]; int enabled; } Light;

typedef struct DevState {
    uint32_t rs[256];
    uint32_t tss[8][32];
    Res *tex[8];
    float world[4][16], view[16], proj[16], texm[8][16];
    uint8_t vp_raw[24];
    uint8_t material[68];
    Light lights[16];
    struct { Res *vb; uint32_t stride; } stream[16];
    Res *ib;
    uint32_t base_vertex;
    uint32_t vs, ps;
    float vsc[96][4], psc[8][4];
} DevState;

typedef struct Device {
    int refs;
    uint32_t obj;
    uint32_t hwnd;
    DevState st;
    Res *back, *depth, *target, *zs;
    int width, height;
    uint32_t back_format;
    uint32_t palettes[256][256];   /* SetPaletteEntries, ARGB */
    uint32_t current_palette;
    DevState *recording;
    uint64_t frames, draws;
} Device;

#define MAX_SHADERS 1024
static Shader *g_vshaders[MAX_SHADERS];
static Shader *g_pshaders[MAX_SHADERS];
#define MAX_BLOCKS 256
static DevState *g_blocks[MAX_BLOCKS];

static Device *g_dev;

/* ------------------------------------------------------------------ helpers */

static void ident(float *m) { memset(m, 0, 64); m[0] = m[5] = m[10] = m[15] = 1; }

static void mul44(const float *a, const float *b, float *o) {   /* row vectors: o = a * b */
    float r[16];
    for (int i = 0; i < 4; i++)
        for (int j = 0; j < 4; j++) r[i * 4 + j] = a[i * 4] * b[j] + a[i * 4 + 1] * b[4 + j] + a[i * 4 + 2] * b[8 + j] + a[i * 4 + 3] * b[12 + j];
    memcpy(o, r, 64);
}

static void xform4(const float *v, const float *m, float *o) {
    for (int j = 0; j < 4; j++) o[j] = v[0] * m[j] + v[1] * m[4 + j] + v[2] * m[8 + j] + v[3] * m[12 + j];
}

static void color_f(uint32_t c, float o[4]) {
    o[0] = ((c >> 16) & 255) / 255.0f; o[1] = ((c >> 8) & 255) / 255.0f; o[2] = (c & 255) / 255.0f; o[3] = (c >> 24) / 255.0f;
}

static float rf(uint32_t a) { return RF32(a); }

/* ------------------------------------------------------------------ texture decoding */

static uint32_t expand565(uint16_t v) {
    uint32_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
    return (r << 3 | r >> 2) << 16 | (g << 2 | g >> 4) << 8 | (b << 3 | b >> 2);
}

static void dxt_block(uint32_t fmt, uint32_t src, uint32_t out[16]) {
    uint32_t cb = fmt == FMT_DXT1 ? src : src + 8;
    uint16_t c0 = R16(cb), c1 = R16(cb + 2);
    uint32_t bits = R32(cb + 4);
    uint32_t col[4];
    col[0] = expand565(c0);
    col[1] = expand565(c1);
    int r0 = (int)(col[0] >> 16) & 255, g0 = (int)(col[0] >> 8) & 255, b0 = (int)col[0] & 255;
    int r1 = (int)(col[1] >> 16) & 255, g1 = (int)(col[1] >> 8) & 255, b1 = (int)col[1] & 255;
    int transparent = 0;
    if (c0 > c1 || fmt != FMT_DXT1) {
        col[2] = (uint32_t)((2 * r0 + r1) / 3) << 16 | (uint32_t)((2 * g0 + g1) / 3) << 8 | (uint32_t)((2 * b0 + b1) / 3);
        col[3] = (uint32_t)((r0 + 2 * r1) / 3) << 16 | (uint32_t)((g0 + 2 * g1) / 3) << 8 | (uint32_t)((b0 + 2 * b1) / 3);
    } else {
        col[2] = (uint32_t)((r0 + r1) / 2) << 16 | (uint32_t)((g0 + g1) / 2) << 8 | (uint32_t)((b0 + b1) / 2);
        col[3] = 0;
        transparent = 1;
    }
    uint8_t alpha[16];
    if (fmt == FMT_DXT2 || fmt == FMT_DXT3) {
        uint64_t a = R64(src);
        for (int i = 0; i < 16; i++) alpha[i] = (uint8_t)(((a >> (4 * i)) & 15) * 17);
    } else if (fmt == FMT_DXT4 || fmt == FMT_DXT5) {
        uint8_t a0 = R8(src), a1 = R8(src + 1);
        uint64_t ab = 0;
        for (int i = 0; i < 6; i++) ab |= (uint64_t)R8(src + 2 + (uint32_t)i) << (8 * i);
        uint8_t pal[8];
        pal[0] = a0; pal[1] = a1;
        if (a0 > a1) for (int i = 1; i < 7; i++) pal[i + 1] = (uint8_t)(((7 - i) * a0 + i * a1) / 7);
        else { for (int i = 1; i < 5; i++) pal[i + 1] = (uint8_t)(((5 - i) * a0 + i * a1) / 5); pal[6] = 0; pal[7] = 255; }
        for (int i = 0; i < 16; i++) alpha[i] = pal[(ab >> (3 * i)) & 7];
    } else {
        for (int i = 0; i < 16; i++) alpha[i] = 255;
    }
    for (int i = 0; i < 16; i++) {
        int idx = (int)((bits >> (2 * i)) & 3);
        uint32_t a = transparent && idx == 3 ? 0 : alpha[i];
        out[i] = a << 24 | col[idx];
    }
}

static uint32_t texel_argb(uint32_t fmt, uint32_t a, const uint32_t *pal) {
    switch (fmt) {
    case FMT_A8R8G8B8: return R32(a);
    case FMT_X8R8G8B8: return R32(a) | 0xff000000u;
    case FMT_R8G8B8: return 0xff000000u | R8(a) | (uint32_t)R8(a + 1) << 8 | (uint32_t)R8(a + 2) << 16;
    case FMT_A8: return (uint32_t)R8(a) << 24 | 0xffffffu;
    case FMT_L8: { uint32_t l = R8(a); return 0xff000000u | l * 0x010101u; }
    case FMT_A8L8: { uint16_t v = R16(a); return (uint32_t)(v >> 8) << 24 | (v & 255u) * 0x010101u; }
    case FMT_A4L4: { uint8_t v = R8(a); return (uint32_t)((v >> 4) * 17) << 24 | (uint32_t)((v & 15) * 17) * 0x010101u; }
    case FMT_P8: return pal ? pal[R8(a)] : 0xff000000u | R8(a) * 0x010101u;
    case FMT_X4R4G4B4: return r_read_argb(a, 26) | 0xff000000u;
    default: return r_read_argb(a, (int)fmt);
    }
}

static uint32_t g_texture_generation;

static void decode_texture(Device *d, Res *t) {
    if (!t->dirty && t->decoded.levels && t->palette == d->current_palette) return;
    for (int l = 0; l < t->levels; l++) {
        D3DSurf *s = &t->sub[0][l]->surf;
        r_surface_read(s->mem);
        size_t n = (size_t)s->w * s->h;
        if (!t->decoded.level[l] || t->decoded.lw[l] != (int)s->w || t->decoded.lh[l] != (int)s->h) {
            free(t->decoded.level[l]);
            t->decoded.level[l] = malloc(n * 4);
        }
        uint32_t *out = t->decoded.level[l];
        t->decoded.lw[l] = (int)s->w;
        t->decoded.lh[l] = (int)s->h;
        if (is_dxt(s->format)) {
            uint32_t block_bytes = s->format == FMT_DXT1 ? 8 : 16;
            uint32_t bw = (s->w + 3) / 4, bh = (s->h + 3) / 4;
            for (uint32_t by = 0; by < bh; by++)
                for (uint32_t bx = 0; bx < bw; bx++) {
                    uint32_t px[16];
                    dxt_block(s->format, s->mem + (by * bw + bx) * block_bytes, px);
                    for (uint32_t y = 0; y < 4; y++)
                        for (uint32_t x = 0; x < 4; x++) {
                            uint32_t X = bx * 4 + x, Y = by * 4 + y;
                            if (X < s->w && Y < s->h) out[Y * s->w + X] = px[y * 4 + x];
                        }
                }
        } else {
            uint32_t bpp = (uint32_t)fmt_bytes(s->format);
            const uint32_t *pal = s->format == FMT_P8 ? d->palettes[d->current_palette & 255] : NULL;
            for (uint32_t y = 0; y < s->h; y++)
                for (uint32_t x = 0; x < s->w; x++) out[y * s->w + x] = texel_argb(s->format, s->mem + y * s->pitch + x * bpp, pal);
        }
    }
    t->decoded.levels = t->levels;
    t->decoded.w = t->decoded.lw[0];
    t->decoded.h = t->decoded.lh[0];
    t->decoded.generation = ++g_texture_generation;
    t->dirty = 0;
    t->palette = d->current_palette;
}

/* ------------------------------------------------------------------ resource creation */

static uint32_t surf_size(uint32_t w, uint32_t h, uint32_t fmt, uint32_t *pitch) {
    if (is_dxt(fmt)) {
        uint32_t bw = (w + 3) / 4, bh = (h + 3) / 4, bb = fmt == FMT_DXT1 ? 8 : 16;
        *pitch = bw * bb;
        return bw * bh * bb;
    }
    *pitch = (w * (uint32_t)fmt_bytes(fmt) + 3) & ~3u;
    return *pitch * h;
}

static Res *res_new(int kind, uint32_t vt) {
    Res *r = calloc(1, sizeof *r);
    r->refs = 1;
    r->kind = kind;
    r->obj = com_object(vt, r);
    return r;
}

static Res *surface_new(uint32_t w, uint32_t h, uint32_t fmt, uint32_t usage, uint32_t pool) {
    Res *r = res_new(RT_SURFACE, g_vt_surf);
    if (w == 0) w = 1;
    if (h == 0) h = 1;
    r->surf.w = w;
    r->surf.h = h;
    r->surf.format = fmt;
    r->surf.usage = usage;
    r->surf.pool = pool;
    r->format = fmt;
    uint32_t size = surf_size(w, h, fmt, &r->surf.pitch);
    r->surf.mem = heap_alloc(size, 1);
    if (is_depth(fmt)) {
        r->surf.depth = malloc(sizeof(float) * w * h);
        for (uint32_t i = 0; i < w * h; i++) r->surf.depth[i] = 1.0f;
        r->surf.stencil = calloc((size_t)w * h, 1);
    }
    return r;
}

static void res_release(Res *r);

static void res_free(Res *r) {
    for (int f = 0; f < 6; f++)
        for (int l = 0; l < 16; l++) if (r->sub[f][l]) { r->sub[f][l]->surf.container = NULL; res_release(r->sub[f][l]); }
    for (int l = 0; l < 16; l++) free(r->decoded.level[l]);
    if (r->surf.mem) heap_free(r->surf.mem);
    free(r->surf.depth);
    free(r->surf.stencil);
    if (r->mem) heap_free(r->mem);
    com_object_free(r->obj);
    free(r);
}

static void res_release(Res *r) {
    if (r && --r->refs <= 0) res_free(r);
}

static Res *res(uint32_t obj) { return com_host(obj); }

/* ------------------------------------------------------------------ IDirect3DResource8 common */

static void r_QueryInterface(Cpu *c) { Res *r = res(ARG(0)); if (r) r->refs++; W32(ARG(2), ARG(0)); RET(3, S_OK); }
static void r_AddRef(Cpu *c) { Res *r = res(ARG(0)); RET(1, r ? (uint32_t)++r->refs : 0); }

static void r_Release(Cpu *c) {
    Res *r = res(ARG(0));
    if (!r) RET(1, 0);
    /* a texture level lives as long as its texture */
    if (r->surf.container) { r->surf.container->refs--; RET(1, (uint32_t)(r->surf.container->refs < 0 ? 0 : r->surf.container->refs)); }
    int left = r->refs - 1;
    res_release(r);
    RET(1, (uint32_t)(left < 0 ? 0 : left));
}

static void r_GetDevice(Cpu *c) { if (g_dev) { g_dev->refs++; W32(ARG(1), g_dev->obj); } RET(2, D3D_OK); }
static void r_SetPrivateData(Cpu *c) { RET(5, D3D_OK); }
static void r_GetPrivateData(Cpu *c) { RET(4, D3DERR_NOTFOUND); }
static void r_FreePrivateData(Cpu *c) { RET(2, D3D_OK); }
static void r_SetPriority(Cpu *c) { RET(2, 0); }
static void r_GetPriority(Cpu *c) { RET(1, 0); }
static void r_PreLoad(Cpu *c) { RET(1, 0); }
static void r_GetType(Cpu *c) { Res *r = res(ARG(0)); RET(1, r ? (uint32_t)r->kind : 0); }

/* ------------------------------------------------------------------ surfaces */

static void write_surface_desc(D3DSurf *s, uint32_t p, uint32_t size) {
    W32(p, s->format);
    W32(p + 4, RT_SURFACE);
    W32(p + 8, s->usage);
    W32(p + 12, s->pool);
    W32(p + 16, size);
    W32(p + 20, 0);
    W32(p + 24, s->w);
    W32(p + 28, s->h);
}

static void s_GetContainer(Cpu *c) {
    Res *r = res(ARG(0));
    if (!r || !r->surf.container) RET(3, E_NOINTERFACE);
    r->surf.container->refs++;
    W32(ARG(2), r->surf.container->obj);
    RET(3, D3D_OK);
}

static void s_GetDesc(Cpu *c) {
    Res *r = res(ARG(0));
    if (!r) RET(2, D3DERR_INVALIDCALL);
    uint32_t pitch;
    write_surface_desc(&r->surf, ARG(1), surf_size(r->surf.w, r->surf.h, r->surf.format, &pitch));
    RET(2, D3D_OK);
}

static void lock_surface(D3DSurf *s, uint32_t out, uint32_t rect) {
    r_surface_read(s->mem);
    uint32_t off = 0;
    if (rect) {
        uint32_t l = R32(rect), t = R32(rect + 4);
        if (is_dxt(s->format)) off = (t / 4) * s->pitch + (l / 4) * (s->format == FMT_DXT1 ? 8 : 16);
        else off = t * s->pitch + l * (uint32_t)fmt_bytes(s->format);
    }
    W32(out, s->pitch);
    W32(out + 4, s->mem + off);
}

static void s_LockRect(Cpu *c) {
    Res *r = res(ARG(0));
    if (!r) RET(4, D3DERR_INVALIDCALL);
    lock_surface(&r->surf, ARG(1), ARG(2));
    if (r->surf.container) r->surf.container->dirty = 1;
    RET(4, D3D_OK);
}

static void s_UnlockRect(Cpu *c) {
    Res *r = res(ARG(0));
    if (r) r_surface_written(r->surf.mem);
    if (r && r->surf.container) r->surf.container->dirty = 1;
    RET(1, D3D_OK);
}

/* ------------------------------------------------------------------ textures */

static void t_SetLOD(Cpu *c) { RET(2, 0); }
static void t_GetLOD(Cpu *c) { RET(1, 0); }
static void t_GetLevelCount(Cpu *c) { Res *r = res(ARG(0)); RET(1, r ? (uint32_t)r->levels : 0); }

static void t_GetLevelDesc(Cpu *c) {
    Res *r = res(ARG(0));
    uint32_t l = ARG(1);
    if (!r || l >= (uint32_t)r->levels) RET(3, D3DERR_INVALIDCALL);
    D3DSurf *s = &r->sub[0][l]->surf;
    uint32_t pitch;
    write_surface_desc(s, ARG(2), surf_size(s->w, s->h, s->format, &pitch));
    RET(3, D3D_OK);
}

static void t_GetSurfaceLevel(Cpu *c) {
    Res *r = res(ARG(0));
    uint32_t l = ARG(1);
    if (!r || l >= (uint32_t)r->levels) RET(3, D3DERR_INVALIDCALL);
    r->refs++;
    W32(ARG(2), r->sub[0][l]->obj);
    RET(3, D3D_OK);
}

static void t_LockRect(Cpu *c) {
    Res *r = res(ARG(0));
    uint32_t l = ARG(1);
    if (!r || l >= (uint32_t)r->levels) RET(5, D3DERR_INVALIDCALL);
    lock_surface(&r->sub[0][l]->surf, ARG(2), ARG(3));
    r->dirty = 1;
    RET(5, D3D_OK);
}

static void t_UnlockRect(Cpu *c) {
    Res *r = res(ARG(0));
    if (r) { r->dirty = 1; if (ARG(1) < (uint32_t)r->levels) r_surface_written(r->sub[0][ARG(1)]->surf.mem); }
    RET(2, D3D_OK);
}
static void t_AddDirtyRect(Cpu *c) { Res *r = res(ARG(0)); if (r) r->dirty = 1; RET(2, D3D_OK); }

static void cube_GetLevelDesc(Cpu *c) { t_GetLevelDesc(c); }

static void cube_GetCubeMapSurface(Cpu *c) {
    Res *r = res(ARG(0));
    uint32_t face = ARG(1), l = ARG(2);
    if (!r || face >= 6 || l >= (uint32_t)r->levels) RET(4, D3DERR_INVALIDCALL);
    r->refs++;
    W32(ARG(3), r->sub[face][l]->obj);
    RET(4, D3D_OK);
}

static void cube_LockRect(Cpu *c) {
    Res *r = res(ARG(0));
    uint32_t face = ARG(1), l = ARG(2);
    if (!r || face >= 6 || l >= (uint32_t)r->levels) RET(6, D3DERR_INVALIDCALL);
    lock_surface(&r->sub[face][l]->surf, ARG(3), ARG(4));
    r->dirty = 1;
    RET(6, D3D_OK);
}

static void cube_UnlockRect(Cpu *c) { Res *r = res(ARG(0)); if (r) r->dirty = 1; RET(3, D3D_OK); }
static void cube_AddDirtyRect(Cpu *c) { RET(3, D3D_OK); }

static Res *texture_new(uint32_t w, uint32_t h, uint32_t levels, uint32_t usage, uint32_t fmt, uint32_t pool, int faces) {
    Res *t = res_new(faces == 6 ? RT_CUBETEXTURE : RT_TEXTURE, faces == 6 ? g_vt_cube : g_vt_tex);
    uint32_t maxl = 1;
    for (uint32_t s = w > h ? w : h; s > 1; s >>= 1) maxl++;
    if (levels == 0 || levels > maxl) levels = maxl;
    if (levels > 16) levels = 16;
    t->levels = (int)levels;
    t->faces = faces;
    t->format = fmt;
    t->usage = usage;
    t->pool = pool;
    for (int f = 0; f < faces; f++)
        for (uint32_t l = 0; l < levels; l++) {
            uint32_t lw = w >> l, lh = h >> l;
            Res *s = surface_new(lw ? lw : 1, lh ? lh : 1, fmt, usage, pool);
            s->surf.container = t;
            s->surf.level = (int)l;
            t->sub[f][l] = s;
        }
    t->dirty = 1;
    return t;
}

/* ------------------------------------------------------------------ vertex and index buffers */

static void b_Lock(Cpu *c) {
    Res *r = res(ARG(0));
    if (!r) RET(5, D3DERR_INVALIDCALL);
    W32(ARG(3), r->mem + ARG(1));
    RET(5, D3D_OK);
}

static void b_Unlock(Cpu *c) { RET(1, D3D_OK); }

static void vb_GetDesc(Cpu *c) {
    Res *r = res(ARG(0));
    uint32_t p = ARG(1);
    W32(p, 100); W32(p + 4, RT_VERTEXBUFFER); W32(p + 8, r ? r->usage : 0); W32(p + 12, r ? r->pool : 0);
    W32(p + 16, r ? r->size : 0); W32(p + 20, r ? r->fvf : 0);
    RET(2, D3D_OK);
}

static void ib_GetDesc(Cpu *c) {
    Res *r = res(ARG(0));
    uint32_t p = ARG(1);
    W32(p, r ? r->format : FMT_INDEX16); W32(p + 4, RT_INDEXBUFFER); W32(p + 8, r ? r->usage : 0);
    W32(p + 12, r ? r->pool : 0); W32(p + 16, r ? r->size : 0);
    RET(2, D3D_OK);
}

/* ------------------------------------------------------------------ default state */

static void default_state(DevState *s, int autodepth) {
    memset(s, 0, sizeof *s);
    s->rs[7] = autodepth ? 1 : 0;   /* ZENABLE */
    s->rs[8] = 3;                   /* FILLMODE solid */
    s->rs[9] = 2;                   /* SHADEMODE gouraud */
    s->rs[14] = 1;                  /* ZWRITEENABLE */
    s->rs[16] = 1;                  /* LASTPIXEL */
    s->rs[19] = 2;                  /* SRCBLEND one */
    s->rs[20] = 1;                  /* DESTBLEND zero */
    s->rs[22] = 3;                  /* CULLMODE ccw */
    s->rs[23] = 4;                  /* ZFUNC lessequal */
    s->rs[25] = 8;                  /* ALPHAFUNC always */
    s->rs[53] = s->rs[54] = s->rs[55] = 1;   /* STENCILFAIL, STENCILZFAIL, STENCILPASS keep */
    s->rs[56] = 8;                  /* STENCILFUNC always */
    s->rs[58] = s->rs[59] = 0xffffffffu;     /* STENCILMASK, STENCILWRITEMASK */
    s->rs[37] = 0x3f800000u;        /* FOGEND 1.0 */
    s->rs[38] = 0x3f800000u;        /* FOGDENSITY 1.0 */
    s->rs[60] = 0xffffffffu;        /* TEXTUREFACTOR */
    s->rs[136] = 1;                 /* CLIPPING */
    s->rs[137] = 1;                 /* LIGHTING */
    s->rs[141] = 1;                 /* COLORVERTEX */
    s->rs[145] = 1;                 /* DIFFUSEMATERIALSOURCE color1 */
    s->rs[146] = 2;                 /* SPECULARMATERIALSOURCE color2 */
    s->rs[154] = 0x3f800000u;       /* POINTSIZE 1.0 */
    s->rs[168] = 0xf;               /* COLORWRITEENABLE */
    s->rs[171] = 1;                 /* BLENDOP add */
    for (int i = 0; i < 8; i++) {
        s->tss[i][1] = i == 0 ? 4 : 1;    /* COLOROP */
        s->tss[i][2] = 2;                 /* COLORARG1 texture */
        s->tss[i][3] = 1;                 /* COLORARG2 current */
        s->tss[i][4] = i == 0 ? 2 : 1;    /* ALPHAOP */
        s->tss[i][5] = 2;
        s->tss[i][6] = 1;
        s->tss[i][11] = (uint32_t)i;      /* TEXCOORDINDEX */
        s->tss[i][13] = 1;                /* ADDRESSU wrap */
        s->tss[i][14] = 1;
        s->tss[i][16] = 1;                /* MAGFILTER point */
        s->tss[i][17] = 1;
        s->tss[i][18] = 0;
        s->tss[i][26] = 1;                /* COLORARG0 current */
        s->tss[i][27] = 1;
        s->tss[i][28] = 1;                /* RESULTARG current */
        ident(s->texm[i]);
    }
    for (int i = 0; i < 4; i++) ident(s->world[i]);
    ident(s->view);
    ident(s->proj);
}

/* ------------------------------------------------------------------ vertex processing */

typedef struct Fvf {
    int pos;           /* 0 none, 3 xyz, 4 xyzrhw */
    int betas, normal, psize, diffuse, specular, ntex;
    int texsize[8];
    int off_normal, off_psize, off_diffuse, off_specular, off_tex[8];
    int size;
} Fvf;

static void fvf_layout(uint32_t fvf, Fvf *f) {
    memset(f, 0, sizeof *f);
    int o = 0;
    switch (fvf & 0xe) {
    case 0x2: f->pos = 3; o = 12; break;
    case 0x4: f->pos = 4; o = 16; break;
    case 0x6: case 0x8: case 0xa: case 0xc: case 0xe:
        f->pos = 3; f->betas = (int)(((fvf & 0xe) - 4) / 2); o = 12 + 4 * f->betas; break;
    }
    if (fvf & 0x10) { f->normal = 1; f->off_normal = o; o += 12; }
    if (fvf & 0x20) { f->psize = 1; f->off_psize = o; o += 4; }
    if (fvf & 0x40) { f->diffuse = 1; f->off_diffuse = o; o += 4; }
    if (fvf & 0x80) { f->specular = 1; f->off_specular = o; o += 4; }
    f->ntex = (int)((fvf >> 8) & 0xf);
    for (int i = 0; i < f->ntex && i < 8; i++) {
        static const int sizes[4] = { 2, 3, 4, 1 };
        f->texsize[i] = sizes[(fvf >> (16 + 2 * i)) & 3];
        f->off_tex[i] = o;
        o += 4 * f->texsize[i];
    }
    f->size = o;
}

/* A vertex in clip space with its attributes, before the perspective divide. */
typedef struct CVertex {
    float clip[4];
    int pretransformed;          /* XYZRHW: clip holds screen x, y, z, rhw */
    RVertex v;
} CVertex;

static float rs_f(Device *d, int i) { float f; memcpy(&f, &d->st.rs[i], 4); return f; }

static void light_vertex(Device *d, const float *pos_world, const float *n_world, const float *vdiff, const float *vspec,
                         int has_diff, int has_spec, float out_d[4], float out_s[4]) {
    DevState *s = &d->st;
    const float *mat = (const float *)d->st.material;    /* diffuse, ambient, specular, emissive, power */
    float md[4], ma[4], ms[4], me[4];
    memcpy(md, mat, 16); memcpy(ma, mat + 4, 16); memcpy(ms, mat + 8, 16); memcpy(me, mat + 12, 16);
    int colorvertex = s->rs[141];
    if (colorvertex) {
        if (s->rs[145] == 1 && has_diff) memcpy(md, vdiff, 16);
        if (s->rs[145] == 2 && has_spec) memcpy(md, vspec, 16);
        if (s->rs[147] == 1 && has_diff) memcpy(ma, vdiff, 16);
        if (s->rs[148] == 1 && has_diff) memcpy(me, vdiff, 16);
        if (s->rs[146] == 2 && has_spec) memcpy(ms, vspec, 16);
    }
    float amb[4];
    color_f(s->rs[139], amb);
    float acc[3], spec[3] = { 0, 0, 0 };
    for (int k = 0; k < 3; k++) acc[k] = me[k] + ma[k] * amb[k];
    float n[3] = { n_world[0], n_world[1], n_world[2] };
    float nl = sqrtf(n[0] * n[0] + n[1] * n[1] + n[2] * n[2]);
    if (nl > 0) for (int k = 0; k < 3; k++) n[k] /= nl;
    for (int i = 0; i < 16; i++) {
        if (!s->lights[i].enabled) continue;
        const float *L = (const float *)s->lights[i].raw;
        uint32_t type;
        memcpy(&type, s->lights[i].raw, 4);
        const float *ldiff = L + 1, *lspec = L + 5, *lamb = L + 9, *lpos = L + 13, *ldir = L + 16;
        float range = L[19], att0 = L[21], att1 = L[22], att2 = L[23];
        float dir[3], atten = 1;
        if (type == 3) { dir[0] = -ldir[0]; dir[1] = -ldir[1]; dir[2] = -ldir[2]; }
        else {
            for (int k = 0; k < 3; k++) dir[k] = lpos[k] - pos_world[k];
            float dist = sqrtf(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
            if (range > 0 && dist > range) continue;
            if (dist > 0) for (int k = 0; k < 3; k++) dir[k] /= dist;
            float den = att0 + att1 * dist + att2 * dist * dist;
            atten = den > 0 ? 1.0f / den : 1.0f;
        }
        float dl = sqrtf(dir[0] * dir[0] + dir[1] * dir[1] + dir[2] * dir[2]);
        if (dl > 0) for (int k = 0; k < 3; k++) dir[k] /= dl;
        float ndl = n[0] * dir[0] + n[1] * dir[1] + n[2] * dir[2];
        for (int k = 0; k < 3; k++) acc[k] += atten * (lamb[k] * ma[k] + (ndl > 0 ? ndl * ldiff[k] * md[k] : 0));
        if (s->rs[29] && ndl > 0) {
            float h[3] = { dir[0], dir[1], dir[2] + 1 };
            float hl = sqrtf(h[0] * h[0] + h[1] * h[1] + h[2] * h[2]);
            float ndh = hl > 0 ? (n[0] * h[0] + n[1] * h[1] + n[2] * h[2]) / hl : 0;
            float p = ndh > 0 ? powf(ndh, mat[16]) : 0;
            for (int k = 0; k < 3; k++) spec[k] += atten * p * lspec[k] * ms[k];
        }
    }
    for (int k = 0; k < 3; k++) { out_d[k] = acc[k] > 1 ? 1 : acc[k]; out_s[k] = spec[k] > 1 ? 1 : spec[k]; }
    out_d[3] = md[3];
    out_s[3] = 0;
}

static void fetch_ff(Device *d, uint32_t addr, const Fvf *f, const float *wvp, const float *wv, CVertex *cv) {
    DevState *s = &d->st;
    memset(cv, 0, sizeof *cv);
    float p[4] = { rf(addr), rf(addr + 4), rf(addr + 8), 1 };
    float vd[4] = { 1, 1, 1, 1 }, vs[4] = { 0, 0, 0, 0 };
    if (f->diffuse) color_f(R32(addr + (uint32_t)f->off_diffuse), vd);
    if (f->specular) color_f(R32(addr + (uint32_t)f->off_specular), vs);
    if (f->pos == 4) {
        cv->pretransformed = 1;
        cv->clip[0] = p[0]; cv->clip[1] = p[1]; cv->clip[2] = p[2];
        cv->clip[3] = rf(addr + 12);
        memcpy(cv->v.diffuse, vd, 16);
        memcpy(cv->v.specular, vs, 16);
    } else {
        xform4(p, wvp, cv->clip);
        if (s->rs[137] && f->normal) {
            float pw[4], nw[4];
            xform4(p, s->world[0], pw);
            float n[4] = { rf(addr + (uint32_t)f->off_normal), rf(addr + (uint32_t)f->off_normal + 4),
                           rf(addr + (uint32_t)f->off_normal + 8), 0 };
            xform4(n, s->world[0], nw);
            light_vertex(d, pw, nw, vd, vs, f->diffuse, f->specular, cv->v.diffuse, cv->v.specular);
        } else if (s->rs[137] && !f->diffuse) {
            const float *mat = (const float *)d->st.material;
            float amb[4];
            color_f(s->rs[139], amb);
            for (int k = 0; k < 3; k++) cv->v.diffuse[k] = fminf(1, mat[12 + k] + mat[4 + k] * amb[k]);
            cv->v.diffuse[3] = mat[3];
        } else {
            memcpy(cv->v.diffuse, vd, 16);
            memcpy(cv->v.specular, vs, 16);
        }
        if (s->rs[28]) {   /* fog from view-space depth */
            float pv[4];
            xform4(p, wv, pv);
            float start = rs_f(d, 36), end = rs_f(d, 37);
            cv->v.fog = end != start ? (end - pv[2]) / (end - start) : 1;
        }
    }
    for (int st = 0; st < 8; st++) {
        int idx = (int)(s->tss[st][11] & 0xffff);
        float t[4] = { 0, 0, 0, 1 };
        if (idx < f->ntex) for (int k = 0; k < f->texsize[idx]; k++) t[k] = rf(addr + (uint32_t)f->off_tex[idx] + 4u * (uint32_t)k);
        uint32_t ttf = s->tss[st][24];
        if (ttf & 7) {
            float o[4];
            float in[4] = { t[0], t[1], f->texsize[idx < 8 ? idx : 0] >= 3 ? t[2] : 1, 1 };
            xform4(in, s->texm[st], o);
            if (ttf & 256) { float w = o[(ttf & 7) - 1]; if (w) for (int k = 0; k < 4; k++) o[k] /= w; }   /* PROJECTED */
            memcpy(t, o, 16);
        }
        memcpy(cv->v.tex[st], t, 16);
    }
}

static float decl_value(uint32_t a, int type, float out[4]) {
    out[0] = out[1] = out[2] = 0; out[3] = 1;
    switch (type) {
    case 0: out[0] = rf(a); break;
    case 1: out[0] = rf(a); out[1] = rf(a + 4); break;
    case 2: out[0] = rf(a); out[1] = rf(a + 4); out[2] = rf(a + 8); break;
    case 3: out[0] = rf(a); out[1] = rf(a + 4); out[2] = rf(a + 8); out[3] = rf(a + 12); break;
    case 4: { uint32_t col = R32(a); color_f(col, out); break; }   /* D3DCOLOR: r, g, b, a */
    case 5: for (int k = 0; k < 4; k++) out[k] = (float)R8(a + (uint32_t)k); break;
    case 6: out[0] = (float)(int16_t)R16(a); out[1] = (float)(int16_t)R16(a + 2); break;
    case 7: for (int k = 0; k < 4; k++) out[k] = (float)(int16_t)R16(a + 2u * (uint32_t)k); break;
    }
    return out[0];
}

static void fetch_vs(Device *d, const Shader *sh, uint32_t index, CVertex *cv) {
    DevState *s = &d->st;
    float in[16][4];
    memset(in, 0, sizeof in);
    for (int r = 0; r < 16; r++) in[r][3] = 1;
    for (int i = 0; i < sh->input_count; i++) {
        int st = sh->inputs[i].stream;
        if (!s->stream[st].vb) continue;
        uint32_t a = s->stream[st].vb->mem + (index + s->base_vertex) * s->stream[st].stride + (uint32_t)sh->inputs[i].offset;
        decl_value(a, sh->inputs[i].type, in[sh->inputs[i].reg & 15]);
    }
    float consts[96][4];
    memcpy(consts, s->vsc, sizeof consts);
    for (int k = 0; k < 96; k++) if (sh->has_decl_const[k]) memcpy(consts[k], sh->decl_consts[k], 16);
    VSOut o;
    vs_run(sh, (const float (*)[4])consts, (const float (*)[4])in, &o);
    memset(cv, 0, sizeof *cv);
    memcpy(cv->clip, o.pos, 16);
    for (int k = 0; k < 4; k++) {
        cv->v.diffuse[k] = o.d0[k] < 0 ? 0 : o.d0[k] > 1 ? 1 : o.d0[k];
        cv->v.specular[k] = o.d1[k] < 0 ? 0 : o.d1[k] > 1 ? 1 : o.d1[k];
    }
    for (int t = 0; t < 8; t++) memcpy(cv->v.tex[t], o.t[t], 16);
    cv->v.fog = o.fog;
}

static void to_screen(Device *d, const CVertex *cv, RVertex *out) {
    *out = cv->v;
    if (cv->pretransformed) {
        out->x = cv->clip[0]; out->y = cv->clip[1]; out->z = cv->clip[2];
        out->rhw = cv->clip[3] != 0 ? cv->clip[3] : 1;
        return;
    }
    uint32_t X, Y, W, H;
    float minz, maxz;
    memcpy(&X, d->st.vp_raw, 4); memcpy(&Y, d->st.vp_raw + 4, 4);
    memcpy(&W, d->st.vp_raw + 8, 4); memcpy(&H, d->st.vp_raw + 12, 4);
    memcpy(&minz, d->st.vp_raw + 16, 4); memcpy(&maxz, d->st.vp_raw + 20, 4);
    float w = cv->clip[3];
    float iw = w != 0 ? 1.0f / w : 1.0f;
    out->x = (float)X + (1 + cv->clip[0] * iw) * (float)W * 0.5f;
    out->y = (float)Y + (1 - cv->clip[1] * iw) * (float)H * 0.5f;
    out->z = minz + cv->clip[2] * iw * (maxz - minz);
    out->rhw = iw;
}

/* Clips a triangle against the near plane (z >= 0 in clip space); up to two triangles. */
static void lerp_cv(const CVertex *a, const CVertex *b, float t, CVertex *o) {
    for (int k = 0; k < 4; k++) o->clip[k] = a->clip[k] + (b->clip[k] - a->clip[k]) * t;
    o->pretransformed = 0;
    const float *pa = (const float *)&a->v, *pb = (const float *)&b->v;
    float *po = (float *)&o->v;
    for (size_t k = 0; k < sizeof(RVertex) / sizeof(float); k++) po[k] = pa[k] + (pb[k] - pa[k]) * t;
}

static RState g_rstate;
static RTarget g_rtarget;
static PSContext g_psctx;

static void emit(Device *d, const CVertex *a, const CVertex *b, const CVertex *c) {
    RVertex ra, rb, rc;
    to_screen(d, a, &ra);
    to_screen(d, b, &rb);
    to_screen(d, c, &rc);
    r_triangle(&g_rtarget, &g_rstate, &ra, &rb, &rc);
}

static void triangle(Device *d, const CVertex *v0, const CVertex *v1, const CVertex *v2) {
    if (v0->pretransformed) { emit(d, v0, v1, v2); return; }
    const CVertex *in[3] = { v0, v1, v2 };
    int inside[3];
    int n_in = 0;
    for (int i = 0; i < 3; i++) { inside[i] = in[i]->clip[2] >= 0 && in[i]->clip[3] > 1e-6f; n_in += inside[i]; }
    if (n_in == 3) { emit(d, v0, v1, v2); return; }
    if (n_in == 0) return;
    CVertex poly[4];
    int np = 0;
    for (int i = 0; i < 3; i++) {
        const CVertex *a = in[i], *b = in[(i + 1) % 3];
        int ia = inside[i], ib = inside[(i + 1) % 3];
        if (ia) poly[np++] = *a;
        if (ia != ib) {
            float t = a->clip[2] / (a->clip[2] - b->clip[2]);
            lerp_cv(a, b, t, &poly[np++]);
        }
    }
    for (int i = 1; i + 1 < np; i++) emit(d, &poly[0], &poly[i], &poly[i + 1]);
}

static void setup_raster(Device *d) {
    DevState *s = &d->st;
    Res *rt = d->target ? d->target : d->back;
    if (rt->surf.container) rt->surf.container->dirty = 1;
    g_rtarget.color_addr = rt->surf.mem;
    g_rtarget.w = (int)rt->surf.w;
    g_rtarget.h = (int)rt->surf.h;
    g_rtarget.pitch = (int)rt->surf.pitch;
    g_rtarget.format = (int)rt->surf.format;
    Res *zs = d->zs;
    g_rtarget.depth = zs && zs->surf.w == rt->surf.w && zs->surf.h == rt->surf.h ? zs->surf.depth : NULL;
    g_rtarget.stencil = g_rtarget.depth ? zs->surf.stencil : NULL;
    uint32_t X, Y, W, H;
    memcpy(&X, s->vp_raw, 4); memcpy(&Y, s->vp_raw + 4, 4); memcpy(&W, s->vp_raw + 8, 4); memcpy(&H, s->vp_raw + 12, 4);
    g_rtarget.vx = (int)X; g_rtarget.vy = (int)Y; g_rtarget.vw = (int)W; g_rtarget.vh = (int)H;
    RState *r = &g_rstate;
    memset(r, 0, sizeof *r);
    r->zenable = s->rs[7] != 0 && g_rtarget.depth;
    r->zwrite = s->rs[14] != 0;
    r->zfunc = (int)s->rs[23];
    r->stencil = s->rs[52] != 0 && g_rtarget.stencil;
    r->stencil_fail = (int)s->rs[53];
    r->stencil_zfail = (int)s->rs[54];
    r->stencil_pass = (int)s->rs[55];
    r->stencil_func = (int)s->rs[56];
    r->stencil_ref = s->rs[57];
    r->stencil_mask = s->rs[58];
    r->stencil_writemask = s->rs[59];
    r->alphablend = s->rs[27] != 0;
    r->srcblend = (int)s->rs[19];
    r->destblend = (int)s->rs[20];
    r->blendop = (int)s->rs[171];
    r->alphatest = s->rs[15] != 0;
    r->alpharef = (int)(s->rs[24] & 0xff);
    r->alphafunc = (int)s->rs[25];
    r->cull = (int)s->rs[22];
    r->shade_flat = s->rs[9] == 1;
    r->specular = s->rs[29] != 0;
    r->fog = s->rs[28] != 0;
    color_f(s->rs[34], r->fog_color);
    r->fill_wireframe = s->rs[8] == 2;
    r->tfactor = s->rs[60];
    r->color_write_mask = s->rs[168] & 0xf;
    for (int i = 0; i < 8; i++) {
        RStage *st = &r->stage[i];
        st->colorop = (int)s->tss[i][1];
        st->colorarg1 = (int)s->tss[i][2];
        st->colorarg2 = (int)s->tss[i][3];
        st->alphaop = (int)s->tss[i][4];
        st->alphaarg1 = (int)s->tss[i][5];
        st->alphaarg2 = (int)s->tss[i][6];
        st->colorarg0 = (int)s->tss[i][26];
        st->alphaarg0 = (int)s->tss[i][27];
        st->result_temp = s->tss[i][28] == 5;
        st->texcoord = i;
        st->address_u = (int)s->tss[i][13];
        st->address_v = (int)s->tss[i][14];
        st->mag = (int)s->tss[i][16];
        st->min = (int)s->tss[i][17];
        st->mip = (int)s->tss[i][18];
        st->texture = NULL;
        if (s->tex[i]) {
            decode_texture(d, s->tex[i]);
            st->texture = &s->tex[i]->decoded;
        }
    }
    if (s->ps && (s->ps >> 16) < MAX_SHADERS && g_pshaders[s->ps >> 16]) {
        g_psctx.shader = g_pshaders[s->ps >> 16];
        g_psctx.consts = (const float (*)[4])s->psc;
        r->ps = ps_run;
        r->ps_ctx = &g_psctx;
        if (r_backend() != &r_reference) {
            Shader *sh = g_pshaders[s->ps >> 16];
            if (!sh->wgsl_state) {
                int op = -1;
                sh->wgsl = ps_to_wgsl(sh, &op);
                sh->wgsl_state = sh->wgsl ? 1 : 2;
                if (!sh->wgsl)
                    log_event("d3d8", "{\"gpu\":\"a pixel shader with instruction %d draws with the fixed-function texture stages\"}", op);
            }
            r->ps_wgsl = sh->wgsl;
            r->ps_key = sh->serial;
            memcpy(r->ps_c, s->psc, sizeof r->ps_c);
        }
    }
}

static const Shader *current_vs(Device *d) {
    uint32_t h = d->st.vs;
    if ((h & 1) && (h >> 16) < MAX_SHADERS) return g_vshaders[h >> 16];
    return NULL;
}

static uint32_t vertex_count(uint32_t type, uint32_t prims) {
    switch (type) {
    case 1: return prims;            /* point list */
    case 2: return prims * 2;        /* line list */
    case 3: return prims + 1;        /* line strip */
    case 4: return prims * 3;        /* triangle list */
    case 5: case 6: return prims + 2;   /* strip, fan */
    }
    return 0;
}

/* Draws `prims` primitives of `type`; vertices come from `vaddr(i)` for vertex i. */
typedef struct Source {
    int indexed;
    uint32_t idx_addr, idx_size;
    int up;                 /* user pointer vertices */
    uint32_t up_addr, up_stride;
} Source;

static void draw(Device *d, uint32_t type, uint32_t first, uint32_t prims, const Source *src) {
    DevState *s = &d->st;
    uint32_t n = vertex_count(type, prims);
    if (!n || n > 1u << 20) return;
    d->draws++;
    setup_raster(d);
    const Shader *vs = current_vs(d);
    Fvf f;
    fvf_layout(vs ? 0 : s->vs, &f);
    float wv[16], wvp[16];
    mul44(s->world[0], s->view, wv);
    mul44(wv, s->proj, wvp);
    CVertex *cv = malloc(sizeof(CVertex) * n);
    if (!cv) return;
    for (uint32_t i = 0; i < n; i++) {
        uint32_t vi = first + i;
        if (src->indexed) {
            uint32_t ia = src->idx_addr + (first + i) * src->idx_size;
            vi = src->idx_size == 4 ? R32(ia) : R16(ia);
        }
        if (vs) {
            if (src->up) {
                /* user-pointer draws read stream 0 from the given memory */
                Res tmp = { 0 };
                tmp.mem = src->up_addr;
                Res *saved = s->stream[0].vb;
                uint32_t saved_stride = s->stream[0].stride, saved_base = s->base_vertex;
                s->stream[0].vb = &tmp; s->stream[0].stride = src->up_stride; s->base_vertex = 0;
                fetch_vs(d, vs, vi, &cv[i]);
                s->stream[0].vb = saved; s->stream[0].stride = saved_stride; s->base_vertex = saved_base;
            } else fetch_vs(d, vs, vi, &cv[i]);
        } else {
            uint32_t base, stride;
            if (src->up) { base = src->up_addr; stride = src->up_stride; }
            else {
                if (!s->stream[0].vb) { free(cv); return; }
                base = s->stream[0].vb->mem + s->base_vertex * s->stream[0].stride;
                stride = s->stream[0].stride ? s->stream[0].stride : (uint32_t)f.size;
            }
            fetch_ff(d, base + vi * stride, &f, wvp, wv, &cv[i]);
        }
    }
    switch (type) {
    case 1:
        for (uint32_t i = 0; i < n; i++) { RVertex r; to_screen(d, &cv[i], &r); r_point(&g_rtarget, &g_rstate, &r); }
        break;
    case 2: case 3:
        for (uint32_t i = 0; i + 1 < n; i += (type == 2 ? 2 : 1)) {
            RVertex a, b;
            to_screen(d, &cv[i], &a);
            to_screen(d, &cv[i + 1], &b);
            r_line(&g_rtarget, &g_rstate, &a, &b);
        }
        break;
    case 4: for (uint32_t i = 0; i + 2 < n; i += 3) triangle(d, &cv[i], &cv[i + 1], &cv[i + 2]); break;
    case 5:
        for (uint32_t i = 0; i + 2 < n; i++) {
            if (i & 1) triangle(d, &cv[i + 1], &cv[i], &cv[i + 2]);
            else triangle(d, &cv[i], &cv[i + 1], &cv[i + 2]);
        }
        break;
    case 6: for (uint32_t i = 1; i + 1 < n; i++) triangle(d, &cv[0], &cv[i], &cv[i + 1]); break;
    }
    free(cv);
}

/* ------------------------------------------------------------------ IDirect3DDevice8 */

static Device *dev(uint32_t obj) { return com_host(obj); }
#define DEV Device *d = dev(ARG(0)); if (!d) RET(1, D3DERR_INVALIDCALL)

static void d_QueryInterface(Cpu *c) { Device *d = dev(ARG(0)); if (d) d->refs++; W32(ARG(2), ARG(0)); RET(3, S_OK); }
static void d_AddRef(Cpu *c) { Device *d = dev(ARG(0)); RET(1, d ? (uint32_t)++d->refs : 0); }
static void d_Release(Cpu *c) { Device *d = dev(ARG(0)); RET(1, d ? (uint32_t)(--d->refs < 0 ? 0 : d->refs) : 0); }
static void d_TestCooperativeLevel(Cpu *c) { RET(1, D3D_OK); }
static void d_GetAvailableTextureMem(Cpu *c) { RET(1, 128u << 20); }
static void d_ResourceManagerDiscardBytes(Cpu *c) { RET(2, D3D_OK); }

static uint32_t g_d3d_obj;
static void d_GetDirect3D(Cpu *c) { W32(ARG(1), g_d3d_obj); RET(2, D3D_OK); }

static void write_caps(uint32_t p) {
    memset(HP(p), 0, 212);
    W32(p + 0, 1);                       /* HAL */
    W32(p + 8, 0x00020000u);             /* Caps: READ_SCANLINE */
    W32(p + 12, 0x20000000u | 0x40000000u);
    W32(p + 20, 0x80000001u);            /* presentation intervals: immediate, one */
    W32(p + 28, 0x00010000u | 0x00000010u | 0x00080000u | 0x00100000u);   /* DevCaps: HW T&L etc. */
    W32(p + 32, 0x2u | 0x10u | 0x20u | 0x40u | 0x80u);
    W32(p + 36, 0x1u | 0x10u | 0x80u | 0x100u);   /* RasterCaps: dither, zbuffer-less hsr, fog */
    W32(p + 40, 0xffu);
    W32(p + 44, 0x1fffu);
    W32(p + 48, 0x1fffu);
    W32(p + 52, 0xffu);
    W32(p + 56, 0x00200000u | 0x00004000u | 0x00000008u | 0x00000200u);
    W32(p + 60, 0x1u | 0x4u | 0x40u | 0x2000u | 0x4000u);   /* TextureCaps: perspective, alpha, mipmap, cube */
    W32(p + 64, 0x01000000u | 0x02000000u | 0x00000100u | 0x00000200u | 0x00010000u | 0x00020000u);
    W32(p + 68, 0x01000000u | 0x02000000u | 0x00000100u | 0x00000200u);
    W32(p + 76, 0x1fu);                  /* address modes */
    W32(p + 88, 2048);
    W32(p + 92, 2048);
    W32(p + 96, 256);
    W32(p + 100, 8192);
    W32(p + 104, 2048);
    W32(p + 108, 1);
    WF32(p + 112, 1e10f);
    WF32(p + 116, -8192); WF32(p + 120, -8192); WF32(p + 124, 8192); WF32(p + 128, 8192);
    W32(p + 140, 8);                     /* FVFCaps: texcoord count */
    W32(p + 144, 0x03ffffffu);           /* TextureOpCaps */
    W32(p + 148, 8);
    W32(p + 152, 4);
    W32(p + 156, 0x1u | 0x2u | 0x8u | 0x10u);
    W32(p + 160, 8);
    W32(p + 164, 0);
    W32(p + 168, 4);
    WF32(p + 176, 64.0f);
    W32(p + 180, 0xfffff);
    W32(p + 184, 0xfffff);
    W32(p + 188, 16);
    W32(p + 192, 255);
    W32(p + 196, 0xfffe0101u);           /* vs.1.1 */
    W32(p + 200, 96);
    W32(p + 204, 0xffff0104u);           /* ps.1.4 */
    WF32(p + 208, 8.0f);
}

static void d_GetDeviceCaps(Cpu *c) { write_caps(ARG(1)); RET(2, D3D_OK); }

static void d_GetDisplayMode(Cpu *c) {
    DEV;
    uint32_t p = ARG(1);
    W32(p, (uint32_t)d->width); W32(p + 4, (uint32_t)d->height); W32(p + 8, 60); W32(p + 12, FMT_X8R8G8B8);
    RET(2, D3D_OK);
}

static void d_GetCreationParameters(Cpu *c) {
    DEV;
    uint32_t p = ARG(1);
    W32(p, 0); W32(p + 4, 1); W32(p + 8, d->hwnd); W32(p + 12, 0x40);
    RET(2, D3D_OK);
}

static void d_SetCursorProperties(Cpu *c) { RET(4, D3D_OK); }
static void d_SetCursorPosition(Cpu *c) { RET(4, 0); }
static void d_ShowCursor(Cpu *c) { RET(2, 0); }
static void d_CreateAdditionalSwapChain(Cpu *c) { RET(3, D3DERR_NOTAVAILABLE); }

static void make_targets(Device *d, uint32_t pp);

static void d_Reset(Cpu *c) {
    Device *d = dev(ARG(0));
    if (!d) RET(2, D3DERR_INVALIDCALL);
    make_targets(d, ARG(1));
    RET(2, D3D_OK);
}

static void d_Present(Cpu *c) {
    Device *d = dev(ARG(0));
    if (!d) RET(5, D3DERR_INVALIDCALL);
    Surface s;
    memset(&s, 0, sizeof s);
    RTarget back;
    memset(&back, 0, sizeof back);
    back.color_addr = d->back->surf.mem;
    back.w = back.vw = (int)d->back->surf.w;
    back.h = back.vh = (int)d->back->surf.h;
    back.pitch = (int)d->back->surf.pitch;
    back.format = (int)d->back->surf.format;
    r_present(&back);
    s.addr = d->back->surf.mem;
    s.w = (int)d->back->surf.w;
    s.h = (int)d->back->surf.h;
    s.pitch = (int)d->back->surf.pitch;
    s.bpp = fmt_bytes(d->back->surf.format) * 8;
    if (d->back->surf.format == FMT_X1R5G5B5 || d->back->surf.format == FMT_A1R5G5B5) {
        /* present 555 as 565 for the display: convert in place into a scratch copy */
        static uint32_t scratch;
        static uint32_t scratch_size;
        uint32_t size = d->back->surf.pitch * d->back->surf.h;
        if (scratch_size < size) { if (scratch) heap_free(scratch); scratch = heap_alloc(size, 0); scratch_size = size; }
        for (uint32_t i = 0; i < size / 2; i++) {
            uint16_t v = R16(d->back->surf.mem + 2 * i);
            W16(scratch + 2 * i, (uint16_t)(((v & 0x7c00) << 1) | ((v & 0x3e0) << 1) | (v & 0x1f)));
        }
        s.addr = scratch;
    }
    d->frames++;
    display_present(&s);
    RET(5, D3D_OK);
}

static void d_GetBackBuffer(Cpu *c) {
    DEV;
    d->back->refs++;
    W32(ARG(3), d->back->obj);
    RET(4, D3D_OK);
}

static void d_GetRasterStatus(Cpu *c) { W32(ARG(1), 0); W32(ARG(1) + 4, 0); RET(2, D3D_OK); }
static void d_SetGammaRamp(Cpu *c) { RET(3, 0); }
static void d_GetGammaRamp(Cpu *c) {
    for (int i = 0; i < 256; i++) for (int k = 0; k < 3; k++) W16(ARG(1) + 512u * (uint32_t)k + 2u * (uint32_t)i, (uint16_t)(i * 257));
    RET(2, 0);
}

static void d_CreateTexture(Cpu *c) {
    Res *t = texture_new(ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), 1);
    W32(ARG(7), t->obj);
    RET(8, D3D_OK);
}

static void d_CreateVolumeTexture(Cpu *c) {
    log_event("d3d8", "{\"unsupported\":\"CreateVolumeTexture\"}");
    W32(ARG(8), 0);
    RET(9, D3DERR_NOTAVAILABLE);
}

static void d_CreateCubeTexture(Cpu *c) {
    Res *t = texture_new(ARG(1), ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), 6);
    W32(ARG(6), t->obj);
    RET(7, D3D_OK);
}

static void d_CreateVertexBuffer(Cpu *c) {
    Res *r = res_new(RT_VERTEXBUFFER, g_vt_vb);
    r->size = ARG(1);
    r->usage = ARG(2);
    r->fvf = ARG(3);
    r->pool = ARG(4);
    r->mem = heap_alloc(r->size ? r->size : 4, 1);
    W32(ARG(5), r->obj);
    RET(6, D3D_OK);
}

static void d_CreateIndexBuffer(Cpu *c) {
    Res *r = res_new(RT_INDEXBUFFER, g_vt_ib);
    r->size = ARG(1);
    r->usage = ARG(2);
    r->format = ARG(3);
    r->pool = ARG(4);
    r->mem = heap_alloc(r->size ? r->size : 4, 1);
    W32(ARG(5), r->obj);
    RET(6, D3D_OK);
}

static void d_CreateRenderTarget(Cpu *c) {
    Res *s = surface_new(ARG(1), ARG(2), ARG(3), 1, 0);
    W32(ARG(6), s->obj);
    RET(7, D3D_OK);
}

static void d_CreateDepthStencilSurface(Cpu *c) {
    Res *s = surface_new(ARG(1), ARG(2), ARG(3), 2, 0);
    W32(ARG(5), s->obj);
    RET(6, D3D_OK);
}

static void d_CreateImageSurface(Cpu *c) {
    Res *s = surface_new(ARG(1), ARG(2), ARG(3), 0, 2);
    W32(ARG(4), s->obj);
    RET(5, D3D_OK);
}

static void copy_rect(D3DSurf *src, uint32_t sl, uint32_t st, uint32_t w, uint32_t h, D3DSurf *dst, uint32_t dx, uint32_t dy) {
    r_surface_read(src->mem);
    r_surface_read(dst->mem);
    if (is_dxt(src->format) || src->format != dst->format) {
        if (src->format == dst->format) {   /* DXT: copy whole blocks */
            uint32_t bb = src->format == FMT_DXT1 ? 8 : 16;
            for (uint32_t y = 0; y < (h + 3) / 4; y++)
                memcpy(HP(dst->mem + ((dy / 4) + y) * dst->pitch + (dx / 4) * bb),
                       HP(src->mem + ((st / 4) + y) * src->pitch + (sl / 4) * bb), ((w + 3) / 4) * bb);
            return;
        }
        for (uint32_t y = 0; y < h; y++)
            for (uint32_t x = 0; x < w; x++) {
                if (sl + x >= src->w || st + y >= src->h || dx + x >= dst->w || dy + y >= dst->h) continue;
                uint32_t v = texel_argb(src->format, src->mem + (st + y) * src->pitch + (sl + x) * (uint32_t)fmt_bytes(src->format), NULL);
                r_write_argb(dst->mem + (dy + y) * dst->pitch + (dx + x) * (uint32_t)fmt_bytes(dst->format), (int)dst->format, v);
            }
        return;
    }
    uint32_t bpp = (uint32_t)fmt_bytes(src->format);
    for (uint32_t y = 0; y < h && st + y < src->h && dy + y < dst->h; y++) {
        uint32_t n = w;
        if (sl + n > src->w) n = src->w - sl;
        if (dx + n > dst->w) n = dst->w - dx;
        memmove(HP(dst->mem + (dy + y) * dst->pitch + dx * bpp), HP(src->mem + (st + y) * src->pitch + sl * bpp), n * bpp);
    }
}

static void d_CopyRects(Cpu *c) {
    Res *s = res(ARG(1)), *t = res(ARG(4));
    if (!s || !t) RET(6, D3DERR_INVALIDCALL);
    uint32_t rects = ARG(2), n = ARG(3), pts = ARG(5);
    if (!rects || !n) copy_rect(&s->surf, 0, 0, s->surf.w, s->surf.h, &t->surf, 0, 0);
    else for (uint32_t i = 0; i < n; i++) {
        uint32_t r = rects + 16 * i;
        uint32_t l = R32(r), tp = R32(r + 4), rr = R32(r + 8), b = R32(r + 12);
        uint32_t dx = pts ? R32(pts + 8 * i) : l, dy = pts ? R32(pts + 8 * i + 4) : tp;
        copy_rect(&s->surf, l, tp, rr - l, b - tp, &t->surf, dx, dy);
    }
    r_surface_written(t->surf.mem);
    if (t->surf.container) t->surf.container->dirty = 1;
    RET(6, D3D_OK);
}

static void d_UpdateTexture(Cpu *c) {
    Res *s = res(ARG(1)), *t = res(ARG(2));
    if (!s || !t) RET(3, D3DERR_INVALIDCALL);
    for (int f = 0; f < s->faces && f < t->faces; f++)
        for (int l = 0; l < s->levels && l < t->levels; l++) {
            D3DSurf *a = &s->sub[f][l]->surf, *b = &t->sub[f][l]->surf;
            copy_rect(a, 0, 0, a->w, a->h, b, 0, 0);
            r_surface_written(b->mem);
        }
    t->dirty = 1;
    RET(3, D3D_OK);
}

static void d_GetFrontBuffer(Cpu *c) {
    DEV;
    Res *dst = res(ARG(1));
    if (dst) { copy_rect(&d->back->surf, 0, 0, d->back->surf.w, d->back->surf.h, &dst->surf, 0, 0); r_surface_written(dst->surf.mem); }
    RET(2, D3D_OK);
}

static void d_SetRenderTarget(Cpu *c) {
    DEV;
    Res *rt = res(ARG(1)), *zs = res(ARG(2));
    if (rt) d->target = rt;
    d->zs = zs;
    Res *t = d->target ? d->target : d->back;
    uint8_t *vp = d->st.vp_raw;
    uint32_t zero = 0, w = t->surf.w, h = t->surf.h;
    float one = 1.0f, fz = 0.0f;
    memcpy(vp, &zero, 4); memcpy(vp + 4, &zero, 4); memcpy(vp + 8, &w, 4); memcpy(vp + 12, &h, 4);
    memcpy(vp + 16, &fz, 4); memcpy(vp + 20, &one, 4);
    RET(3, D3D_OK);
}

static void d_GetRenderTarget(Cpu *c) {
    DEV;
    Res *t = d->target ? d->target : d->back;
    t->refs++;
    W32(ARG(1), t->obj);
    RET(2, D3D_OK);
}

static void d_GetDepthStencilSurface(Cpu *c) {
    DEV;
    if (!d->zs) { W32(ARG(1), 0); RET(2, D3DERR_NOTFOUND); }
    d->zs->refs++;
    W32(ARG(1), d->zs->obj);
    RET(2, D3D_OK);
}

static void d_BeginScene(Cpu *c) { RET(1, D3D_OK); }
static void d_EndScene(Cpu *c) { RET(1, D3D_OK); }

static void d_Clear(Cpu *c) {
    Device *d = dev(ARG(0));
    if (!d) RET(7, D3DERR_INVALIDCALL);
    setup_raster(d);
    uint32_t n = ARG(1), rects = ARG(2), flags = ARG(3), color = ARG(4);
    float z = RF32(c->esp + 4 + 20);
    RTarget t = g_rtarget;
    t.depth = d->zs ? d->zs->surf.depth : NULL;
    t.stencil = d->zs ? d->zs->surf.stencil : NULL;
    if (d->zs && (d->zs->surf.w != (uint32_t)t.w || d->zs->surf.h != (uint32_t)t.h)) t.depth = NULL, t.stencil = NULL;
    uint8_t sval = (uint8_t)ARG(6);
    if (!rects || !n) r_clear(&t, 0, 0, 0, 0, 0, flags & 1, color, (flags & 2) != 0, z, (flags & 4) != 0, sval);
    else for (uint32_t i = 0; i < n; i++) {
        uint32_t r = rects + 16 * i;
        r_clear(&t, 1, (int)R32(r), (int)R32(r + 4), (int)R32(r + 8), (int)R32(r + 12), flags & 1, color, (flags & 2) != 0, z,
                (flags & 4) != 0, sval);
    }
    RET(7, D3D_OK);
}

static float *transform_slot(DevState *s, uint32_t which) {
    if (which == 2) return s->view;
    if (which == 3) return s->proj;
    if (which >= 16 && which < 24) return s->texm[which - 16];
    if (which >= 256 && which < 260) return s->world[which - 256];
    return NULL;
}

static DevState *target_state(Device *d) { return d->recording ? d->recording : &d->st; }

static void d_SetTransform(Cpu *c) {
    DEV;
    float *m = transform_slot(target_state(d), ARG(1));
    if (m) memcpy(m, HP(ARG(2)), 64);
    if (d->recording) { float *m2 = transform_slot(&d->st, ARG(1)); if (m2) memcpy(m2, HP(ARG(2)), 64); }
    RET(3, D3D_OK);
}

static void d_GetTransform(Cpu *c) {
    DEV;
    float *m = transform_slot(&d->st, ARG(1));
    if (m) memcpy(HP(ARG(2)), m, 64); else memset(HP(ARG(2)), 0, 64);
    RET(3, D3D_OK);
}

static void d_MultiplyTransform(Cpu *c) {
    DEV;
    float *m = transform_slot(&d->st, ARG(1));
    if (m) { float in[16]; memcpy(in, HP(ARG(2)), 64); mul44(in, m, m); }
    RET(3, D3D_OK);
}

static void d_SetViewport(Cpu *c) { DEV; memcpy(d->st.vp_raw, HP(ARG(1)), 24); RET(2, D3D_OK); }
static void d_GetViewport(Cpu *c) { DEV; memcpy(HP(ARG(1)), d->st.vp_raw, 24); RET(2, D3D_OK); }
static void d_SetMaterial(Cpu *c) { DEV; memcpy(d->st.material, HP(ARG(1)), 68); RET(2, D3D_OK); }
static void d_GetMaterial(Cpu *c) { DEV; memcpy(HP(ARG(1)), d->st.material, 68); RET(2, D3D_OK); }

static void d_SetLight(Cpu *c) {
    DEV;
    if (ARG(1) < 16) memcpy(d->st.lights[ARG(1)].raw, HP(ARG(2)), 104);
    RET(3, D3D_OK);
}

static void d_GetLight(Cpu *c) { DEV; if (ARG(1) < 16) memcpy(HP(ARG(2)), d->st.lights[ARG(1)].raw, 104); RET(3, D3D_OK); }
static void d_LightEnable(Cpu *c) { DEV; if (ARG(1) < 16) d->st.lights[ARG(1)].enabled = ARG(2) != 0; RET(3, D3D_OK); }
static void d_GetLightEnable(Cpu *c) { DEV; W32(ARG(2), ARG(1) < 16 ? (uint32_t)d->st.lights[ARG(1)].enabled : 0); RET(3, D3D_OK); }
static void d_SetClipPlane(Cpu *c) { RET(3, D3D_OK); }
static void d_GetClipPlane(Cpu *c) { memset(HP(ARG(2)), 0, 16); RET(3, D3D_OK); }

static void d_SetRenderState(Cpu *c) {
    DEV;
    if (ARG(1) < 256) { d->st.rs[ARG(1)] = ARG(2); if (d->recording) d->recording->rs[ARG(1)] = ARG(2); }
    RET(3, D3D_OK);
}

static void d_GetRenderState(Cpu *c) { DEV; W32(ARG(2), ARG(1) < 256 ? d->st.rs[ARG(1)] : 0); RET(3, D3D_OK); }

static void d_BeginStateBlock(Cpu *c) {
    DEV;
    d->recording = malloc(sizeof(DevState));
    *d->recording = d->st;
    RET(1, D3D_OK);
}

static uint32_t store_block(DevState *s) {
    for (uint32_t i = 1; i < MAX_BLOCKS; i++)
        if (!g_blocks[i]) { g_blocks[i] = s; return i; }
    free(s);
    return 0;
}

static void d_EndStateBlock(Cpu *c) {
    DEV;
    if (!d->recording) RET(2, D3DERR_INVALIDCALL);
    W32(ARG(1), store_block(d->recording));
    d->recording = NULL;
    RET(2, D3D_OK);
}

static void d_ApplyStateBlock(Cpu *c) {
    DEV;
    uint32_t h = ARG(1);
    if (h < MAX_BLOCKS && g_blocks[h]) d->st = *g_blocks[h];
    RET(2, D3D_OK);
}

static void d_CaptureStateBlock(Cpu *c) {
    DEV;
    uint32_t h = ARG(1);
    if (h < MAX_BLOCKS && g_blocks[h]) *g_blocks[h] = d->st;
    RET(2, D3D_OK);
}

static void d_DeleteStateBlock(Cpu *c) {
    uint32_t h = ARG(1);
    if (h < MAX_BLOCKS && g_blocks[h]) { free(g_blocks[h]); g_blocks[h] = NULL; }
    RET(2, D3D_OK);
}

static void d_CreateStateBlock(Cpu *c) {
    DEV;
    DevState *s = malloc(sizeof *s);
    *s = d->st;
    W32(ARG(2), store_block(s));
    RET(3, D3D_OK);
}

static void d_SetClipStatus(Cpu *c) { RET(2, D3D_OK); }
static void d_GetClipStatus(Cpu *c) { memset(HP(ARG(1)), 0, 24); RET(2, D3D_OK); }

static void d_GetTexture(Cpu *c) {
    DEV;
    Res *t = ARG(1) < 8 ? d->st.tex[ARG(1)] : NULL;
    if (t) t->refs++;
    W32(ARG(2), t ? t->obj : 0);
    RET(3, D3D_OK);
}

static void d_SetTexture(Cpu *c) {
    DEV;
    if (ARG(1) < 8) {
        Res *t = res(ARG(2));
        if (t) t->refs++;
        if (d->st.tex[ARG(1)]) res_release(d->st.tex[ARG(1)]);
        d->st.tex[ARG(1)] = t;
    }
    RET(3, D3D_OK);
}

static void d_GetTextureStageState(Cpu *c) { DEV; W32(ARG(3), ARG(1) < 8 && ARG(2) < 32 ? d->st.tss[ARG(1)][ARG(2)] : 0); RET(4, D3D_OK); }

static void d_SetTextureStageState(Cpu *c) {
    DEV;
    if (ARG(1) < 8 && ARG(2) < 32) {
        d->st.tss[ARG(1)][ARG(2)] = ARG(3);
        if (d->recording) d->recording->tss[ARG(1)][ARG(2)] = ARG(3);
    }
    RET(4, D3D_OK);
}

static void d_ValidateDevice(Cpu *c) { if (ARG(1)) W32(ARG(1), 1); RET(2, D3D_OK); }
static void d_GetInfo(Cpu *c) { RET(4, S_FALSE); }

static void d_SetPaletteEntries(Cpu *c) {
    DEV;
    uint32_t n = ARG(1) & 255;
    for (int i = 0; i < 256; i++) {
        uint32_t e = R32(ARG(2) + 4u * (uint32_t)i);   /* PALETTEENTRY r, g, b, a */
        d->palettes[n][i] = (e >> 24) << 24 | (e & 0xff) << 16 | (e & 0xff00) | ((e >> 16) & 0xff);
    }
    RET(3, D3D_OK);
}

static void d_GetPaletteEntries(Cpu *c) {
    DEV;
    uint32_t n = ARG(1) & 255;
    for (int i = 0; i < 256; i++) {
        uint32_t v = d->palettes[n][i];
        W32(ARG(2) + 4u * (uint32_t)i, (v >> 24) << 24 | ((v >> 16) & 0xff) | (v & 0xff00) | (v & 0xff) << 16);
    }
    RET(3, D3D_OK);
}

static void d_SetCurrentTexturePalette(Cpu *c) { DEV; d->current_palette = ARG(1); RET(2, D3D_OK); }
static void d_GetCurrentTexturePalette(Cpu *c) { DEV; W32(ARG(1), d->current_palette); RET(2, D3D_OK); }

static void d_DrawPrimitive(Cpu *c) {
    DEV;
    Source src = { 0 };
    draw(d, ARG(1), ARG(2), ARG(3), &src);
    RET(4, D3D_OK);
}

static void d_DrawIndexedPrimitive(Cpu *c) {
    DEV;
    if (!d->st.ib) RET(6, D3DERR_INVALIDCALL);
    Source src = { 1, d->st.ib->mem, d->st.ib->format == FMT_INDEX32 ? 4u : 2u, 0, 0, 0 };
    draw(d, ARG(1), ARG(4), ARG(5), &src);
    RET(6, D3D_OK);
}

static void d_DrawPrimitiveUP(Cpu *c) {
    DEV;
    Source src = { 0, 0, 0, 1, ARG(3), ARG(4) };
    draw(d, ARG(1), 0, ARG(2), &src);
    RET(5, D3D_OK);
}

static void d_DrawIndexedPrimitiveUP(Cpu *c) {
    DEV;
    Source src = { 1, ARG(5), ARG(6) == FMT_INDEX32 ? 4u : 2u, 1, ARG(7), ARG(8) };
    draw(d, ARG(1), 0, ARG(4), &src);
    RET(9, D3D_OK);
}

static void d_ProcessVertices(Cpu *c) { RET(6, D3DERR_INVALIDCALL); }

static void d_CreateVertexShader(Cpu *c) {
    uint32_t decl = ARG(1), func = ARG(2), out = ARG(3);
    Shader *s = func ? shader_parse((const uint32_t *)HP(func), 16384, 0) : calloc(1, sizeof(Shader));
    if (!s) RET(5, D3DERR_INVALIDCALL);
    if (decl) shader_set_declaration(s, (const uint32_t *)HP(decl), 4096);
    if (!func) s->count = 0;   /* a declaration without code: fixed-function with a custom layout */
    if (s->unsupported) log_event("d3d8", "{\"vertex_shader_unsupported_op\":%d}", s->unsupported_op);
    for (uint32_t i = 1; i < MAX_SHADERS; i++)
        if (!g_vshaders[i]) {
            g_vshaders[i] = s;
            W32(out, (i << 16) | 1);
            RET(5, D3D_OK);
        }
    shader_free(s);
    RET(5, D3DERR_INVALIDCALL);
}

static void d_SetVertexShader(Cpu *c) { DEV; d->st.vs = ARG(1); if (d->recording) d->recording->vs = ARG(1); RET(2, D3D_OK); }
static void d_GetVertexShader(Cpu *c) { DEV; W32(ARG(1), d->st.vs); RET(2, D3D_OK); }

static void d_DeleteVertexShader(Cpu *c) {
    uint32_t i = ARG(1) >> 16;
    if ((ARG(1) & 1) && i < MAX_SHADERS && g_vshaders[i]) { shader_free(g_vshaders[i]); g_vshaders[i] = NULL; }
    RET(2, D3D_OK);
}

static void d_SetVertexShaderConstant(Cpu *c) {
    DEV;
    uint32_t reg = ARG(1), n = ARG(3);
    for (uint32_t i = 0; i < n && reg + i < 96; i++) memcpy(d->st.vsc[reg + i], HP(ARG(2) + 16 * i), 16);
    RET(4, D3D_OK);
}

static void d_GetVertexShaderConstant(Cpu *c) {
    DEV;
    uint32_t reg = ARG(1), n = ARG(3);
    for (uint32_t i = 0; i < n && reg + i < 96; i++) memcpy(HP(ARG(2) + 16 * i), d->st.vsc[reg + i], 16);
    RET(4, D3D_OK);
}

static void d_GetVertexShaderDeclaration(Cpu *c) { RET(4, D3DERR_INVALIDCALL); }
static void d_GetVertexShaderFunction(Cpu *c) { RET(4, D3DERR_INVALIDCALL); }

static void d_SetStreamSource(Cpu *c) {
    DEV;
    uint32_t n = ARG(1);
    if (n < 16) {
        Res *vb = res(ARG(2));
        if (vb) vb->refs++;
        if (d->st.stream[n].vb) res_release(d->st.stream[n].vb);
        d->st.stream[n].vb = vb;
        d->st.stream[n].stride = ARG(3);
    }
    RET(4, D3D_OK);
}

static void d_GetStreamSource(Cpu *c) {
    DEV;
    uint32_t n = ARG(1);
    Res *vb = n < 16 ? d->st.stream[n].vb : NULL;
    if (vb) vb->refs++;
    W32(ARG(2), vb ? vb->obj : 0);
    W32(ARG(3), n < 16 ? d->st.stream[n].stride : 0);
    RET(4, D3D_OK);
}

static void d_SetIndices(Cpu *c) {
    DEV;
    Res *ib = res(ARG(1));
    if (ib) ib->refs++;
    if (d->st.ib) res_release(d->st.ib);
    d->st.ib = ib;
    d->st.base_vertex = ARG(2);
    RET(3, D3D_OK);
}

static void d_GetIndices(Cpu *c) {
    DEV;
    if (d->st.ib) d->st.ib->refs++;
    W32(ARG(1), d->st.ib ? d->st.ib->obj : 0);
    W32(ARG(2), d->st.base_vertex);
    RET(3, D3D_OK);
}

static void d_CreatePixelShader(Cpu *c) {
    Shader *s = shader_parse((const uint32_t *)HP(ARG(1)), 16384, 1);
    if (!s) RET(3, D3DERR_INVALIDCALL);
    if (s->unsupported) log_event("d3d8", "{\"pixel_shader_unsupported_op\":%d}", s->unsupported_op);
    for (uint32_t i = 1; i < MAX_SHADERS; i++)
        if (!g_pshaders[i]) {
            g_pshaders[i] = s;
            W32(ARG(2), i << 16);
            RET(3, D3D_OK);
        }
    shader_free(s);
    RET(3, D3DERR_INVALIDCALL);
}

static void d_SetPixelShader(Cpu *c) { DEV; d->st.ps = ARG(1); RET(2, D3D_OK); }
static void d_GetPixelShader(Cpu *c) { DEV; W32(ARG(1), d->st.ps); RET(2, D3D_OK); }

static void d_DeletePixelShader(Cpu *c) {
    uint32_t i = ARG(1) >> 16;
    if (i < MAX_SHADERS && g_pshaders[i]) { shader_free(g_pshaders[i]); g_pshaders[i] = NULL; }
    RET(2, D3D_OK);
}

static void d_SetPixelShaderConstant(Cpu *c) {
    DEV;
    for (uint32_t i = 0; i < ARG(3) && ARG(1) + i < 8; i++) memcpy(d->st.psc[ARG(1) + i], HP(ARG(2) + 16 * i), 16);
    RET(4, D3D_OK);
}

static void d_GetPixelShaderConstant(Cpu *c) {
    DEV;
    for (uint32_t i = 0; i < ARG(3) && ARG(1) + i < 8; i++) memcpy(HP(ARG(2) + 16 * i), d->st.psc[ARG(1) + i], 16);
    RET(4, D3D_OK);
}

static void d_GetPixelShaderFunction(Cpu *c) { RET(4, D3DERR_INVALIDCALL); }
static void d_DrawRectPatch(Cpu *c) { RET(4, D3DERR_INVALIDCALL); }
static void d_DrawTriPatch(Cpu *c) { RET(4, D3DERR_INVALIDCALL); }
static void d_DeletePatch(Cpu *c) { RET(2, D3D_OK); }

/* ------------------------------------------------------------------ IDirect3D8 */

static void make_targets(Device *d, uint32_t pp) {
    uint32_t w = R32(pp), h = R32(pp + 4), fmt = R32(pp + 8);
    if (!w || !h) {
        w = g_screen.w ? (uint32_t)g_screen.w : 640;
        h = g_screen.h ? (uint32_t)g_screen.h : 480;
    }
    if (fmt == 0) fmt = FMT_X8R8G8B8;
    if (fmt != FMT_X8R8G8B8 && fmt != FMT_A8R8G8B8 && fmt != FMT_R5G6B5 && fmt != FMT_X1R5G5B5 && fmt != FMT_A1R5G5B5)
        fmt = FMT_X8R8G8B8;
    d->width = (int)w;
    d->height = (int)h;
    d->back_format = fmt;
    d->back = surface_new(w, h, fmt, 1, 0);
    d->target = NULL;
    d->zs = NULL;
    if (R32(pp + 32)) {
        uint32_t zf = R32(pp + 36);
        d->depth = surface_new(w, h, zf ? zf : FMT_D16, 2, 0);
        d->zs = d->depth;
    }
    display_set_mode((int)w, (int)h, 32);
    default_state(&d->st, R32(pp + 32) != 0);
    uint32_t zero = 0;
    float one = 1.0f, fz = 0.0f;
    memcpy(d->st.vp_raw, &zero, 4); memcpy(d->st.vp_raw + 4, &zero, 4);
    memcpy(d->st.vp_raw + 8, &w, 4); memcpy(d->st.vp_raw + 12, &h, 4);
    memcpy(d->st.vp_raw + 16, &fz, 4); memcpy(d->st.vp_raw + 20, &one, 4);
    log_event("d3d8", "{\"device\":[%u,%u],\"format\":%u,\"depth\":%u}", w, h, fmt, R32(pp + 32) ? R32(pp + 36) : 0);
}

static void x_QueryInterface(Cpu *c) { W32(ARG(2), ARG(0)); RET(3, S_OK); }
static void x_AddRef(Cpu *c) { RET(1, 1); }
static void x_Release(Cpu *c) { RET(1, 0); }
static void x_RegisterSoftwareDevice(Cpu *c) { RET(2, D3D_OK); }
static void x_GetAdapterCount(Cpu *c) { RET(1, 1); }

static void x_GetAdapterIdentifier(Cpu *c) {
    uint32_t p = ARG(3);
    memset(HP(p), 0, 1068);
    snprintf((char *)HP(p), 512, "animus.dll");
    snprintf((char *)HP(p + 512), 512, "Animus Direct3D");
    W32(p + 1024, 0x00010000); W32(p + 1028, 0x00060000);
    W32(p + 1032, 0x10de); W32(p + 1036, 0x0110);
    RET(4, D3D_OK);
}

static const uint32_t g_modes[][2] = { {640, 480}, {800, 600}, {1024, 768}, {1280, 1024} };

static void x_GetAdapterModeCount(Cpu *c) { RET(2, 2 * (uint32_t)(sizeof g_modes / sizeof g_modes[0])); }

static void x_EnumAdapterModes(Cpu *c) {
    uint32_t i = ARG(2), p = ARG(3), n = (uint32_t)(sizeof g_modes / sizeof g_modes[0]);
    if (i >= 2 * n) RET(4, D3DERR_INVALIDCALL);
    W32(p, g_modes[i % n][0]); W32(p + 4, g_modes[i % n][1]); W32(p + 8, 60);
    W32(p + 12, i < n ? FMT_X8R8G8B8 : FMT_R5G6B5);
    RET(4, D3D_OK);
}

static void x_GetAdapterDisplayMode(Cpu *c) {
    uint32_t p = ARG(2);
    W32(p, 1024); W32(p + 4, 768); W32(p + 8, 60); W32(p + 12, FMT_X8R8G8B8);
    RET(3, D3D_OK);
}

static void x_CheckDeviceType(Cpu *c) { RET(6, D3D_OK); }

static void x_CheckDeviceFormat(Cpu *c) {
    uint32_t fmt = ARG(6);
    switch (fmt) {
    case FMT_A8R8G8B8: case FMT_X8R8G8B8: case FMT_R5G6B5: case FMT_X1R5G5B5: case FMT_A1R5G5B5: case FMT_A4R4G4B4:
    case FMT_A8: case FMT_L8: case FMT_A8L8: case FMT_P8: case FMT_D16: case FMT_D24S8: case FMT_D24X8: case FMT_D32:
    case FMT_D16_LOCKABLE: case FMT_R8G8B8: case FMT_X4R4G4B4: case FMT_A4L4:
        RET(7, D3D_OK);
    }
    if (is_dxt(fmt)) RET(7, D3D_OK);
    RET(7, D3DERR_NOTAVAILABLE);
}

static void x_CheckDeviceMultiSampleType(Cpu *c) { RET(6, ARG(5) == 0 ? D3D_OK : D3DERR_NOTAVAILABLE); }
static void x_CheckDepthStencilMatch(Cpu *c) { RET(6, D3D_OK); }
static void x_GetDeviceCaps(Cpu *c) { write_caps(ARG(3)); RET(4, D3D_OK); }
static void x_GetAdapterMonitor(Cpu *c) { RET(2, 0x00060001u); }

static void x_CreateDevice(Cpu *c) {
    uint32_t hwnd = ARG(3), pp = ARG(5), out = ARG(6);
    if (!g_dev) {
        g_dev = calloc(1, sizeof *g_dev);
        g_dev->obj = com_object(g_vt_dev, g_dev);
    }
    g_dev->refs = 1;
    g_dev->hwnd = hwnd;
    make_targets(g_dev, pp);
    W32(out, g_dev->obj);
    RET(7, D3D_OK);
}

#define M(f) { #f, f }

static void init_vtables(void) {
    if (g_vt_d3d) return;
    static const ComMethod x[] = {
        M(x_QueryInterface), M(x_AddRef), M(x_Release), M(x_RegisterSoftwareDevice), M(x_GetAdapterCount),
        M(x_GetAdapterIdentifier), M(x_GetAdapterModeCount), M(x_EnumAdapterModes), M(x_GetAdapterDisplayMode),
        M(x_CheckDeviceType), M(x_CheckDeviceFormat), M(x_CheckDeviceMultiSampleType), M(x_CheckDepthStencilMatch),
        M(x_GetDeviceCaps), M(x_GetAdapterMonitor), M(x_CreateDevice),
    };
    g_vt_d3d = com_vtable("IDirect3D8", x, (int)(sizeof x / sizeof x[0]));
    static const ComMethod dv[] = {
        M(d_QueryInterface), M(d_AddRef), M(d_Release), M(d_TestCooperativeLevel), M(d_GetAvailableTextureMem),
        M(d_ResourceManagerDiscardBytes), M(d_GetDirect3D), M(d_GetDeviceCaps), M(d_GetDisplayMode),
        M(d_GetCreationParameters), M(d_SetCursorProperties), M(d_SetCursorPosition), M(d_ShowCursor),
        M(d_CreateAdditionalSwapChain), M(d_Reset), M(d_Present), M(d_GetBackBuffer), M(d_GetRasterStatus),
        M(d_SetGammaRamp), M(d_GetGammaRamp), M(d_CreateTexture), M(d_CreateVolumeTexture), M(d_CreateCubeTexture),
        M(d_CreateVertexBuffer), M(d_CreateIndexBuffer), M(d_CreateRenderTarget), M(d_CreateDepthStencilSurface),
        M(d_CreateImageSurface), M(d_CopyRects), M(d_UpdateTexture), M(d_GetFrontBuffer), M(d_SetRenderTarget),
        M(d_GetRenderTarget), M(d_GetDepthStencilSurface), M(d_BeginScene), M(d_EndScene), M(d_Clear),
        M(d_SetTransform), M(d_GetTransform), M(d_MultiplyTransform), M(d_SetViewport), M(d_GetViewport),
        M(d_SetMaterial), M(d_GetMaterial), M(d_SetLight), M(d_GetLight), M(d_LightEnable), M(d_GetLightEnable),
        M(d_SetClipPlane), M(d_GetClipPlane), M(d_SetRenderState), M(d_GetRenderState), M(d_BeginStateBlock),
        M(d_EndStateBlock), M(d_ApplyStateBlock), M(d_CaptureStateBlock), M(d_DeleteStateBlock),
        M(d_CreateStateBlock), M(d_SetClipStatus), M(d_GetClipStatus), M(d_GetTexture), M(d_SetTexture),
        M(d_GetTextureStageState), M(d_SetTextureStageState), M(d_ValidateDevice), M(d_GetInfo),
        M(d_SetPaletteEntries), M(d_GetPaletteEntries), M(d_SetCurrentTexturePalette),
        M(d_GetCurrentTexturePalette), M(d_DrawPrimitive), M(d_DrawIndexedPrimitive), M(d_DrawPrimitiveUP),
        M(d_DrawIndexedPrimitiveUP), M(d_ProcessVertices), M(d_CreateVertexShader), M(d_SetVertexShader),
        M(d_GetVertexShader), M(d_DeleteVertexShader), M(d_SetVertexShaderConstant), M(d_GetVertexShaderConstant),
        M(d_GetVertexShaderDeclaration), M(d_GetVertexShaderFunction), M(d_SetStreamSource), M(d_GetStreamSource),
        M(d_SetIndices), M(d_GetIndices), M(d_CreatePixelShader), M(d_SetPixelShader), M(d_GetPixelShader),
        M(d_DeletePixelShader), M(d_SetPixelShaderConstant), M(d_GetPixelShaderConstant),
        M(d_GetPixelShaderFunction), M(d_DrawRectPatch), M(d_DrawTriPatch), M(d_DeletePatch),
    };
    g_vt_dev = com_vtable("IDirect3DDevice8", dv, (int)(sizeof dv / sizeof dv[0]));
    static const ComMethod sf[] = {
        M(r_QueryInterface), M(r_AddRef), M(r_Release), M(r_GetDevice), M(r_SetPrivateData), M(r_GetPrivateData),
        M(r_FreePrivateData), M(s_GetContainer), M(s_GetDesc), M(s_LockRect), M(s_UnlockRect),
    };
    g_vt_surf = com_vtable("IDirect3DSurface8", sf, (int)(sizeof sf / sizeof sf[0]));
    static const ComMethod tx[] = {
        M(r_QueryInterface), M(r_AddRef), M(r_Release), M(r_GetDevice), M(r_SetPrivateData), M(r_GetPrivateData),
        M(r_FreePrivateData), M(r_SetPriority), M(r_GetPriority), M(r_PreLoad), M(r_GetType), M(t_SetLOD),
        M(t_GetLOD), M(t_GetLevelCount), M(t_GetLevelDesc), M(t_GetSurfaceLevel), M(t_LockRect), M(t_UnlockRect),
        M(t_AddDirtyRect),
    };
    g_vt_tex = com_vtable("IDirect3DTexture8", tx, (int)(sizeof tx / sizeof tx[0]));
    static const ComMethod cb[] = {
        M(r_QueryInterface), M(r_AddRef), M(r_Release), M(r_GetDevice), M(r_SetPrivateData), M(r_GetPrivateData),
        M(r_FreePrivateData), M(r_SetPriority), M(r_GetPriority), M(r_PreLoad), M(r_GetType), M(t_SetLOD),
        M(t_GetLOD), M(t_GetLevelCount), M(cube_GetLevelDesc), M(cube_GetCubeMapSurface), M(cube_LockRect),
        M(cube_UnlockRect), M(cube_AddDirtyRect),
    };
    g_vt_cube = com_vtable("IDirect3DCubeTexture8", cb, (int)(sizeof cb / sizeof cb[0]));
    static const ComMethod vb[] = {
        M(r_QueryInterface), M(r_AddRef), M(r_Release), M(r_GetDevice), M(r_SetPrivateData), M(r_GetPrivateData),
        M(r_FreePrivateData), M(r_SetPriority), M(r_GetPriority), M(r_PreLoad), M(r_GetType), M(b_Lock),
        M(b_Unlock), M(vb_GetDesc),
    };
    g_vt_vb = com_vtable("IDirect3DVertexBuffer8", vb, (int)(sizeof vb / sizeof vb[0]));
    static const ComMethod ib[] = {
        M(r_QueryInterface), M(r_AddRef), M(r_Release), M(r_GetDevice), M(r_SetPrivateData), M(r_GetPrivateData),
        M(r_FreePrivateData), M(r_SetPriority), M(r_GetPriority), M(r_PreLoad), M(r_GetType), M(b_Lock),
        M(b_Unlock), M(ib_GetDesc),
    };
    g_vt_ib = com_vtable("IDirect3DIndexBuffer8", ib, (int)(sizeof ib / sizeof ib[0]));
}

WINAPI_FN(Direct3DCreate8) {
    init_vtables();
    if (!g_d3d_obj) g_d3d_obj = com_object(g_vt_d3d, (void *)1);
    log_event("d3d8", "{\"create\":%u}", ARG(0));
    RET(1, g_d3d_obj);
}

uint64_t d3d8_draw_count(void) { return g_dev ? g_dev->draws : 0; }

TABLE(d3d8_imports, IMPORT(D8, Direct3DCreate8), )
