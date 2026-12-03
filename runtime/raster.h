/* Reference software rasterizer for Direct3D: screen-space triangles with depth, texture
 * stages, alpha test and blending, drawn into a colour buffer in guest memory. */
#ifndef ANIMUS_RASTER_H
#define ANIMUS_RASTER_H

#include <stdint.h>

#define R_MAX_TEX 8

/* A vertex after transformation: x, y in pixels, z in 0..1, rhw = 1/w for perspective. */
typedef struct RVertex {
    float x, y, z, rhw;
    float diffuse[4];          /* r, g, b, a in 0..1 */
    float specular[4];
    float tex[R_MAX_TEX][4];
    float fog;
} RVertex;

/* A texture decoded to 32-bit ARGB, all mip levels. `generation` changes with every decode
 * and is unique across textures, so a backend that keeps its own copy knows when to refresh it. */
typedef struct RTexture {
    int w, h, levels;
    uint32_t *level[16];
    int lw[16], lh[16];
    uint32_t generation;
} RTexture;

typedef struct RStage {
    int colorop, colorarg1, colorarg2, colorarg0;
    int alphaop, alphaarg1, alphaarg2, alphaarg0;
    int result_temp;
    int texcoord;              /* which vertex texture coordinate set */
    int address_u, address_v;  /* 1 wrap, 2 mirror, 3 clamp, 4 border */
    int mag, min, mip;         /* 1 point, 2 linear */
    uint32_t border;
    const RTexture *texture;
} RStage;

/* Pixel shader hook: computes the colour from interpolated inputs; returns 0 to discard. */
typedef struct RPixelIn {
    const float *diffuse, *specular;
    const float (*tex)[4];
    const RStage *stages;
} RPixelIn;
typedef int (*RPixelShader)(void *ctx, const RPixelIn *in, float out[4]);

typedef struct RState {
    int zenable, zwrite, zfunc;
    /* stencil: D3DCMPFUNC, D3DSTENCILOP (1 keep, 2 zero, 3 replace, 4 incrsat, 5 decrsat,
     * 6 invert, 7 incr, 8 decr) for a failed stencil test, a failed depth test and a pass */
    int stencil, stencil_func, stencil_fail, stencil_zfail, stencil_pass;
    uint32_t stencil_ref, stencil_mask, stencil_writemask;
    int alphablend, srcblend, destblend, blendop;
    int alphatest, alpharef, alphafunc;
    int cull;                  /* 1 none, 2 cw, 3 ccw */
    int shade_flat;
    int specular;
    int fog, fog_mode;
    float fog_color[4];
    float fog_start, fog_end, fog_density;
    int fill_wireframe;
    uint32_t tfactor;
    uint32_t color_write_mask;
    RStage stage[R_MAX_TEX];
    RPixelShader ps;
    void *ps_ctx;
    /* The same pixel shader for a GPU backend: its WGSL (NULL when it has none), a key that
     * names it, and its constants. */
    const char *ps_wgsl;
    uint32_t ps_key;
    float ps_c[8][4];
} RState;

typedef struct RTarget {
    uint32_t color_addr;       /* guest address */
    int w, h, pitch;
    int format;                /* 22 X8R8G8B8, 21 A8R8G8B8, 23 R5G6B5, 24 X1R5G5B5, 25 A1R5G5B5 */
    float *depth;              /* w * h, host memory; may be NULL */
    uint8_t *stencil;          /* w * h, host memory; may be NULL */
    int vx, vy, vw, vh;        /* viewport for scissoring */
} RTarget;

/* Drawing goes through the current backend: the reference rasterizer below by default, or
 * one a host installs (the browser host's GPU recorder). */
void r_triangle(const RTarget *t, const RState *s, const RVertex *a, const RVertex *b, const RVertex *c);
void r_line(const RTarget *t, const RState *s, const RVertex *a, const RVertex *b);
void r_point(const RTarget *t, const RState *s, const RVertex *a);
void r_clear(const RTarget *t, int has_rect, int l, int tp, int r, int b, int color, uint32_t argb, int depth, float z,
             int stencil, uint8_t sval);
/* The frame in `t` is finished and about to be shown. The reference rasterizer has nothing to do. */
void r_present(const RTarget *t);

typedef struct RBackend {
    void (*triangle)(const RTarget *t, const RState *s, const RVertex *a, const RVertex *b, const RVertex *c);
    void (*line)(const RTarget *t, const RState *s, const RVertex *a, const RVertex *b);
    void (*point)(const RTarget *t, const RState *s, const RVertex *a);
    void (*clear)(const RTarget *t, int has_rect, int l, int tp, int r, int b, int color, uint32_t argb, int depth, float z,
                  int stencil, uint8_t sval);
    void (*present)(const RTarget *t);
    /* The guest is about to read the pixels at `addr` (a colour buffer's first byte), or has
     * written them. A backend that keeps colour buffers elsewhere brings them up to date. */
    void (*surface_read)(uint32_t addr);
    void (*surface_written)(uint32_t addr);
} RBackend;

void r_surface_read(uint32_t addr);
void r_surface_written(uint32_t addr);

/* Installs a backend; NULL restores the reference rasterizer. */
void r_set_backend(const RBackend *b);
const RBackend *r_backend(void);

/* The reference rasterizer itself, for backends and tests. */
extern const RBackend r_reference;

/* Twice the signed screen area of a triangle, or 0 when it is degenerate or culled by
 * `s->cull`; every backend culls by this rule. */
float r_triangle_area(const RState *s, const RVertex *a, const RVertex *b, const RVertex *c);
/* The texture level of detail the reference rasterizer uses for the whole triangle. */
float r_triangle_lod(const RState *s, const RVertex *a, const RVertex *b, const RVertex *c, float area);

/* Texture sampling used by the fixed-function stages and pixel shaders. */
void r_sample(const RStage *st, float u, float v, float lod, float out[4]);

/* Pixel format helpers. */
uint32_t r_read_argb(uint32_t addr, int format);
void r_write_argb(uint32_t addr, int format, uint32_t argb);
int r_bytes_per_pixel(int format);

#endif
