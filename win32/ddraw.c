/* DirectDraw: the DirectDraw object, surfaces, palettes and clippers.
 *
 * One vtable per interface family covers every version (1, 2, 4, 7): later versions only add
 * methods at the end, and the DDSURFACEDESC/DDSURFACEDESC2 fields used here sit at the same
 * offsets. Surface pixels live in guest memory so Lock hands the game a pointer it can use.
 * The primary surface is shown on Flip, and after a Blt or Unlock that touches it.
 */
#include "com.h"
#include "display.h"

#define DD "ddraw.dll"

#define DD_OK 0u
#define DDERR_GENERIC 0x80004005u
#define DDERR_INVALIDPARAMS 0x80070057u
#define DDERR_UNSUPPORTED 0x80004001u
#define DDERR_NOTFOUND 0x887600ffu
#define DDERR_NOCLIPLIST 0x887600cdu
#define DDERR_NOCOLORKEY 0x887600d7u
#define DDERR_NOPALETTEATTACHED 0x887601b8u
#define DDERR_NOCLIPPERATTACHED 0x88760230u
#define DDERR_WASSTILLDRAWING 0x8876021cu
#define DDENUMRET_OK 1u

#define DDSD_CAPS 0x1u
#define DDSD_HEIGHT 0x2u
#define DDSD_WIDTH 0x4u
#define DDSD_PITCH 0x8u
#define DDSD_BACKBUFFERCOUNT 0x20u
#define DDSD_LPSURFACE 0x800u
#define DDSD_PIXELFORMAT 0x1000u
#define DDSD_CKSRCBLT 0x10000u

#define DDSCAPS_BACKBUFFER 0x4u
#define DDSCAPS_COMPLEX 0x8u
#define DDSCAPS_FLIP 0x10u
#define DDSCAPS_FRONTBUFFER 0x20u
#define DDSCAPS_OFFSCREENPLAIN 0x40u
#define DDSCAPS_PRIMARYSURFACE 0x200u
#define DDSCAPS_SYSTEMMEMORY 0x800u
#define DDSCAPS_TEXTURE 0x1000u
#define DDSCAPS_3DDEVICE 0x2000u
#define DDSCAPS_VIDEOMEMORY 0x4000u
#define DDSCAPS_ZBUFFER 0x20000u

#define DDPF_PALETTEINDEXED8 0x20u
#define DDPF_RGB 0x40u

#define DDBLT_COLORFILL 0x400u
#define DDBLT_KEYSRC 0x8000u
#define DDBLT_KEYSRCOVERRIDE 0x10000u
#define DDBLTFAST_SRCCOLORKEY 0x1u

#define DDCKEY_SRCBLT 0x8u

typedef struct DDPalette DDPalette;

typedef struct DDSurface {
    int refs;
    uint32_t obj;
    Surface surf;
    uint32_t caps;
    uint32_t bits;                 /* owned pixel memory */
    struct DDSurface *back;        /* attached back buffer of a flipping chain */
    struct DDSurface *front;
    DDPalette *palette;
    uint32_t palette_obj;
    uint32_t clipper_obj;
    int has_src_key;
    uint32_t src_key_lo, src_key_hi;
    uint32_t dc;
    int locked;
} DDSurface;

struct DDPalette {
    int refs;
    uint32_t obj;
    uint32_t entries[256];         /* XRGB */
    int count;
    uint32_t caps;
};

typedef struct DDClipper {
    int refs;
    uint32_t obj;
    uint32_t hwnd;
} DDClipper;

typedef struct DDraw {
    int refs;
    uint32_t obj;
    uint32_t hwnd;
    uint32_t coop;
    int mode_w, mode_h, mode_bpp;
    DDSurface *primary;
} DDraw;

static uint32_t g_vt_ddraw, g_vt_surface, g_vt_palette, g_vt_clipper;
static DDraw *g_ddraw;
static double g_last_present;

extern double guest_seconds(void);
uint32_t gdi_surface_dc(Surface *s);
void gdi_surface_dc_release(uint32_t hdc);
uint32_t window_main(void);

static void init_vtables(void);
static void dd_QueryInterface_versioned(Cpu *c);

/* ------------------------------------------------------------------ helpers */

static int bpp_bytes(int bpp) { return bpp == 24 ? 3 : bpp / 8; }

static void write_pixel_format(uint32_t p, int bpp) {
    memset(HP(p), 0, 32);
    W32(p, 32);
    W32(p + 12, (uint32_t)bpp);
    if (bpp == 8) {
        W32(p + 4, DDPF_RGB | DDPF_PALETTEINDEXED8);
    } else if (bpp == 16) {
        W32(p + 4, DDPF_RGB);
        W32(p + 16, 0xf800); W32(p + 20, 0x07e0); W32(p + 24, 0x001f);
    } else {
        W32(p + 4, DDPF_RGB);
        W32(p + 16, 0xff0000); W32(p + 20, 0x00ff00); W32(p + 24, 0x0000ff);
    }
}

static void write_desc(DDSurface *s, uint32_t d) {
    uint32_t size = R32(d);
    if (size < 108) size = 108;
    memset(HP(d + 4), 0, size - 4);
    W32(d + 4, DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_LPSURFACE |
                   (s->back ? DDSD_BACKBUFFERCOUNT : 0));
    W32(d + 8, (uint32_t)s->surf.h);
    W32(d + 12, (uint32_t)s->surf.w);
    W32(d + 16, (uint32_t)s->surf.pitch);
    W32(d + 20, s->back ? 1 : 0);
    W32(d + 36, s->surf.addr);
    if (s->has_src_key) { W32(d + 64, s->src_key_lo); W32(d + 68, s->src_key_hi); }
    write_pixel_format(d + 72, s->surf.bpp);
    W32(d + 104, s->caps);
}

/* An 8-bpp surface with no palette of its own maps its indices through the primary's
 * current palette, as GDI does for a DC on such a surface. */
static void sync_palette(DDSurface *s) {
    if (s->palette) memcpy(s->surf.palette, s->palette->entries, sizeof s->surf.palette);
    else if (s->surf.bpp == 8) memcpy(s->surf.palette, g_screen.palette, sizeof s->surf.palette);
}

static DDSurface *surface_new(int w, int h, int bpp, uint32_t caps) {
    DDSurface *s = calloc(1, sizeof *s);
    s->refs = 1;
    s->caps = caps;
    s->surf.w = w;
    s->surf.h = h;
    s->surf.bpp = bpp;
    s->surf.pitch = (w * bpp_bytes(bpp) + 7) & ~7;
    s->bits = heap_alloc((uint32_t)(s->surf.pitch * h), 1);
    s->surf.addr = s->bits;
    if (!s->bits) { free(s); return NULL; }
    s->obj = com_object(g_vt_surface, s);
    return s;
}

static void present_primary(int force) {
    if (!g_ddraw || !g_ddraw->primary) return;
    double t = guest_seconds();
    if (!force && t - g_last_present < 0.008) return;
    g_last_present = t;
    DDSurface *p = g_ddraw->primary;
    sync_palette(p);
    display_present(&p->surf);
}

static DDSurface *surf(uint32_t obj) { return com_host(obj); }

/* ------------------------------------------------------------------ IUnknown for each kind */

static uint32_t addref_any(uint32_t obj) {
    int *refs = com_host(obj);
    if (!refs) return 0;
    return (uint32_t)++*refs;
}

static void release_surface(DDSurface *s) {
    if (--s->refs > 0) return;
    if (g_ddraw && g_ddraw->primary == s) g_ddraw->primary = NULL;
    if (s->back && s->back->front == s) { s->back->front = NULL; release_surface(s->back); }
    com_object_free(s->obj);
    if (s->bits) heap_free(s->bits);
    free(s);
}

/* ------------------------------------------------------------------ IDirectDraw */

static const char *IID_DD1 = "6C14DB80-A733-11CE-A521-0020AF0BE560";
static const char *IID_DD2 = "B3A6F3E0-2B43-11CF-A2DE-00AA00B93356";
static const char *IID_DD4 = "9C59509A-39BD-11D1-8C4A-00C04FD930C5";
static const char *IID_DD7 = "15E65EC0-3B9C-11D2-B92F-00609797EA5B";
static const char *IID_UNKNOWN = "00000000-0000-0000-C000-000000000046";

static void dd_QueryInterface(Cpu *c) {
    uint32_t iid = ARG(1), out = ARG(2);
    if (guid_eq(iid, IID_DD1) || guid_eq(iid, IID_DD2) || guid_eq(iid, IID_DD4) || guid_eq(iid, IID_DD7) ||
        guid_eq(iid, IID_UNKNOWN)) {
        addref_any(ARG(0));
        W32(out, ARG(0));
        RET(3, S_OK);
    }
    log_event("ddraw", "{\"query_interface\":\"%08x\",\"supported\":false}", R32(iid));
    W32(out, 0);
    RET(3, E_NOINTERFACE);
}

static void dd_AddRef(Cpu *c) { RET(1, addref_any(ARG(0))); }

static void dd_Release(Cpu *c) {
    DDraw *d = com_host(ARG(0));
    if (!d) RET(1, 0);
    int r = --d->refs;
    RET(1, (uint32_t)(r < 0 ? 0 : r));
}

static void dd_Compact(Cpu *c) { RET(1, DD_OK); }

static void dd_CreateClipper(Cpu *c) {
    DDClipper *k = calloc(1, sizeof *k);
    k->refs = 1;
    k->obj = com_object(g_vt_clipper, k);
    W32(ARG(2), k->obj);
    RET(4, DD_OK);
}

static void dd_CreatePalette(Cpu *c) {
    uint32_t flags = ARG(1), entries = ARG(2), out = ARG(3);
    DDPalette *p = calloc(1, sizeof *p);
    p->refs = 1;
    p->caps = flags;
    p->count = (flags & 4) ? 256 : (flags & 2) ? 16 : (flags & 1) ? 4 : 256;   /* DDPCAPS_8BIT, 4BIT, 2BIT */
    for (int i = 0; i < p->count && entries; i++) {
        uint32_t e = R32(entries + 4 * (uint32_t)i);   /* PALETTEENTRY r, g, b, flags */
        p->entries[i] = ((e & 0xff) << 16) | (e & 0xff00) | ((e >> 16) & 0xff);
    }
    p->obj = com_object(g_vt_palette, p);
    W32(out, p->obj);
    RET(4, DD_OK);
}

static void dd_CreateSurface(Cpu *c) {
    DDraw *d = com_host(ARG(0));
    uint32_t desc = ARG(1), out = ARG(2);
    uint32_t flags = R32(desc + 4);
    uint32_t caps = (flags & DDSD_CAPS) ? R32(desc + 104) : 0;
    int w = (flags & DDSD_WIDTH) ? (int)R32(desc + 12) : 0;
    int h = (flags & DDSD_HEIGHT) ? (int)R32(desc + 8) : 0;
    int bpp = d && d->mode_bpp ? d->mode_bpp : 16;
    if (flags & DDSD_PIXELFORMAT) {
        uint32_t pf = desc + 72;
        uint32_t pflags = R32(pf + 4);
        bpp = (pflags & DDPF_PALETTEINDEXED8) ? 8 : (int)R32(pf + 12);
        if (!bpp) bpp = 16;
    }
    if (caps & DDSCAPS_ZBUFFER) bpp = (flags & DDSD_PIXELFORMAT) && R32(desc + 72 + 12) ? (int)R32(desc + 72 + 12) : 16;
    if (caps & DDSCAPS_PRIMARYSURFACE) {
        w = d && d->mode_w ? d->mode_w : (g_screen.w ? g_screen.w : 640);
        h = d && d->mode_h ? d->mode_h : (g_screen.h ? g_screen.h : 480);
        bpp = d && d->mode_bpp ? d->mode_bpp : (g_screen.bpp ? g_screen.bpp : 16);
    }
    if (w <= 0 || h <= 0) {
        log_event("ddraw", "{\"create_surface\":\"no size\",\"flags\":%u,\"caps\":%u}", flags, caps);
        RET(4, DDERR_INVALIDPARAMS);
    }
    DDSurface *s = surface_new(w, h, bpp, caps);
    if (!s) RET(4, E_OUTOFMEMORY);
    if (flags & DDSD_CKSRCBLT) { s->has_src_key = 1; s->src_key_lo = R32(desc + 64); s->src_key_hi = R32(desc + 68); }
    if (caps & DDSCAPS_PRIMARYSURFACE) {
        s->caps |= DDSCAPS_FRONTBUFFER | DDSCAPS_VIDEOMEMORY;
        if (d) d->primary = s;
        memcpy(s->surf.palette, g_screen.palette, sizeof s->surf.palette);
        if ((flags & DDSD_BACKBUFFERCOUNT) && R32(desc + 20) >= 1) {
            DDSurface *b = surface_new(w, h, bpp, DDSCAPS_BACKBUFFER | DDSCAPS_VIDEOMEMORY | (caps & DDSCAPS_3DDEVICE));
            s->back = b;
            b->front = s;
        }
    }
    log_event("ddraw", "{\"create_surface\":[%d,%d,%d],\"caps\":%u,\"back\":%s}", w, h, bpp, s->caps,
              s->back ? "true" : "false");
    W32(out, s->obj);
    RET(4, DD_OK);
}

static void dd_DuplicateSurface(Cpu *c) {
    DDSurface *s = surf(ARG(1));
    if (!s) RET(3, DDERR_INVALIDPARAMS);
    DDSurface *n = surface_new(s->surf.w, s->surf.h, s->surf.bpp, s->caps & ~DDSCAPS_PRIMARYSURFACE);
    memcpy(HP(n->surf.addr), HP(s->surf.addr), (size_t)(s->surf.pitch * s->surf.h));
    W32(ARG(2), n->obj);
    RET(3, DD_OK);
}

static void dd_EnumDisplayModes(Cpu *c) {
    uint32_t context = ARG(3), cb = ARG(4);
    static const int modes[][3] = { {640, 480, 8}, {800, 600, 8}, {1024, 768, 8}, {640, 480, 16}, {800, 600, 16},
                                    {1024, 768, 16}, {1280, 1024, 16}, {640, 480, 32}, {800, 600, 32},
                                    {1024, 768, 32}, {1280, 1024, 32} };
    uint32_t desc = heap_alloc(124, 1);
    for (size_t i = 0; i < sizeof modes / sizeof modes[0]; i++) {
        memset(HP(desc), 0, 124);
        W32(desc, 124);
        W32(desc + 4, DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT | 0x40000u);
        W32(desc + 8, (uint32_t)modes[i][1]);
        W32(desc + 12, (uint32_t)modes[i][0]);
        W32(desc + 16, (uint32_t)(modes[i][0] * modes[i][2] / 8));
        W32(desc + 24, 60);
        write_pixel_format(desc + 72, modes[i][2]);
        uint32_t args[2] = { desc, context };
        if (guest_call(c, cb, 2, args) == 0) break;   /* DDENUMRET_CANCEL */
    }
    heap_free(desc);
    RET(5, DD_OK);
}

static void dd_EnumSurfaces(Cpu *c) { RET(5, DD_OK); }
static void dd_FlipToGDISurface(Cpu *c) { RET(1, DD_OK); }

static void write_caps(uint32_t p) {
    uint32_t size = R32(p);
    if (size < 4 || size > 400) size = 316;
    memset(HP(p + 4), 0, size - 4);
    W32(p + 4, 0x00000040u | 0x00000400u | 0x00002000u | 0x00004000u);   /* BLT, BLTSTRETCH-ish, COLORKEY, PALETTE */
    W32(p + 8, 0x00000200u);
    W32(p + 12, 0x00000001u | 0x00000004u);           /* dwCKeyCaps: SRCBLT */
    if (size > 64) {
        W32(p + 60, 64u << 20);                       /* dwVidMemTotal */
        W32(p + 64, 48u << 20);                       /* dwVidMemFree */
    }
}

static void dd_GetCaps(Cpu *c) {
    if (ARG(1)) write_caps(ARG(1));
    if (ARG(2)) write_caps(ARG(2));
    RET(3, DD_OK);
}

static void dd_GetDisplayMode(Cpu *c) {
    DDraw *d = com_host(ARG(0));
    uint32_t desc = ARG(1);
    int w = d && d->mode_w ? d->mode_w : 800, h = d && d->mode_h ? d->mode_h : 600, bpp = d && d->mode_bpp ? d->mode_bpp : 32;
    uint32_t size = R32(desc) < 108 ? 108 : R32(desc);
    memset(HP(desc + 4), 0, size - 4);
    W32(desc + 4, DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT);
    W32(desc + 8, (uint32_t)h);
    W32(desc + 12, (uint32_t)w);
    W32(desc + 16, (uint32_t)(w * bpp / 8));
    W32(desc + 24, 60);
    write_pixel_format(desc + 72, bpp);
    RET(2, DD_OK);
}

static void dd_GetFourCCCodes(Cpu *c) { if (ARG(1)) W32(ARG(1), 0); RET(3, DD_OK); }

static void dd_GetGDISurface(Cpu *c) {
    DDraw *d = com_host(ARG(0));
    if (!d || !d->primary) RET(2, DDERR_NOTFOUND);
    d->primary->refs++;
    W32(ARG(1), d->primary->obj);
    RET(2, DD_OK);
}

static void dd_GetMonitorFrequency(Cpu *c) { W32(ARG(1), 60); RET(2, DD_OK); }
static void dd_GetScanLine(Cpu *c) { W32(ARG(1), (uint32_t)((uint64_t)(guest_seconds() * 60 * 525) % 480)); RET(2, DD_OK); }
static void dd_GetVerticalBlankStatus(Cpu *c) { W32(ARG(1), 0); RET(2, DD_OK); }
static void dd_Initialize(Cpu *c) { RET(2, DD_OK); }
static void dd_RestoreDisplayMode(Cpu *c) { RET(1, DD_OK); }

static void dd_SetCooperativeLevel(Cpu *c) {
    DDraw *d = com_host(ARG(0));
    if (d) { d->hwnd = ARG(1); d->coop = ARG(2); }
    log_event("ddraw", "{\"cooperative_level\":%u}", ARG(2));
    RET(3, DD_OK);
}

static void set_mode(DDraw *d, int w, int h, int bpp) {
    d->mode_w = w;
    d->mode_h = h;
    d->mode_bpp = bpp;
    display_set_mode(w, h, bpp);
    log_event("ddraw", "{\"display_mode\":[%d,%d,%d]}", w, h, bpp);
}

/* IDirectDraw::SetDisplayMode has three arguments; IDirectDraw2 and later have five, so
 * the two versions get separate vtables. */
static void dd_SetDisplayMode(Cpu *c) {
    DDraw *d = com_host(ARG(0));
    if (d) set_mode(d, (int)ARG(1), (int)ARG(2), (int)ARG(3));
    RET(4, DD_OK);
}

static void dd_SetDisplayMode2(Cpu *c) {
    DDraw *d = com_host(ARG(0));
    if (d) set_mode(d, (int)ARG(1), (int)ARG(2), (int)ARG(3));
    RET(6, DD_OK);
}

static void dd_WaitForVerticalBlank(Cpu *c) { RET(3, DD_OK); }

static void dd_GetAvailableVidMem(Cpu *c) {
    if (ARG(2)) W32(ARG(2), 64u << 20);
    if (ARG(3)) W32(ARG(3), 48u << 20);
    RET(4, DD_OK);
}

static void dd_GetSurfaceFromDC(Cpu *c) { RET(3, DDERR_NOTFOUND); }
static void dd_RestoreAllSurfaces(Cpu *c) { RET(1, DD_OK); }
static void dd_TestCooperativeLevel(Cpu *c) { RET(1, DD_OK); }

static void dd_GetDeviceIdentifier(Cpu *c) {
    memset(HP(ARG(1)), 0, 1072);
    snprintf((char *)HP(ARG(1)), 512, "animus");
    snprintf((char *)HP(ARG(1) + 512), 512, "Animus display");
    RET(3, DD_OK);
}

/* ------------------------------------------------------------------ surfaces: blits */

static int key_match(const DDSurface *s, uint32_t px, uint32_t lo, uint32_t hi) {
    (void)s;
    return px >= lo && px <= hi;
}

static uint32_t read_px(const Surface *s, int32_t x, int32_t y) {
    uint32_t a = s->addr + (uint32_t)(y * s->pitch) + (uint32_t)(x * bpp_bytes(s->bpp));
    switch (s->bpp) {
    case 8: return R8(a);
    case 16: return R16(a);
    case 24: return (uint32_t)R8(a) | (uint32_t)R8(a + 1) << 8 | (uint32_t)R8(a + 2) << 16;
    default: return R32(a);
    }
}

static void write_px(Surface *s, int32_t x, int32_t y, uint32_t v) {
    uint32_t a = s->addr + (uint32_t)(y * s->pitch) + (uint32_t)(x * bpp_bytes(s->bpp));
    switch (s->bpp) {
    case 8: W8(a, (uint8_t)v); break;
    case 16: W16(a, (uint16_t)v); break;
    case 24: W8(a, (uint8_t)v); W8(a + 1, (uint8_t)(v >> 8)); W8(a + 2, (uint8_t)(v >> 16)); break;
    default: W32(a, v); break;
    }
}

static uint32_t convert_px(uint32_t v, int from, int to, const uint32_t *pal) {
    if (from == to) return v;
    uint32_t rgb;
    if (from == 8) rgb = pal[v & 0xff];
    else if (from == 16) {
        uint32_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
        rgb = ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
    } else rgb = v & 0xffffff;
    if (to == 16) return ((rgb >> 8) & 0xf800) | ((rgb >> 5) & 0x07e0) | ((rgb >> 3) & 0x1f);
    if (to == 8) return 0;
    return rgb;
}

static void read_rect(uint32_t p, const Surface *s, int32_t *l, int32_t *t, int32_t *r, int32_t *b) {
    if (p) { *l = (int32_t)R32(p); *t = (int32_t)R32(p + 4); *r = (int32_t)R32(p + 8); *b = (int32_t)R32(p + 12); }
    else { *l = 0; *t = 0; *r = s->w; *b = s->h; }
}

static void do_blt(DDSurface *dst, int32_t dl, int32_t dt, int32_t dr, int32_t db,
                   DDSurface *src, int32_t sl, int32_t st, int32_t sr, int32_t sb, int use_key,
                   uint32_t key_lo, uint32_t key_hi) {
    int32_t dw = dr - dl, dh = db - dt, sw = sr - sl, sh = sb - st;
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0) return;
    Surface *D = &dst->surf;
    const Surface *S = &src->surf;
    sync_palette(src);
    int same_size = dw == sw && dh == sh;
    int bytes = bpp_bytes(D->bpp);
    for (int32_t y = 0; y < dh; y++) {
        int32_t Y = dt + y;
        if (Y < 0 || Y >= D->h) continue;
        int32_t sy = st + (same_size ? y : y * sh / dh);
        if (sy < 0 || sy >= S->h) continue;
        if (!use_key && same_size && D->bpp == S->bpp) {
            int32_t x0 = dl, x1 = dr, s0 = sl;
            if (x0 < 0) { s0 -= x0; x0 = 0; }
            if (x1 > D->w) x1 = D->w;
            if (s0 + (x1 - x0) > S->w) x1 = x0 + (S->w - s0);
            if (x1 > x0)
                memmove(HP(D->addr + (uint32_t)(Y * D->pitch) + (uint32_t)(x0 * bytes)),
                        HP(S->addr + (uint32_t)(sy * S->pitch) + (uint32_t)(s0 * bytes)), (size_t)((x1 - x0) * bytes));
            continue;
        }
        for (int32_t x = 0; x < dw; x++) {
            int32_t X = dl + x;
            if (X < 0 || X >= D->w) continue;
            int32_t sx = sl + (same_size ? x : x * sw / dw);
            if (sx < 0 || sx >= S->w) continue;
            uint32_t v = read_px(S, sx, sy);
            if (use_key && key_match(src, v, key_lo, key_hi)) continue;
            write_px(D, X, Y, convert_px(v, S->bpp, D->bpp, S->palette));
        }
    }
}

static void fill(DDSurface *dst, int32_t l, int32_t t, int32_t r, int32_t b, uint32_t color) {
    Surface *D = &dst->surf;
    if (l < 0) l = 0;
    if (t < 0) t = 0;
    if (r > D->w) r = D->w;
    if (b > D->h) b = D->h;
    for (int32_t y = t; y < b; y++) {
        if (D->bpp == 8) { memset(HP(D->addr + (uint32_t)(y * D->pitch) + (uint32_t)l), (int)(color & 0xff), (size_t)(r - l)); continue; }
        for (int32_t x = l; x < r; x++) write_px(D, x, y, color);
    }
}

static int is_primary(DDSurface *s) { return g_ddraw && s == g_ddraw->primary; }

static void s_Blt(Cpu *c) {
    DDSurface *d = surf(ARG(0)), *s = surf(ARG(2));
    uint32_t flags = ARG(4), fx = ARG(5);
    if (!d) RET(6, DDERR_INVALIDPARAMS);
    int32_t dl, dt, dr, db;
    read_rect(ARG(1), &d->surf, &dl, &dt, &dr, &db);
    if (flags & DDBLT_COLORFILL) {
        fill(d, dl, dt, dr, db, fx ? R32(fx + 80) : 0);
    } else if (s) {
        int32_t sl, st, sr, sb;
        read_rect(ARG(3), &s->surf, &sl, &st, &sr, &sb);
        int use_key = 0;
        uint32_t lo = 0, hi = 0;
        if ((flags & DDBLT_KEYSRCOVERRIDE) && fx) { use_key = 1; lo = R32(fx + 68 + 16); hi = R32(fx + 72 + 16); }
        else if ((flags & DDBLT_KEYSRC) && s->has_src_key) { use_key = 1; lo = s->src_key_lo; hi = s->src_key_hi; }
        do_blt(d, dl, dt, dr, db, s, sl, st, sr, sb, use_key, lo, hi);
    }
    if (is_primary(d)) present_primary(0);
    RET(6, DD_OK);
}

static void s_BltFast(Cpu *c) {
    DDSurface *d = surf(ARG(0)), *s = surf(ARG(3));
    if (!d || !s) RET(6, DDERR_INVALIDPARAMS);
    int32_t x = (int32_t)ARG(1), y = (int32_t)ARG(2);
    int32_t sl, st, sr, sb;
    read_rect(ARG(4), &s->surf, &sl, &st, &sr, &sb);
    int use_key = (ARG(5) & DDBLTFAST_SRCCOLORKEY) && s->has_src_key;
    do_blt(d, x, y, x + (sr - sl), y + (sb - st), s, sl, st, sr, sb, use_key, s->src_key_lo, s->src_key_hi);
    if (is_primary(d)) present_primary(0);
    RET(6, DD_OK);
}

static void s_BltBatch(Cpu *c) { RET(4, DDERR_UNSUPPORTED); }

/* ------------------------------------------------------------------ surfaces: the rest */

static const char *IID_S1 = "6C14DB81-A733-11CE-A521-0020AF0BE560";
static const char *IID_S2 = "57805885-6EEC-11CF-9441-A82303C10E27";
static const char *IID_S3 = "DA044E00-69B2-11D0-A1D5-00AA00B8DFBB";
static const char *IID_S4 = "0B2B8630-AD35-11D0-8EA6-00609797EA5B";
static const char *IID_S7 = "06675A80-3B9B-11D2-B92F-00609797EA5B";

static void s_QueryInterface(Cpu *c) {
    uint32_t iid = ARG(1), out = ARG(2);
    if (guid_eq(iid, IID_S1) || guid_eq(iid, IID_S2) || guid_eq(iid, IID_S3) || guid_eq(iid, IID_S4) ||
        guid_eq(iid, IID_S7) || guid_eq(iid, IID_UNKNOWN)) {
        addref_any(ARG(0));
        W32(out, ARG(0));
        RET(3, S_OK);
    }
    log_event("ddraw", "{\"surface_query_interface\":\"%08x\",\"supported\":false}", R32(iid));
    W32(out, 0);
    RET(3, E_NOINTERFACE);
}

static void s_AddRef(Cpu *c) { RET(1, addref_any(ARG(0))); }

static void s_Release(Cpu *c) {
    DDSurface *s = surf(ARG(0));
    if (!s) RET(1, 0);
    int left = s->refs - 1;
    release_surface(s);
    RET(1, (uint32_t)(left < 0 ? 0 : left));
}

static void s_AddAttachedSurface(Cpu *c) {
    DDSurface *s = surf(ARG(0)), *a = surf(ARG(1));
    if (!s || !a) RET(2, DDERR_INVALIDPARAMS);
    if (!(a->caps & DDSCAPS_ZBUFFER)) { s->back = a; a->front = s; a->refs++; }
    RET(2, DD_OK);
}

static void s_AddOverlayDirtyRect(Cpu *c) { RET(2, DDERR_UNSUPPORTED); }
static void s_DeleteAttachedSurface(Cpu *c) { RET(3, DD_OK); }

static void s_EnumAttachedSurfaces(Cpu *c) {
    DDSurface *s = surf(ARG(0));
    if (s && s->back) {
        s->back->refs++;
        uint32_t desc = heap_alloc(124, 1);
        W32(desc, 124);
        write_desc(s->back, desc);
        uint32_t args[3] = { s->back->obj, desc, ARG(1) };
        guest_call(c, ARG(2), 3, args);
        heap_free(desc);
    }
    RET(3, DD_OK);
}

static void s_EnumOverlayZOrders(Cpu *c) { RET(4, DD_OK); }

static void s_Flip(Cpu *c) {
    DDSurface *s = surf(ARG(0));
    if (!s) RET(3, DDERR_INVALIDPARAMS);
    DDSurface *b = surf(ARG(1));
    if (!b) b = s->back;
    if (b) {
        /* Swap the memory of the front and back buffers; the objects keep their roles. */
        uint32_t t = s->surf.addr; s->surf.addr = b->surf.addr; b->surf.addr = t;
        uint32_t tb = s->bits; s->bits = b->bits; b->bits = tb;
    }
    if (is_primary(s)) present_primary(1);
    RET(3, DD_OK);
}

static void s_GetAttachedSurface(Cpu *c) {
    DDSurface *s = surf(ARG(0));
    uint32_t caps = R32(ARG(1));
    if (!s) RET(3, DDERR_INVALIDPARAMS);
    if ((caps & DDSCAPS_BACKBUFFER) || (caps & DDSCAPS_FLIP) || caps == 0) {
        if (s->back) {
            s->back->refs++;
            W32(ARG(2), s->back->obj);
            RET(3, DD_OK);
        }
    }
    log_event("ddraw", "{\"get_attached_surface\":%u,\"found\":false}", caps);
    W32(ARG(2), 0);
    RET(3, DDERR_NOTFOUND);
}

static void s_GetBltStatus(Cpu *c) { RET(2, DD_OK); }

static void s_GetCaps(Cpu *c) {
    DDSurface *s = surf(ARG(0));
    W32(ARG(1), s ? s->caps : 0);
    RET(2, DD_OK);
}

static void s_GetClipper(Cpu *c) {
    DDSurface *s = surf(ARG(0));
    if (!s || !s->clipper_obj) RET(2, DDERR_NOCLIPPERATTACHED);
    W32(ARG(1), s->clipper_obj);
    RET(2, DD_OK);
}

static void s_GetColorKey(Cpu *c) {
    DDSurface *s = surf(ARG(0));
    if (!s || !s->has_src_key) RET(3, DDERR_NOCOLORKEY);
    W32(ARG(2), s->src_key_lo);
    W32(ARG(2) + 4, s->src_key_hi);
    RET(3, DD_OK);
}

static void s_GetDC(Cpu *c) {
    DDSurface *s = surf(ARG(0));
    if (!s) RET(2, DDERR_INVALIDPARAMS);
    sync_palette(s);
    if (!s->dc) s->dc = gdi_surface_dc(&s->surf);
    W32(ARG(1), s->dc);
    RET(2, DD_OK);
}

static void s_ReleaseDC(Cpu *c) {
    DDSurface *s = surf(ARG(0));
    if (s && s->dc) { gdi_surface_dc_release(s->dc); s->dc = 0; }
    if (s && is_primary(s)) present_primary(0);
    RET(2, DD_OK);
}

static void s_GetFlipStatus(Cpu *c) { RET(2, DD_OK); }
static void s_GetOverlayPosition(Cpu *c) { RET(3, DDERR_UNSUPPORTED); }

static void s_GetPalette(Cpu *c) {
    DDSurface *s = surf(ARG(0));
    if (!s || !s->palette) RET(2, DDERR_NOPALETTEATTACHED);
    s->palette->refs++;
    W32(ARG(1), s->palette_obj);
    RET(2, DD_OK);
}

static void s_GetPixelFormat(Cpu *c) {
    DDSurface *s = surf(ARG(0));
    write_pixel_format(ARG(1), s ? s->surf.bpp : 16);
    RET(2, DD_OK);
}

static void s_GetSurfaceDesc(Cpu *c) {
    DDSurface *s = surf(ARG(0));
    if (!s) RET(2, DDERR_INVALIDPARAMS);
    write_desc(s, ARG(1));
    RET(2, DD_OK);
}

static void s_Initialize(Cpu *c) { RET(3, DD_OK); }
static void s_IsLost(Cpu *c) { RET(1, DD_OK); }

static void s_Lock(Cpu *c) {
    DDSurface *s = surf(ARG(0));
    if (!s) RET(5, DDERR_INVALIDPARAMS);
    uint32_t desc = ARG(2);
    write_desc(s, desc);
    if (ARG(1)) {   /* a sub-rectangle: point at its first pixel */
        int32_t l = (int32_t)R32(ARG(1)), t = (int32_t)R32(ARG(1) + 4);
        W32(desc + 36, s->surf.addr + (uint32_t)(t * s->surf.pitch) + (uint32_t)(l * bpp_bytes(s->surf.bpp)));
    }
    s->locked = 1;
    RET(5, DD_OK);
}

static void s_Unlock(Cpu *c) {
    DDSurface *s = surf(ARG(0));
    if (s) {
        s->locked = 0;
        if (is_primary(s)) present_primary(0);
    }
    RET(2, DD_OK);
}

static void s_Restore(Cpu *c) { RET(1, DD_OK); }

static void s_SetClipper(Cpu *c) {
    DDSurface *s = surf(ARG(0));
    if (s) s->clipper_obj = ARG(1);
    RET(2, DD_OK);
}

static void s_SetColorKey(Cpu *c) {
    DDSurface *s = surf(ARG(0));
    if (!s) RET(3, DDERR_INVALIDPARAMS);
    if (ARG(1) & DDCKEY_SRCBLT) {
        if (ARG(2)) { s->has_src_key = 1; s->src_key_lo = R32(ARG(2)); s->src_key_hi = R32(ARG(2) + 4); }
        else s->has_src_key = 0;
    }
    RET(3, DD_OK);
}

static void s_SetOverlayPosition(Cpu *c) { RET(3, DDERR_UNSUPPORTED); }

static void s_SetPalette(Cpu *c) {
    DDSurface *s = surf(ARG(0));
    DDPalette *p = com_host(ARG(1));
    if (!s) RET(2, DDERR_INVALIDPARAMS);
    s->palette = p;
    s->palette_obj = ARG(1);
    if (p) p->refs++;
    if (s->back) { s->back->palette = p; s->back->palette_obj = ARG(1); }
    sync_palette(s);
    if (is_primary(s)) memcpy(g_screen.palette, s->surf.palette, sizeof g_screen.palette);
    RET(2, DD_OK);
}

static void s_UpdateOverlay(Cpu *c) { RET(6, DDERR_UNSUPPORTED); }
static void s_UpdateOverlayDisplay(Cpu *c) { RET(2, DDERR_UNSUPPORTED); }
static void s_UpdateOverlayZOrder(Cpu *c) { RET(3, DDERR_UNSUPPORTED); }

static void s_GetDDInterface(Cpu *c) {
    if (g_ddraw) { g_ddraw->refs++; W32(ARG(1), g_ddraw->obj); RET(2, DD_OK); }
    RET(2, DDERR_GENERIC);
}

static void s_PageLock(Cpu *c) { RET(2, DD_OK); }
static void s_PageUnlock(Cpu *c) { RET(2, DD_OK); }
static void s_SetSurfaceDesc(Cpu *c) { RET(3, DDERR_UNSUPPORTED); }
static void s_SetPrivateData(Cpu *c) { RET(5, DD_OK); }
static void s_GetPrivateData(Cpu *c) { RET(4, DDERR_NOTFOUND); }
static void s_FreePrivateData(Cpu *c) { RET(2, DD_OK); }
static void s_GetUniquenessValue(Cpu *c) { W32(ARG(1), 1); RET(2, DD_OK); }
static void s_ChangeUniquenessValue(Cpu *c) { RET(1, DD_OK); }
static void s_SetPriority(Cpu *c) { RET(2, DD_OK); }
static void s_GetPriority(Cpu *c) { W32(ARG(1), 0); RET(2, DD_OK); }
static void s_SetLOD(Cpu *c) { RET(2, DD_OK); }
static void s_GetLOD(Cpu *c) { W32(ARG(1), 0); RET(2, DD_OK); }

/* ------------------------------------------------------------------ palettes */

static void p_QueryInterface(Cpu *c) { W32(ARG(2), 0); RET(3, E_NOINTERFACE); }
static void p_AddRef(Cpu *c) { RET(1, addref_any(ARG(0))); }

static void p_Release(Cpu *c) {
    DDPalette *p = com_host(ARG(0));
    if (!p) RET(1, 0);
    int r = --p->refs;
    RET(1, (uint32_t)(r < 0 ? 0 : r));
}

static void p_GetCaps(Cpu *c) { DDPalette *p = com_host(ARG(0)); W32(ARG(1), p ? p->caps : 0); RET(2, DD_OK); }

static void p_GetEntries(Cpu *c) {
    DDPalette *p = com_host(ARG(0));
    if (!p) RET(5, DDERR_INVALIDPARAMS);
    for (uint32_t i = 0; i < ARG(3) && ARG(2) + i < 256; i++) {
        uint32_t v = p->entries[ARG(2) + i];
        W32(ARG(4) + 4 * i, ((v >> 16) & 0xff) | (v & 0xff00) | ((v & 0xff) << 16));
    }
    RET(5, DD_OK);
}

static void p_Initialize(Cpu *c) { RET(4, DD_OK); }

static void p_SetEntries(Cpu *c) {
    DDPalette *p = com_host(ARG(0));
    if (!p) RET(5, DDERR_INVALIDPARAMS);
    for (uint32_t i = 0; i < ARG(3) && ARG(2) + i < 256; i++) {
        uint32_t e = R32(ARG(4) + 4 * i);
        p->entries[ARG(2) + i] = ((e & 0xff) << 16) | (e & 0xff00) | ((e >> 16) & 0xff);
    }
    if (g_ddraw && g_ddraw->primary && g_ddraw->primary->palette == p) {
        sync_palette(g_ddraw->primary);
        memcpy(g_screen.palette, p->entries, sizeof g_screen.palette);
        present_primary(0);
    }
    RET(5, DD_OK);
}

/* ------------------------------------------------------------------ clippers */

static void k_QueryInterface(Cpu *c) { W32(ARG(2), 0); RET(3, E_NOINTERFACE); }
static void k_AddRef(Cpu *c) { RET(1, addref_any(ARG(0))); }
static void k_Release(Cpu *c) { DDClipper *k = com_host(ARG(0)); RET(1, k ? (uint32_t)(--k->refs < 0 ? 0 : k->refs) : 0); }
static void k_GetClipList(Cpu *c) { RET(4, DDERR_NOCLIPLIST); }
static void k_GetHWnd(Cpu *c) { DDClipper *k = com_host(ARG(0)); W32(ARG(1), k ? k->hwnd : 0); RET(2, DD_OK); }
static void k_Initialize(Cpu *c) { RET(3, DD_OK); }
static void k_IsClipListChanged(Cpu *c) { W32(ARG(1), 0); RET(2, DD_OK); }
static void k_SetClipList(Cpu *c) { RET(3, DD_OK); }
static void k_SetHWnd(Cpu *c) { DDClipper *k = com_host(ARG(0)); if (k) k->hwnd = ARG(2); RET(3, DD_OK); }

/* ------------------------------------------------------------------ vtables and creation */

#define M(f) { #f, f }

static void init_vtables(void) {
    if (g_vt_ddraw) return;
    /* IDirectDraw7 order; IDirectDraw uses the first 23 with a three-argument SetDisplayMode. */
    static const ComMethod dd[] = {
        {"QueryInterface", dd_QueryInterface_versioned}, {"AddRef", dd_AddRef}, {"Release", dd_Release},
        {"Compact", dd_Compact}, {"CreateClipper", dd_CreateClipper}, {"CreatePalette", dd_CreatePalette},
        {"CreateSurface", dd_CreateSurface}, {"DuplicateSurface", dd_DuplicateSurface},
        {"EnumDisplayModes", dd_EnumDisplayModes}, {"EnumSurfaces", dd_EnumSurfaces},
        {"FlipToGDISurface", dd_FlipToGDISurface}, {"GetCaps", dd_GetCaps}, {"GetDisplayMode", dd_GetDisplayMode},
        {"GetFourCCCodes", dd_GetFourCCCodes}, {"GetGDISurface", dd_GetGDISurface},
        {"GetMonitorFrequency", dd_GetMonitorFrequency}, {"GetScanLine", dd_GetScanLine},
        {"GetVerticalBlankStatus", dd_GetVerticalBlankStatus}, {"Initialize", dd_Initialize},
        {"RestoreDisplayMode", dd_RestoreDisplayMode}, {"SetCooperativeLevel", dd_SetCooperativeLevel},
        {"SetDisplayMode", dd_SetDisplayMode}, {"WaitForVerticalBlank", dd_WaitForVerticalBlank},
        {"GetAvailableVidMem", dd_GetAvailableVidMem}, {"GetSurfaceFromDC", dd_GetSurfaceFromDC},
        {"RestoreAllSurfaces", dd_RestoreAllSurfaces}, {"TestCooperativeLevel", dd_TestCooperativeLevel},
        {"GetDeviceIdentifier", dd_GetDeviceIdentifier}, {"StartModeTest", NULL}, {"EvaluateMode", NULL},
    };
    g_vt_ddraw = com_vtable("IDirectDraw", dd, (int)(sizeof dd / sizeof dd[0]));
    static const ComMethod sf[] = {
        M(s_QueryInterface), M(s_AddRef), M(s_Release), M(s_AddAttachedSurface), M(s_AddOverlayDirtyRect),
        M(s_Blt), M(s_BltBatch), M(s_BltFast), M(s_DeleteAttachedSurface), M(s_EnumAttachedSurfaces),
        M(s_EnumOverlayZOrders), M(s_Flip), M(s_GetAttachedSurface), M(s_GetBltStatus), M(s_GetCaps),
        M(s_GetClipper), M(s_GetColorKey), M(s_GetDC), M(s_GetFlipStatus), M(s_GetOverlayPosition),
        M(s_GetPalette), M(s_GetPixelFormat), M(s_GetSurfaceDesc), M(s_Initialize), M(s_IsLost), M(s_Lock),
        M(s_ReleaseDC), M(s_Restore), M(s_SetClipper), M(s_SetColorKey), M(s_SetOverlayPosition),
        M(s_SetPalette), M(s_Unlock), M(s_UpdateOverlay), M(s_UpdateOverlayDisplay), M(s_UpdateOverlayZOrder),
        M(s_GetDDInterface), M(s_PageLock), M(s_PageUnlock), M(s_SetSurfaceDesc), M(s_SetPrivateData),
        M(s_GetPrivateData), M(s_FreePrivateData), M(s_GetUniquenessValue), M(s_ChangeUniquenessValue),
        M(s_SetPriority), M(s_GetPriority), M(s_SetLOD), M(s_GetLOD),
    };
    g_vt_surface = com_vtable("IDirectDrawSurface", sf, (int)(sizeof sf / sizeof sf[0]));
    static const ComMethod pl[] = {
        M(p_QueryInterface), M(p_AddRef), M(p_Release), M(p_GetCaps), M(p_GetEntries), M(p_Initialize), M(p_SetEntries),
    };
    g_vt_palette = com_vtable("IDirectDrawPalette", pl, (int)(sizeof pl / sizeof pl[0]));
    static const ComMethod cl[] = {
        M(k_QueryInterface), M(k_AddRef), M(k_Release), M(k_GetClipList), M(k_GetHWnd), M(k_Initialize),
        M(k_IsClipListChanged), M(k_SetClipList), M(k_SetHWnd),
    };
    g_vt_clipper = com_vtable("IDirectDrawClipper", cl, (int)(sizeof cl / sizeof cl[0]));
}

/* IDirectDraw (version 1) has a three-argument SetDisplayMode; later versions five. The
 * object starts with the version-1 table and switches on QueryInterface for a later IID. */
static uint32_t g_vt_ddraw2;

static uint32_t ddraw_vtable_for(int version) {
    init_vtables();
    if (version == 1) return g_vt_ddraw;
    if (!g_vt_ddraw2) {
        g_vt_ddraw2 = misc_alloc(30 * 4);
        memcpy(HP(g_vt_ddraw2), HP(g_vt_ddraw), 30 * 4);
        char *name = malloc(64);
        snprintf(name, 64, "IDirectDraw2::SetDisplayMode");
        W32(g_vt_ddraw2 + 21 * 4, thunk_register(dd_SetDisplayMode2, name));
    }
    return g_vt_ddraw2;
}

static uint32_t ddraw_create(int version) {
    init_vtables();
    if (!g_ddraw) {
        g_ddraw = calloc(1, sizeof *g_ddraw);
        g_ddraw->obj = com_object(ddraw_vtable_for(1), g_ddraw);
    }
    g_ddraw->refs++;
    uint32_t vt = ddraw_vtable_for(version);
    if (R32(g_ddraw->obj) != vt) {
        uint32_t o = com_object(vt, g_ddraw);
        return o;
    }
    return g_ddraw->obj;
}

static void dd_QueryInterface_versioned(Cpu *c) {
    uint32_t iid = ARG(1), out = ARG(2);
    int v = guid_eq(iid, IID_DD1) ? 1 : guid_eq(iid, IID_DD2) ? 2 : guid_eq(iid, IID_DD4) ? 4 :
            guid_eq(iid, IID_DD7) ? 7 : guid_eq(iid, IID_UNKNOWN) ? 1 : 0;
    if (!v) { dd_QueryInterface(c); return; }
    W32(out, ddraw_create(v));
    RET(3, S_OK);
}

WINAPI_FN(DirectDrawCreate) {
    uint32_t obj = ddraw_create(1);
    W32(ARG(1), obj);
    log_event("ddraw", "{\"create\":1}");
    RET(3, DD_OK);
}

WINAPI_FN(DirectDrawCreateEx) {
    uint32_t obj = ddraw_create(7);
    W32(ARG(1), obj);
    log_event("ddraw", "{\"create\":7}");
    RET(4, DD_OK);
}

WINAPI_FN(DirectDrawEnumerateA) {
    static uint32_t desc, name;
    if (!desc) { desc = guest_strdup("Primary Display Driver"); name = guest_strdup("display"); }
    uint32_t args[4] = { 0, desc, name, ARG(1) };   /* GUID*, description, name, context */
    guest_call(c, ARG(0), 4, args);
    RET(2, DD_OK);
}

WINAPI_FN(DirectDrawEnumerateExA) {
    static uint32_t desc, name;
    if (!desc) { desc = guest_strdup("Primary Display Driver"); name = guest_strdup("display"); }
    uint32_t args[5] = { 0, desc, name, ARG(1), 0 };  /* ..., context, monitor */
    guest_call(c, ARG(0), 5, args);
    RET(3, DD_OK);
}

WINAPI_FN(DirectDrawCreateClipper) {
    init_vtables();
    DDClipper *k = calloc(1, sizeof *k);
    k->refs = 1;
    k->obj = com_object(g_vt_clipper, k);
    W32(ARG(1), k->obj);
    RET(3, DD_OK);
}

static uint32_t ddraw_factory(Cpu *c, const uint8_t *clsid, const uint8_t *iid, uint32_t *out) {
    (void)c; (void)clsid; (void)iid;
    *out = ddraw_create(2);
    return S_OK;
}

void ddraw_register(void) {
    uint8_t clsid[16];
    guid_parse("D7B70EE0-4340-11CF-B063-0020AFC2CD35", clsid);
    com_register_class(clsid, ddraw_factory, "DirectDraw");
}

TABLE(ddraw_imports,
    IMPORT(DD, DirectDrawCreate), IMPORT(DD, DirectDrawCreateEx), IMPORT(DD, DirectDrawEnumerateA),
    IMPORT(DD, DirectDrawEnumerateExA), IMPORT(DD, DirectDrawCreateClipper),
)
