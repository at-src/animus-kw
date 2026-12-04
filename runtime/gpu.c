/* GPU recorder (gpu.h). Primitives that share a target, render state and textures are batched
 * into one draw. Triangles are culled here by the reference rasterizer's rule, so the GPU
 * draws them without culling. A vertex keeps its screen position and rhw; the GPU's vertex
 * shader turns them into clip coordinates (ndc.x * w, ndc.y * w, z * w, w) with w = 1 / rhw,
 * so attributes are interpolated perspective-correct as in the reference rasterizer. */
#include "gpu.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "win32.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <unistd.h>
/* The page answers a read-back asynchronously; the program's thread waits a little at a time. */
static void wait_a_little(void) { usleep(250); }
#endif

/* Vertex layout, GPU_VERTEX_FLOATS floats: x y z rhw, diffuse rgba, specular rgba,
 * eight (u, v) pairs, fog, level of detail, two unused. */
enum { V_POS = 0, V_DIFFUSE = 4, V_SPECULAR = 8, V_TEX = 12, V_FOG = 28, V_LOD = 29 };

/* A stream past these sizes is sent before Present. */
#define FLUSH_WORDS (8u << 20)
#define FLUSH_VERTS (1u << 20)

static GpuFlush g_flush;

static uint32_t *g_cmd;
static uint32_t g_ncmd, g_capcmd;
static float *g_vert;
static uint32_t g_nvert, g_capvert;

static RTarget g_target;
static int g_have_target;

/* Colour buffers the GPU draws into. `gpu_newer`: the GPU has pixels guest memory lacks;
 * `cpu_newer`: guest memory has pixels the GPU lacks (a new target starts so, which brings
 * whatever the guest put there). */
#define MAX_TARGETS 64
static struct { uint32_t addr; int w, h, pitch, format, gpu_newer, cpu_newer; } g_targets[MAX_TARGETS];
static int g_ntargets;

static int target_find(uint32_t addr) {
    for (int i = 0; i < g_ntargets; i++)
        if (g_targets[i].addr == addr) return i;
    return -1;
}

/* The open draw: still the last command, so primitives with the same state extend it. */
static int g_open;
static uint32_t g_open_at;
static int g_open_topology;
static RState g_open_state;
static uint32_t g_open_gen[R_MAX_TEX];

/* Pixel shader programs already sent, by key. */
#define MAX_PROGRAMS 512
static uint32_t g_programs[MAX_PROGRAMS];
static int g_nprograms;

static int uses_program(const RState *s) { return s->ps && s->ps_wgsl; }

/* Textures already sent: decoded texture address -> generation. */
#define TEX_SLOTS 4096
static struct { uintptr_t id; uint32_t gen; } g_sent[TEX_SLOTS];
static int g_nsent;

static int reserve(uint32_t words) {
    if (g_ncmd + words <= g_capcmd) return 1;
    uint32_t cap = g_capcmd ? g_capcmd : 1u << 16;
    while (cap < g_ncmd + words) cap *= 2;
    uint32_t *p = realloc(g_cmd, (size_t)cap * 4);
    if (!p) return 0;
    g_cmd = p;
    g_capcmd = cap;
    return 1;
}

static float *new_vertices(uint32_t n) {
    if (g_nvert + n > g_capvert) {
        uint32_t cap = g_capvert ? g_capvert : 1u << 12;
        while (cap < g_nvert + n) cap *= 2;
        float *p = realloc(g_vert, (size_t)cap * GPU_VERTEX_FLOATS * sizeof(float));
        if (!p) return NULL;
        g_vert = p;
        g_capvert = cap;
    }
    float *v = g_vert + (size_t)g_nvert * GPU_VERTEX_FLOATS;
    g_nvert += n;
    return v;
}

static uint32_t fbits(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

static void put(uint32_t w) { g_cmd[g_ncmd++] = w; }

static void send(void) {
    g_open = 0;
    if (g_ncmd && g_flush) g_flush(g_cmd, g_ncmd, g_vert, g_nvert);
    g_ncmd = 0;
    g_nvert = 0;
    g_have_target = 0;
}

static void flush_if_large(void) {
    if (g_ncmd > FLUSH_WORDS || g_nvert > FLUSH_VERTS) send();
}

static void upload_target(int i) {
    uint32_t n = (uint32_t)g_targets[i].w * (uint32_t)g_targets[i].h;
    if (!reserve(5 + n)) return;
    g_open = 0;
    put(GPU_UPLOAD);
    put(g_targets[i].addr);
    put((uint32_t)g_targets[i].w);
    put((uint32_t)g_targets[i].h);
    put((uint32_t)g_targets[i].format);
    int bpp = r_bytes_per_pixel(g_targets[i].format);
    for (int y = 0; y < g_targets[i].h; y++) {
        uint32_t row = g_targets[i].addr + (uint32_t)(y * g_targets[i].pitch);
        for (int x = 0; x < g_targets[i].w; x++) put(r_read_argb(row + (uint32_t)(x * bpp), g_targets[i].format));
    }
    g_targets[i].cpu_newer = 0;
}

static void use_target(const RTarget *t) {
    int i = target_find(t->color_addr);
    if (i < 0 || g_targets[i].w != t->w || g_targets[i].h != t->h || g_targets[i].format != t->format) {
        if (i < 0) {
            if (g_ntargets == MAX_TARGETS) { memmove(g_targets, g_targets + 1, sizeof g_targets[0] * (MAX_TARGETS - 1)); g_ntargets--; }
            i = g_ntargets++;
        }
        g_targets[i].addr = t->color_addr;
        g_targets[i].w = t->w;
        g_targets[i].h = t->h;
        g_targets[i].format = t->format;
        g_targets[i].gpu_newer = 0;
        g_targets[i].cpu_newer = 1;
        g_have_target = 0;
    }
    g_targets[i].pitch = t->pitch;
    int switched = !(g_have_target && g_target.color_addr == t->color_addr && g_target.w == t->w && g_target.h == t->h &&
                     g_target.format == t->format && g_target.depth == t->depth);
    if (switched) {
        if (!reserve(6)) return;
    g_open = 0;
    put(GPU_TARGET);
    put(t->color_addr);
    put((uint32_t)t->w);
    put((uint32_t)t->h);
    put((uint32_t)t->format);
    put((uint32_t)(uintptr_t)t->depth);
    g_target = *t;
    g_have_target = 1;
    }
    /* The target's pixels go up after its TARGET command, so the executor has the target. */
    if (g_targets[i].cpu_newer) upload_target(i);
    g_targets[i].gpu_newer = 1;
}

/* ------------------------------------------------------------------ textures */

static int sent_slot(uintptr_t id) {
    unsigned h = (unsigned)((id >> 4) * 2654435761u) % TEX_SLOTS;
    for (int i = 0; i < TEX_SLOTS; i++) {
        unsigned k = (h + (unsigned)i) % TEX_SLOTS;
        if (g_sent[k].id == id || g_sent[k].id == 0) return (int)k;
    }
    return -1;
}

static int texture_usable(const RTexture *t) { return t && t->levels > 0 && t->level[0]; }

static void upload(const RTexture *t) {
    uintptr_t id = (uintptr_t)t;
    int k = sent_slot(id);
    if (k >= 0 && g_sent[k].id == id && g_sent[k].gen == t->generation) return;
    if (k < 0 || (g_sent[k].id == 0 && g_nsent >= TEX_SLOTS * 3 / 4)) {
        /* The table is full: forget it; the executor replaces textures it already has. */
        memset(g_sent, 0, sizeof g_sent);
        g_nsent = 0;
        k = sent_slot(id);
    }
    uint32_t words = 4;
    for (int l = 0; l < t->levels; l++) words += 2 + (uint32_t)t->lw[l] * (uint32_t)t->lh[l];
    if (!reserve(words)) return;
    g_open = 0;
    put(GPU_TEXTURE);
    put((uint32_t)id);
    put(t->generation);
    put((uint32_t)t->levels);
    for (int l = 0; l < t->levels; l++) {
        uint32_t n = (uint32_t)t->lw[l] * (uint32_t)t->lh[l];
        put((uint32_t)t->lw[l]);
        put((uint32_t)t->lh[l]);
        memcpy(g_cmd + g_ncmd, t->level[l], (size_t)n * 4);
        g_ncmd += n;
    }
    if (g_sent[k].id == 0) g_nsent++;
    g_sent[k].id = id;
    g_sent[k].gen = t->generation;
}

/* The stages the texture cascade runs: up to the first disabled one. */
static int active_stages(const RState *s) {
    int n = 0;
    while (n < R_MAX_TEX && s->stage[n].colorop > 1) n++;
    return n;
}

/* The stages whose textures a draw reads: all of them for a pixel shader. */
static int texture_stages(const RState *s) { return uses_program(s) ? R_MAX_TEX : active_stages(s); }

static void send_program(uint32_t key, const char *wgsl) {
    for (int i = 0; i < g_nprograms; i++)
        if (g_programs[i] == key) return;
    uint32_t n = (uint32_t)strlen(wgsl), words = (n + 3) / 4;
    if (!reserve(3 + words)) return;
    g_open = 0;
    put(GPU_PROGRAM);
    put(key);
    put(n);
    memset(g_cmd + g_ncmd, 0, (size_t)words * 4);
    memcpy(g_cmd + g_ncmd, wgsl, n);
    g_ncmd += words;
    if (g_nprograms == MAX_PROGRAMS) g_nprograms = 0;   /* the executor keeps what it has */
    g_programs[g_nprograms++] = key;
}

/* ------------------------------------------------------------------ draws */

static void begin_draw(const RTarget *t, const RState *s, int topology) {
    int n = active_stages(s), ntex = texture_stages(s), prog = uses_program(s);
    for (int i = 0; i < ntex; i++)
        if (texture_usable(s->stage[i].texture)) upload(s->stage[i].texture);
    if (prog) send_program(s->ps_key, s->ps_wgsl);
    if (!reserve(8 + GPU_PIPELINE_WORDS + R_MAX_TEX + GPU_UNIFORM_WORDS + 1)) return;
    g_open_at = g_ncmd;
    put(GPU_DRAW);
    put((uint32_t)topology);
    put(g_nvert);
    put(0);
    /* Scissor: triangles stay inside the viewport, lines and points inside the target. */
    int x0 = 0, y0 = 0, x1 = t->w, y1 = t->h;
    if (topology == GPU_TRIANGLES) {
        if (t->vx > x0) x0 = t->vx;
        if (t->vy > y0) y0 = t->vy;
        if (t->vx + t->vw < x1) x1 = t->vx + t->vw;
        if (t->vy + t->vh < y1) y1 = t->vy + t->vh;
    }
    if (x1 < x0) x1 = x0;
    if (y1 < y0) y1 = y0;
    put((uint32_t)x0); put((uint32_t)y0); put((uint32_t)x1); put((uint32_t)y1);
    /* pipeline */
    put((uint32_t)s->alphablend); put((uint32_t)s->srcblend); put((uint32_t)s->destblend); put((uint32_t)s->blendop);
    put((uint32_t)(s->zenable && t->depth)); put((uint32_t)s->zwrite); put((uint32_t)s->zfunc);
    put((uint32_t)(s->stencil && t->stencil)); put((uint32_t)s->stencil_func); put((uint32_t)s->stencil_fail);
    put((uint32_t)s->stencil_zfail); put((uint32_t)s->stencil_pass);
    put(s->stencil_ref); put(s->stencil_mask); put(s->stencil_writemask); put(s->color_write_mask);
    /* textures */
    for (int i = 0; i < R_MAX_TEX; i++) {
        const RTexture *tx = i < ntex ? s->stage[i].texture : NULL;
        put(texture_usable(tx) ? (uint32_t)(uintptr_t)tx : 0);
        g_open_gen[i] = texture_usable(tx) ? tx->generation : 0;
    }
    /* uniforms */
    put((uint32_t)((s->specular ? 1 : 0) | (s->fog ? 2 : 0) | (s->alphatest ? 4 : 0)));
    put((uint32_t)s->alpharef);
    put((uint32_t)s->alphafunc);
    put(s->tfactor);
    for (int k = 0; k < 4; k++) put(fbits(s->fog_color[k]));
    put(fbits((float)t->w));
    put(fbits((float)t->h));
    put(0); put(0);
    for (int i = 0; i < R_MAX_TEX; i++) {
        const RStage *st = &s->stage[i];
        int stop = i >= n;
        put(stop ? 0 : (uint32_t)st->colorop);
        put((uint32_t)st->colorarg1); put((uint32_t)st->colorarg2); put((uint32_t)st->colorarg0);
        put((uint32_t)st->alphaop);
        put((uint32_t)st->alphaarg1); put((uint32_t)st->alphaarg2); put((uint32_t)st->alphaarg0);
        put((uint32_t)st->result_temp);
        put((uint32_t)(st->texcoord & 7));
        put((uint32_t)st->address_u); put((uint32_t)st->address_v);
        put((uint32_t)st->mag); put((uint32_t)st->min); put((uint32_t)st->mip);
        put((!stop || prog) && texture_usable(st->texture) ? 1u : 0u);
    }
    for (int i = 0; i < 8; i++)
        for (int k = 0; k < 4; k++) put(fbits(s->ps_c[i][k]));
    put(prog ? s->ps_key : 0);
    g_open = 1;
    g_open_topology = topology;
    g_open_state = *s;
}

static int same_draw(const RState *s, int topology) {
    if (!g_open || g_open_topology != topology || memcmp(&g_open_state, s, sizeof *s) != 0) return 0;
    int n = texture_stages(s);
    for (int i = 0; i < n; i++) {
        const RTexture *tx = s->stage[i].texture;
        if ((texture_usable(tx) ? tx->generation : 0) != g_open_gen[i]) return 0;
    }
    return 1;
}

/* Returns room for `n` vertices of a primitive in a draw with this state. */
static float *primitive(const RTarget *t, const RState *s, int topology, uint32_t n) {
    flush_if_large();
    use_target(t);
    if (!same_draw(s, topology)) {
        g_open = 0;
        begin_draw(t, s, topology);
        if (!g_open) return NULL;
    }
    float *v = new_vertices(n);
    if (!v) return NULL;
    g_cmd[g_open_at + 3] += n;
    return v;
}

static void vertex(float *o, const RVertex *v, const RVertex *colors, float x, float y, float rhw, float lod) {
    memset(o, 0, GPU_VERTEX_FLOATS * sizeof(float));
    o[V_POS] = x;
    o[V_POS + 1] = y;
    o[V_POS + 2] = v->z;
    o[V_POS + 3] = rhw > 0 && isfinite(rhw) ? rhw : 1.0f;
    memcpy(o + V_DIFFUSE, colors->diffuse, 16);
    memcpy(o + V_SPECULAR, colors->specular, 16);
    for (int i = 0; i < R_MAX_TEX; i++) { o[V_TEX + 2 * i] = v->tex[i][0]; o[V_TEX + 2 * i + 1] = v->tex[i][1]; }
    o[V_FOG] = v->fog;
    o[V_LOD] = lod;
}

static void gpu_line(const RTarget *t, const RState *s, const RVertex *a, const RVertex *b) {
    float *v = primitive(t, s, GPU_LINES, 2);
    if (!v) return;
    /* The reference rasterizer steps along the line linearly and truncates to the pixel, so the
     * GPU line runs through pixel centres with rhw 1. */
    vertex(v, a, a, a->x + 0.5f, a->y + 0.5f, 1, 0);
    vertex(v + GPU_VERTEX_FLOATS, b, b, b->x + 0.5f, b->y + 0.5f, 1, 0);
}

static void gpu_point(const RTarget *t, const RState *s, const RVertex *a) {
    float *v = primitive(t, s, GPU_POINTS, 1);
    if (!v) return;
    vertex(v, a, a, (float)(int)a->x + 0.5f, (float)(int)a->y + 0.5f, 1, 0);
}

static void gpu_triangle(const RTarget *t, const RState *s, const RVertex *a, const RVertex *b, const RVertex *c) {
    float area = r_triangle_area(s, a, b, c);
    if (area == 0) return;
    if (s->fill_wireframe) { gpu_line(t, s, a, b); gpu_line(t, s, b, c); gpu_line(t, s, c, a); return; }
    float lod = r_triangle_lod(s, a, b, c, area);
    float *v = primitive(t, s, GPU_TRIANGLES, 3);
    if (!v) return;
    /* Flat shading takes the colours of the first vertex. */
    vertex(v, a, a, a->x, a->y, a->rhw, lod);
    vertex(v + GPU_VERTEX_FLOATS, b, s->shade_flat ? a : b, b->x, b->y, b->rhw, lod);
    vertex(v + 2 * GPU_VERTEX_FLOATS, c, s->shade_flat ? a : c, c->x, c->y, c->rhw, lod);
}

static void gpu_clear(const RTarget *t, int has_rect, int l, int tp, int r, int b, int color, uint32_t argb, int depth,
                      float z, int stencil, uint8_t sval) {
    int x0 = t->vx, y0 = t->vy, x1 = t->vx + t->vw, y1 = t->vy + t->vh;
    if (has_rect) { if (l > x0) x0 = l; if (tp > y0) y0 = tp; if (r < x1) x1 = r; if (b < y1) y1 = b; }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > t->w) x1 = t->w;
    if (y1 > t->h) y1 = t->h;
    int flags = (color ? 1 : 0) | (depth && t->depth ? 2 : 0) | (stencil && t->stencil ? 4 : 0);
    if (x0 >= x1 || y0 >= y1 || !flags) return;
    flush_if_large();
    use_target(t);
    if (!reserve(9)) return;
    g_open = 0;
    put(GPU_CLEAR);
    put((uint32_t)x0); put((uint32_t)y0); put((uint32_t)x1); put((uint32_t)y1);
    put((uint32_t)flags);
    put(argb);
    put(fbits(z));
    put(sval);
}

/* The guest reads a colour buffer the GPU drew into: send everything recorded, then wait while
 * the page copies the target's pixels into guest memory. */
static void gpu_surface_read(uint32_t addr) {
    int i = target_find(addr);
    if (i < 0 || !g_targets[i].gpu_newer) return;
    if (!reserve(8)) return;
    volatile int32_t done = 0;   /* this call's own flag: the page writes it, this thread waits on it */
    g_open = 0;
    put(GPU_READBACK);
    put(addr);
    put((uint32_t)g_targets[i].w);
    put((uint32_t)g_targets[i].h);
    put((uint32_t)g_targets[i].format);
    put((uint32_t)(uintptr_t)HP(addr));
    put((uint32_t)g_targets[i].pitch);
    put((uint32_t)(uintptr_t)&done);
    send();
    g_targets[i].gpu_newer = 0;
    if (!g_flush) return;
    /* Up to about 30 s: a software adapter on a large target can take seconds. */
    int k = 0;
    for (; k < 120000 && !__atomic_load_n(&done, __ATOMIC_ACQUIRE); k++) {
#ifdef __EMSCRIPTEN__
        wait_a_little();
#endif
    }
    if (!__atomic_load_n(&done, __ATOMIC_ACQUIRE))
        log_event("gpu", "{\"readback_timeout\":%u,\"size\":[%d,%d]}", addr, g_targets[i].w, g_targets[i].h);
}

/* The guest wrote a colour buffer: the GPU takes its pixels before it next draws there. */
static void gpu_surface_written(uint32_t addr) {
    int i = target_find(addr);
    if (i < 0) return;
    g_targets[i].cpu_newer = 1;
    g_targets[i].gpu_newer = 0;
    if (g_have_target && g_target.color_addr == addr) g_have_target = 0;
}

static void gpu_present(const RTarget *t) {
    if (!reserve(5)) return;
    g_open = 0;
    put(GPU_PRESENT);
    put(t->color_addr);
    put((uint32_t)t->w);
    put((uint32_t)t->h);
    put((uint32_t)t->format);
    send();
}

const RBackend gpu_backend = { gpu_triangle, gpu_line, gpu_point, gpu_clear, gpu_present, gpu_surface_read,
                                 gpu_surface_written };

void gpu_set_flush(GpuFlush flush) { g_flush = flush; }

/* ------------------------------------------------------------------ the browser's executor */

#ifdef __EMSCRIPTEN__
/* Runs on the page's main thread, synchronously, so the stream stays valid while it is read. */
static void web_flush(const uint32_t *cmds, uint32_t nwords, const float *verts, uint32_t nverts) {
    MAIN_THREAD_EM_ASM({
        const gpu = globalThis.animusGpu;
        if (gpu) gpu.execute(HEAPU8.buffer, $0 >>> 0, $1 >>> 0, $2 >>> 0, $3 >>> 0);
    }, cmds, nwords, verts, nverts);
}

int gpu_install(void) {
    int ready = MAIN_THREAD_EM_ASM_INT({ return globalThis.animusGpu && globalThis.animusGpu.device ? 1 : 0; });
    if (!ready) return 0;
    if (!g_flush) g_flush = web_flush;
    r_set_backend(&gpu_backend);
    log_event("d3d8", "{\"backend\":\"webgpu\"}");
    return 1;
}
#else
int gpu_install(void) { return 0; }
#endif
