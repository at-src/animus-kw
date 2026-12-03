/* Draws Direct3D 8 scenes through the engine twice: with the reference rasterizer, then with
 * the GPU recorder executed by the page's WebGPU executor (host/web/gpu.js). Each reference
 * frame is handed to the page as RGBA; after each GPU frame the page reads the presented frame
 * back. The page compares the two (tests/test_gpu_browser.py). Built with Emscripten for the
 * web, PROXY_TO_PTHREAD, so the program runs on a worker and the page's main thread is free. */
#include <emscripten.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "audio.h"
#include "com.h"
#include "display.h"
#include "gpu.h"
#include "raster.h"
#include "win32.h"

const DispatchEntry g_dispatch_table[1] = { { 0, NULL } };
const uint32_t g_dispatch_count = 0;
const GuestImageBase g_guest_image_bases[] = { { 0, 0 } };

void register_all_imports(void);

enum { W = 160, H = 120 };

static Cpu *C;
static int g_scene, g_capture, g_failures;
static int32_t g_compared;   /* set by the page when it has compared every frame */

/* Reference frames go to the page; frames presented while the GPU draws are ignored here. */
void host_show_frame(const uint8_t *rgba, int w, int h, uint64_t frame) {
    (void)frame;
    if (!g_capture) return;
    MAIN_THREAD_EM_ASM({
        const p = $1 >>> 0;
        globalThis.parity.reference($0, HEAPU8.slice(p, p + $2 * $3 * 4), $2, $3);
    }, g_scene, rgba, w, h);
}
void host_poll_input(void) {}
int host_audio_room(void) { return 0; }
void host_audio_write(const float *s, int frames) { (void)s; (void)frames; }
int host_platform_init(int argc, char **argv) { (void)argc; (void)argv; return 0; }

static uint32_t method(uint32_t obj, int index, int n, ...) {
    uint32_t args[16];
    args[0] = obj;
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < n; i++) args[i + 1] = va_arg(ap, uint32_t);
    va_end(ap);
    return guest_call(C, R32(R32(obj) + 4u * (uint32_t)index), n + 1, args);
}

static uint32_t buf(uint32_t n) { return heap_alloc(n, 1); }
static uint32_t f32(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

/* IDirect3DDevice8 methods */
enum { PRESENT = 15, CREATETEXTURE = 20, BEGINSCENE = 34, ENDSCENE = 35, CLEAR = 36, SETTRANSFORM = 37,
       SETRENDERSTATE = 50, SETTEXTURE = 61, SETTSS = 63, DRAWUP = 72, SETVS = 76 };

static void rs(uint32_t dev, uint32_t state, uint32_t value) { method(dev, SETRENDERSTATE, 2, state, value); }
static void tss(uint32_t dev, uint32_t stage, uint32_t type, uint32_t value) { method(dev, SETTSS, 3, stage, type, value); }

static void check(uint32_t hr, const char *what) {
    if (hr != 0) { printf("parity: %s failed: 0x%08x\n", what, hr); g_failures++; }
}

/* The same starting state for every scene. */
static void reset(uint32_t dev) {
    rs(dev, 7, 1); rs(dev, 14, 1); rs(dev, 23, 4);           /* ZENABLE, ZWRITEENABLE, ZFUNC lessequal */
    rs(dev, 15, 0); rs(dev, 27, 0); rs(dev, 52, 0);          /* no alpha test, blending or stencil */
    rs(dev, 19, 2); rs(dev, 20, 1); rs(dev, 171, 1);         /* SRCBLEND one, DESTBLEND zero, BLENDOP add */
    rs(dev, 22, 1); rs(dev, 137, 0); rs(dev, 168, 0xf);      /* CULL none, LIGHTING off, all colour channels */
    rs(dev, 56, 8); rs(dev, 53, 1); rs(dev, 54, 1); rs(dev, 55, 1);
    method(dev, SETTEXTURE, 2, 0, 0);
    tss(dev, 0, 1, 3); tss(dev, 0, 2, 2); tss(dev, 0, 3, 0);  /* COLOROP SELECTARG2 = diffuse */
    tss(dev, 0, 4, 3); tss(dev, 0, 5, 2); tss(dev, 0, 6, 0);  /* ALPHAOP SELECTARG2 = diffuse */
    tss(dev, 0, 16, 1); tss(dev, 0, 17, 1);                    /* point filtering */
    tss(dev, 1, 1, 1);                                         /* stage 1 disabled */
    check(method(dev, CLEAR, 6, 0, 0, 1 | 2 | 4, 0xff203040u, f32(1.0f), 0), "Clear");
    check(method(dev, BEGINSCENE, 0), "BeginScene");
}

static void present(uint32_t dev) {
    check(method(dev, ENDSCENE, 0), "EndScene");
    check(method(dev, PRESENT, 4, 0, 0, 0, 0), "Present");
}

/* Pre-transformed vertices: x, y, z, rhw, diffuse (XYZRHW | DIFFUSE). */
typedef struct TV { float x, y, z, rhw; uint32_t c; } TV;
static void draw_tv(uint32_t dev, uint32_t type, uint32_t prims, const TV *v, int n) {
    uint32_t p = buf(20u * (uint32_t)n);
    for (int i = 0; i < n; i++) {
        uint32_t a = p + 20u * (uint32_t)i;
        W32(a, f32(v[i].x)); W32(a + 4, f32(v[i].y)); W32(a + 8, f32(v[i].z)); W32(a + 12, f32(v[i].rhw));
        W32(a + 16, v[i].c);
    }
    method(dev, SETVS, 1, 0x4 | 0x40);
    check(method(dev, DRAWUP, 4, type, prims, p, 20), "DrawPrimitiveUP");
    heap_free(p);
}

static const TV k_full[6] = { { 0, 0, .5f, 1, 0 }, { W, 0, .5f, 1, 0 }, { 0, H, .5f, 1, 0 },
                              { W, 0, .5f, 1, 0 }, { W, H, .5f, 1, 0 }, { 0, H, .5f, 1, 0 } };

static uint32_t make_texture(uint32_t dev, int w, int h, uint32_t (*texel)(int x, int y)) {
    uint32_t ptex = buf(4);
    check(method(dev, CREATETEXTURE, 7, (uint32_t)w, (uint32_t)h, 1, 0, 21, 1, ptex), "CreateTexture");
    uint32_t tex = R32(ptex), lr = buf(8);
    check(method(tex, 16, 4, 0, lr, 0, 0), "LockRect");
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) W32(R32(lr + 4) + (uint32_t)(y * (int)R32(lr) + 4 * x), texel(x, y));
    method(tex, 17, 1, 0);
    return tex;
}

/* 1: a Gouraud triangle with different rhw per vertex, so colours interpolate with
 * perspective, and a cleared rectangle. */
static void scene_triangle(uint32_t dev) {
    reset(dev);
    uint32_t rect = buf(16);
    W32(rect, 8); W32(rect + 4, 8); W32(rect + 8, 48); W32(rect + 12, 36);
    check(method(dev, CLEAR, 6, 1, rect, 1, 0xffffff00u, f32(1.0f), 0), "Clear rect");
    TV v[3] = { { 20, 110, .5f, 1, 0xffff0000u }, { 80, 6, .5f, .5f, 0xff00ff00u }, { 150, 100, .5f, .25f, 0xff0000ffu } };
    draw_tv(dev, 4, 1, v, 3);
    present(dev);
}

static uint32_t checker(int x, int y) { return ((x ^ y) & 1) ? 0xffffffffu : 0xffd02020u; }

/* 2: transformed, textured geometry: a floor quad in perspective with a wrapped, bilinearly
 * filtered checker texture modulated by the diffuse colour. */
static void scene_textured(uint32_t dev) {
    reset(dev);
    uint32_t tex = make_texture(dev, 8, 8, checker);
    method(dev, SETTEXTURE, 2, 0, tex);
    tss(dev, 0, 1, 4); tss(dev, 0, 2, 2); tss(dev, 0, 3, 0);  /* MODULATE texture, diffuse */
    tss(dev, 0, 16, 2); tss(dev, 0, 17, 2);                    /* linear filtering */
    float zn = 1, zf = 10, s = 1.5f, proj[16] = { 0 };
    proj[0] = s; proj[5] = s; proj[10] = zf / (zf - zn); proj[11] = 1; proj[14] = -zn * zf / (zf - zn);
    uint32_t m = buf(64);
    for (int i = 0; i < 16; i++) W32(m + 4u * (uint32_t)i, f32(proj[i]));
    check(method(dev, SETTRANSFORM, 2, 3, m), "SetTransform");
    /* XYZ | DIFFUSE | TEX1: x y z, colour, u v */
    struct { float x, y, z; uint32_t c; float u, v; } q[6] = {
        { -2, -1, 1.5f, 0xffffffffu, 0, 0 }, { 2, -1, 1.5f, 0xffffffffu, 3, 0 }, { -2, 1, 6, 0xff80ff80u, 0, 4 },
        { 2, -1, 1.5f, 0xffffffffu, 3, 0 }, { 2, 1, 6, 0xff8080ffu, 3, 4 }, { -2, 1, 6, 0xff80ff80u, 0, 4 } };
    uint32_t p = buf(sizeof q);
    memcpy(HP(p), q, sizeof q);
    method(dev, SETVS, 1, 0x2 | 0x40 | 0x100);
    check(method(dev, DRAWUP, 4, 4, 2, p, 24), "DrawPrimitiveUP");
    for (int i = 0; i < 16; i++) W32(m + 4u * (uint32_t)i, f32(i % 5 == 0 ? 1.0f : 0.0f));
    method(dev, SETTRANSFORM, 2, 3, m);
    present(dev);
    method(dev, SETTEXTURE, 2, 0, 0);
}

/* 3: alpha blending: a translucent quad (SRCALPHA, INVSRCALPHA) over an opaque triangle, then
 * an additive triangle (ONE, ONE). */
static void scene_blend(uint32_t dev) {
    reset(dev);
    TV tri[3] = { { 10, 110, .5f, 1, 0xffff0000u }, { 80, 10, .5f, 1, 0xffff0000u }, { 150, 110, .5f, 1, 0xffff0000u } };
    draw_tv(dev, 4, 1, tri, 3);
    rs(dev, 27, 1); rs(dev, 19, 5); rs(dev, 20, 6);
    TV q[6] = { { 30, 30, .4f, 1, 0x8000ff00u }, { 130, 30, .4f, 1, 0x8000ff00u }, { 30, 90, .4f, 1, 0x2000ffffu },
                { 130, 30, .4f, 1, 0x8000ff00u }, { 130, 90, .4f, 1, 0x2000ffffu }, { 30, 90, .4f, 1, 0x2000ffffu } };
    draw_tv(dev, 4, 2, q, 6);
    rs(dev, 19, 2); rs(dev, 20, 2);
    TV add[3] = { { 100, 5, .3f, 1, 0xff4040c0u }, { 155, 60, .3f, 1, 0xff4040c0u }, { 100, 115, .3f, 1, 0xff4040c0u } };
    draw_tv(dev, 4, 1, add, 3);
    present(dev);
}

static uint32_t holes(int x, int y) { return ((x + y) & 1) ? 0x00ffffffu : 0xffffffffu; }

/* 4: alpha test: a texture whose texels alternate between alpha 0 and 255, drawn with
 * ALPHAFUNC GREATEREQUAL 0x80, and a diffuse alpha ramp cut at the same reference. */
static void scene_alphatest(uint32_t dev) {
    reset(dev);
    uint32_t tex = make_texture(dev, 4, 4, holes);
    method(dev, SETTEXTURE, 2, 0, tex);
    tss(dev, 0, 1, 4); tss(dev, 0, 2, 2); tss(dev, 0, 3, 0);  /* colour: texture * diffuse */
    tss(dev, 0, 4, 2); tss(dev, 0, 5, 2);                      /* alpha: texture */
    rs(dev, 15, 1); rs(dev, 24, 0x80); rs(dev, 25, 7);
    struct { float x, y, z, rhw; uint32_t c; float u, v; } q[6] = {
        { 16, 8, .5f, 1, 0xff00ff00u, 0, 0 }, { 144, 8, .5f, 1, 0xff00ff00u, 1, 0 }, { 16, 72, .5f, 1, 0xff00ff00u, 0, 1 },
        { 144, 8, .5f, 1, 0xff00ff00u, 1, 0 }, { 144, 72, .5f, 1, 0xff00ff00u, 1, 1 }, { 16, 72, .5f, 1, 0xff00ff00u, 0, 1 } };
    uint32_t p = buf(sizeof q);
    memcpy(HP(p), q, sizeof q);
    method(dev, SETVS, 1, 0x4 | 0x40 | 0x100);
    check(method(dev, DRAWUP, 4, 4, 2, p, 28), "DrawPrimitiveUP");
    method(dev, SETTEXTURE, 2, 0, 0);
    tss(dev, 0, 1, 3); tss(dev, 0, 4, 3);                      /* diffuse colour and alpha */
    TV ramp[6] = { { 8, 80, .5f, 1, 0x00ff00ffu }, { 152, 80, .5f, 1, 0xffff00ffu }, { 8, 114, .5f, 1, 0x00ff00ffu },
                   { 152, 80, .5f, 1, 0xffff00ffu }, { 152, 114, .5f, 1, 0xffff00ffu }, { 8, 114, .5f, 1, 0x00ff00ffu } };
    draw_tv(dev, 4, 2, ramp, 6);
    present(dev);
}

/* 5: depth test: two triangles whose depths cross, drawn with ZFUNC LESSEQUAL, then one
 * behind both with ZFUNC GREATER. */
static void scene_depth(uint32_t dev) {
    reset(dev);
    TV a[3] = { { 10, 20, .2f, 1, 0xffff0000u }, { 150, 30, .8f, 1, 0xffff0000u }, { 70, 110, .5f, 1, 0xffff0000u } };
    TV b[3] = { { 10, 90, .8f, 1, 0xff0000ffu }, { 150, 100, .2f, 1, 0xff0000ffu }, { 90, 5, .5f, 1, 0xff0000ffu } };
    draw_tv(dev, 4, 1, a, 3);
    draw_tv(dev, 4, 1, b, 3);
    rs(dev, 23, 5);
    TV c[3] = { { 40, 40, .9f, 1, 0xff00ff00u }, { 120, 40, .9f, 1, 0xff00ff00u }, { 80, 80, .9f, 1, 0xff00ff00u } };
    draw_tv(dev, 4, 1, c, 3);
    present(dev);
}

/* 6: stencil: a triangle writes stencil 1 with REPLACE and colour writes off; a full-screen
 * quad drawn with STENCILFUNC EQUAL 1 lands only inside it. */
static void scene_stencil(uint32_t dev) {
    reset(dev);
    rs(dev, 52, 1); rs(dev, 56, 8); rs(dev, 55, 3); rs(dev, 57, 1); rs(dev, 168, 0);
    TV tri[3] = { { 30, 110, .5f, 1, 0xffff0000u }, { 80, 10, .5f, 1, 0xffff0000u }, { 130, 110, .5f, 1, 0xffff0000u } };
    draw_tv(dev, 4, 1, tri, 3);
    rs(dev, 168, 0xf); rs(dev, 56, 3); rs(dev, 55, 1); rs(dev, 7, 0);
    TV full[6];
    for (int i = 0; i < 6; i++) { full[i] = k_full[i]; full[i].c = 0xff00ff00u; }
    draw_tv(dev, 4, 2, full, 6);
    present(dev);
}

/* 7: the guest reads and writes the back buffer between draws: a triangle, then the back
 * buffer is locked and a band of it inverted, then a second triangle over the band. */
static void scene_lock(uint32_t dev) {
    reset(dev);
    TV a[3] = { { 10, 110, .5f, 1, 0xffff8000u }, { 80, 8, .5f, 1, 0xff00ff80u }, { 150, 110, .5f, 1, 0xff8000ffu } };
    draw_tv(dev, 4, 1, a, 3);
    uint32_t pback = buf(4), lr = buf(8);
    check(method(dev, 16, 3, 0, 0, pback), "GetBackBuffer");
    uint32_t back = R32(pback);
    check(method(back, 9, 3, lr, 0, 0), "LockRect back buffer");
    for (int y = 40; y < 70; y++)
        for (int x = 0; x < W; x++) {
            uint32_t p = R32(lr + 4) + (uint32_t)(y * (int)R32(lr) + 4 * x);
            W32(p, ~R32(p) | 0xff000000u);
        }
    check(method(back, 10, 0), "UnlockRect back buffer");
    method(back, 2, 0);                                        /* Release */
    TV b[3] = { { 60, 20, .4f, 1, 0xffffffffu }, { 100, 20, .4f, 1, 0xffffffffu }, { 80, 100, .4f, 1, 0xff000000u } };
    draw_tv(dev, 4, 1, b, 3);
    present(dev);
}

/* 8: render to texture: a triangle drawn into a render-target texture, which then textures a
 * full-screen quad on the back buffer. */
static void scene_rtt(uint32_t dev) {
    reset(dev);
    check(method(dev, ENDSCENE, 0), "EndScene");
    uint32_t ptex = buf(4), psurf = buf(4), pold = buf(4), pz = buf(4);
    check(method(dev, CREATETEXTURE, 7, 64, 64, 1, 1, 22, 0, ptex), "CreateTexture render target");
    uint32_t tex = R32(ptex);
    check(method(tex, 15, 2, 0, psurf), "GetSurfaceLevel");
    check(method(dev, 32, 1, pold), "GetRenderTarget");
    check(method(dev, 33, 1, pz), "GetDepthStencilSurface");
    check(method(dev, 31, 2, R32(psurf), 0), "SetRenderTarget texture");
    check(method(dev, BEGINSCENE, 0), "BeginScene");
    rs(dev, 7, 0);
    check(method(dev, CLEAR, 6, 0, 0, 1, 0xff102080u, f32(1.0f), 0), "Clear texture");
    TV t[3] = { { 4, 60, .5f, 1, 0xffffff00u }, { 32, 4, .5f, 1, 0xff00ffffu }, { 60, 60, .5f, 1, 0xffff00ffu } };
    draw_tv(dev, 4, 1, t, 3);
    check(method(dev, ENDSCENE, 0), "EndScene");
    check(method(dev, 31, 2, R32(pold), R32(pz)), "SetRenderTarget back buffer");
    check(method(dev, BEGINSCENE, 0), "BeginScene");
    method(dev, SETTEXTURE, 2, 0, tex);
    tss(dev, 0, 1, 2); tss(dev, 0, 2, 2);                      /* SELECTARG1 texture */
    struct { float x, y, z, rhw; uint32_t c; float u, v; } q[6] = {
        { 0, 0, .5f, 1, ~0u, 0, 0 }, { W, 0, .5f, 1, ~0u, 1, 0 }, { 0, H, .5f, 1, ~0u, 0, 1 },
        { W, 0, .5f, 1, ~0u, 1, 0 }, { W, H, .5f, 1, ~0u, 1, 1 }, { 0, H, .5f, 1, ~0u, 0, 1 } };
    uint32_t p = buf(sizeof q);
    memcpy(HP(p), q, sizeof q);
    method(dev, SETVS, 1, 0x4 | 0x40 | 0x100);
    check(method(dev, DRAWUP, 4, 4, 2, p, 28), "DrawPrimitiveUP");
    present(dev);
    method(dev, SETTEXTURE, 2, 0, 0);
    method(R32(pold), 2, 0);
    method(R32(pz), 2, 0);
    method(R32(psurf), 2, 0);
    method(tex, 2, 0);
}

/* 9: a ps.1.1 pixel shader: tex t0; mul r0, t0, v0; mad_sat r0, r0, c0, c2 (c2 defined in the
 * shader, c0 set by the program); cnd r0, r0.a, r0, c2. */
static void scene_pixelshader(uint32_t dev) {
    reset(dev);
    uint32_t tex = make_texture(dev, 4, 4, holes);
    method(dev, SETTEXTURE, 2, 0, tex);
    float c2[4] = { 0.25f, 0.5f, 0.75f, 0.25f };
    uint32_t c2w[4];
    memcpy(c2w, c2, sizeof c2w);
    const uint32_t code[] = {
        0xffff0101u,                                                  /* ps.1.1 */
        0x00000051u, 0xa00f0002u, c2w[0], c2w[1], c2w[2], c2w[3],     /* def c2 */
        0x00000042u, 0xb00f0000u,                                     /* tex t0 */
        0x00000005u, 0x800f0000u, 0xb0e40000u, 0x90e40000u,           /* mul r0, t0, v0 */
        0x00000004u, 0x801f0000u, 0x80e40000u, 0xa0e40000u, 0xa0e40002u, /* mad_sat r0, r0, c0, c2 */
        0x00000050u, 0x800f0000u, 0x80ff0000u, 0x80e40000u, 0xa0e40002u, /* cnd r0, r0.a, r0, c2 */
        0x0000ffffu,
    };
    uint32_t tokens = buf(sizeof code), handle = buf(4);
    memcpy(HP(tokens), code, sizeof code);
    check(method(dev, 87, 2, tokens, handle), "CreatePixelShader");
    float c0[4] = { 0.9f, 0.6f, 1.2f, 0.3f };
    uint32_t pc = buf(16);
    memcpy(HP(pc), c0, 16);
    check(method(dev, 91, 3, 0, pc, 1), "SetPixelShaderConstant");
    check(method(dev, 88, 1, R32(handle)), "SetPixelShader");
    struct { float x, y, z, rhw; uint32_t c; float u, v; } q[6] = {
        { 0, 0, .5f, 1, 0xffffffffu, 0, 0 }, { W, 0, .5f, 1, 0xff40ff40u, 2, 0 }, { 0, H, .5f, 1, 0xffff8040u, 0, 2 },
        { W, 0, .5f, 1, 0xff40ff40u, 2, 0 }, { W, H, .5f, 1, 0xff4040ffu, 2, 2 }, { 0, H, .5f, 1, 0xffff8040u, 0, 2 } };
    uint32_t p = buf(sizeof q);
    memcpy(HP(p), q, sizeof q);
    method(dev, SETVS, 1, 0x4 | 0x40 | 0x100);
    check(method(dev, DRAWUP, 4, 4, 2, p, 28), "DrawPrimitiveUP");
    present(dev);
    method(dev, 88, 1, 0);
    method(dev, SETTEXTURE, 2, 0, 0);
}

static void (*const k_scenes[])(uint32_t) = { scene_triangle, scene_textured, scene_blend, scene_alphatest,
                                              scene_depth, scene_stencil, scene_lock, scene_rtt, scene_pixelshader };
#define NSCENES (int)(sizeof k_scenes / sizeof k_scenes[0])

int main(void) {
    if (memory_init() != 0) return 2;
    register_all_imports();
    GuestThread *t = thread_create_record(0x100000);
    t_self = t;
    C = &t->cpu;
    HostFn create = import_lookup("d3d8.dll", "Direct3DCreate8");
    uint32_t arg = 220;
    uint32_t d3d = guest_call(C, thunk_register(create, "Direct3DCreate8"), 1, &arg);
    uint32_t pp = buf(52);
    W32(pp, W); W32(pp + 4, H); W32(pp + 8, 22); W32(pp + 12, 1); W32(pp + 20, 1);
    W32(pp + 28, 1); W32(pp + 32, 1); W32(pp + 36, 75);       /* windowed, auto depth D24S8 */
    uint32_t pdev = buf(4);
    check(method(d3d, 15, 6, 0, 1, 0x10010, 0x40, pp, pdev), "CreateDevice");
    uint32_t dev = R32(pdev);
    for (int pass = 0; pass < 2; pass++) {
        if (pass == 1 && !gpu_install()) {
            printf("parity: no WebGPU device\n");
            MAIN_THREAD_EM_ASM({ globalThis.parity.done(0, 1); });
            return 1;
        }
        g_capture = pass == 0;
        for (int i = 0; i < NSCENES; i++) {
            g_scene = i;
            k_scenes[i](dev);
            if (pass == 1) MAIN_THREAD_EM_ASM({ globalThis.parity.gpu($0); }, i);
        }
    }
    r_set_backend(NULL);
    /* The page reads the GPU frames back asynchronously; the program stays alive until it has
     * compared them, since the WebGPU device does not outlive the program's exit. */
    MAIN_THREAD_EM_ASM({ globalThis.parity.done($0, $1, HEAP32, $2 >>> 2); }, NSCENES, g_failures, &g_compared);
    for (int i = 0; i < 6000 && !__atomic_load_n(&g_compared, __ATOMIC_ACQUIRE); i++) usleep(10000);
    return 0;
}
