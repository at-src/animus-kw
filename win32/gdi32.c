/* gdi32: device contexts drawing into Surfaces, objects (fonts, pens, brushes, bitmaps,
 * palettes, regions), blits, fills, lines and text.
 *
 * A DC draws into a Surface: the screen for window DCs, a bitmap's pixels for memory DCs,
 * or a DirectDraw surface handed in by GetDC. Text uses a built-in 5x7 font scaled to the
 * requested height.
 */
#include <ctype.h>

#include "display.h"
#include "font5x7.h"
#include "win32.h"

#define G32 "gdi32.dll"
#define U32 "user32.dll"

int g_gdi_screen_dirty;

enum { GO_FREE, GO_DC, GO_FONT, GO_PEN, GO_BRUSH, GO_BITMAP, GO_PALETTE, GO_REGION };

typedef struct GdiObj {
    int kind;
    int stock;
    /* font */
    int32_t height, width, weight;
    char face[32];
    /* pen, brush */
    uint32_t color;
    int style;
    /* bitmap */
    Surface surf;
    uint32_t owned_bits;
    /* palette */
    uint32_t entries[256];
    int count;
    /* region */
    int32_t rl, rt, rr, rb;
    /* DC */
    Surface *target;
    Surface own_target;
    uint32_t font, pen, brush, bitmap, palette;
    uint32_t text_color, bk_color;
    int bk_mode, text_align;
    int32_t cur_x, cur_y;
    int32_t clip_l, clip_t, clip_r, clip_b;
    int has_clip;
    uint32_t hwnd;
} GdiObj;

#define MAX_GDI 8192
#define GDI_BASE 0x00800000u
static GdiObj *g_gdi[MAX_GDI];

static uint32_t gdi_new(int kind) {
    for (uint32_t i = 1; i < MAX_GDI; i++)
        if (!g_gdi[i]) {
            g_gdi[i] = calloc(1, sizeof(GdiObj));
            g_gdi[i]->kind = kind;
            return GDI_BASE + 4 * i;
        }
    return 0;
}

static GdiObj *gdi_get(uint32_t h, int kind) {
    if (h < GDI_BASE || (h & 3)) return NULL;
    uint32_t i = (h - GDI_BASE) / 4;
    if (i >= MAX_GDI || !g_gdi[i]) return NULL;
    if (kind && g_gdi[i]->kind != kind) return NULL;
    return g_gdi[i];
}

static void gdi_free(uint32_t h) {
    GdiObj *o = gdi_get(h, 0);
    if (!o || o->stock) return;
    if (o->kind == GO_BITMAP && o->owned_bits) heap_free(o->owned_bits);
    free(o);
    g_gdi[(h - GDI_BASE) / 4] = NULL;
}

/* ------------------------------------------------------------------ stock objects */

static uint32_t g_stock[20];

static uint32_t stock(int index) {
    if (index < 0 || index >= 20) return 0;
    if (g_stock[index]) return g_stock[index];
    int kind = index <= 5 ? GO_BRUSH : index <= 8 ? GO_PEN : index == 15 ? GO_PALETTE : GO_FONT;
    uint32_t h = gdi_new(kind);
    GdiObj *o = gdi_get(h, 0);
    o->stock = 1;
    static const uint32_t brush_colors[6] = { 0xffffff, 0xc0c0c0, 0x808080, 0x404040, 0x000000, 0 };
    if (kind == GO_BRUSH) { o->color = brush_colors[index]; o->style = index == 5 ? 1 : 0; }
    if (kind == GO_PEN) { o->color = index == 6 ? 0xffffff : 0; o->style = index == 8 ? 5 : 0; }
    if (kind == GO_FONT) { o->height = 16; o->weight = 400; snprintf(o->face, sizeof o->face, "System"); }
    if (kind == GO_PALETTE) {
        o->count = 20;
        for (int i = 0; i < 20; i++) o->entries[i] = (uint32_t)(i * 13) * 0x010101u;
    }
    g_stock[index] = h;
    return h;
}

WINAPI_FN(GetStockObject) { RET(1, stock((int)ARG(0))); }

/* ------------------------------------------------------------------ colours and pixels */

static uint32_t colorref_rgb(uint32_t cr) {
    /* COLORREF is 0x00bbggrr; return 0x00rrggbb */
    return ((cr & 0xff) << 16) | (cr & 0xff00) | ((cr >> 16) & 0xff);
}

static uint8_t nearest_index(const uint32_t *pal, int n, uint32_t rgb) {
    int best = 0;
    long bestd = 1L << 30;
    int r = (int)(rgb >> 16) & 255, g = (int)(rgb >> 8) & 255, b = (int)rgb & 255;
    for (int i = 0; i < n; i++) {
        int pr = (int)(pal[i] >> 16) & 255, pg = (int)(pal[i] >> 8) & 255, pb = (int)pal[i] & 255;
        long d = (long)(r - pr) * (r - pr) + (long)(g - pg) * (g - pg) + (long)(b - pb) * (b - pb);
        if (d < bestd) { bestd = d; best = i; if (!d) break; }
    }
    return (uint8_t)best;
}

/* A COLORREF as the pixel value for the surface's format. */
static uint32_t pixel_of(const Surface *s, uint32_t cr) {
    if ((cr >> 24) == 1) return cr & 0xff;    /* PALETTEINDEX */
    uint32_t rgb = colorref_rgb(cr & 0xffffff);
    switch (s->bpp) {
    case 8: return nearest_index(s->palette, 256, rgb);
    case 16: return ((rgb >> 8) & 0xf800) | ((rgb >> 5) & 0x07e0) | ((rgb >> 3) & 0x1f);
    default: return rgb;
    }
}

static uint32_t rgb_of_pixel(const Surface *s, uint32_t px) {
    switch (s->bpp) {
    case 8: return s->palette[px & 0xff];
    case 16: {
        uint32_t r = (px >> 11) & 31, g = (px >> 5) & 63, b = px & 31;
        return ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
    }
    default: return px & 0xffffff;
    }
}

static int bytes_pp(const Surface *s) { return s->bpp == 24 ? 3 : s->bpp / 8; }

static void put_px(Surface *s, int32_t x, int32_t y, uint32_t px) {
    if (x < 0 || y < 0 || x >= s->w || y >= s->h) return;
    uint32_t a = s->addr + (uint32_t)(y * s->pitch) + (uint32_t)(x * bytes_pp(s));
    switch (s->bpp) {
    case 8: W8(a, (uint8_t)px); break;
    case 16: W16(a, (uint16_t)px); break;
    case 24: W8(a, (uint8_t)px); W8(a + 1, (uint8_t)(px >> 8)); W8(a + 2, (uint8_t)(px >> 16)); break;
    default: W32(a, px); break;
    }
}

static uint32_t get_px(const Surface *s, int32_t x, int32_t y) {
    if (x < 0 || y < 0 || x >= s->w || y >= s->h) return 0;
    uint32_t a = s->addr + (uint32_t)(y * s->pitch) + (uint32_t)(x * bytes_pp(s));
    switch (s->bpp) {
    case 8: return R8(a);
    case 16: return R16(a);
    case 24: return (uint32_t)R8(a) | (uint32_t)R8(a + 1) << 8 | (uint32_t)R8(a + 2) << 16;
    default: return R32(a);
    }
}

/* ------------------------------------------------------------------ DCs */

static GdiObj *dc_get(uint32_t h) { return gdi_get(h, GO_DC); }

static void dc_mark(GdiObj *dc) { if (dc->target == &g_screen) g_gdi_screen_dirty = 1; }

static uint32_t dc_new(Surface *target) {
    uint32_t h = gdi_new(GO_DC);
    GdiObj *dc = gdi_get(h, GO_DC);
    dc->target = target;
    dc->text_color = 0;
    dc->bk_color = 0xffffff;
    dc->bk_mode = 2;   /* OPAQUE */
    dc->font = stock(13);
    dc->pen = stock(7);
    dc->brush = stock(0);
    return h;
}

static void ensure_screen(void) {
    if (!g_screen.addr) display_set_mode(640, 480, 32);
}

uint32_t gdi_window_dc(uint32_t hwnd) {
    ensure_screen();
    uint32_t h = dc_new(&g_screen);
    dc_get(h)->hwnd = hwnd;
    return h;
}

void gdi_release_dc(uint32_t hdc) {
    GdiObj *dc = dc_get(hdc);
    if (dc && dc->target != &dc->own_target) {
        dc_mark(dc);
        gdi_free(hdc);
    }
}

/* For DirectDraw: a DC that draws into the given surface. */
uint32_t gdi_surface_dc(Surface *s) { return dc_new(s); }
void gdi_surface_dc_release(uint32_t hdc) { gdi_free(hdc); }

WINAPI_FN(CreateCompatibleDC) {
    ensure_screen();
    uint32_t h = dc_new(NULL);
    GdiObj *dc = dc_get(h);
    /* a 1x1 monochrome bitmap until one is selected */
    dc->own_target.bpp = g_screen.bpp;
    dc->target = &dc->own_target;
    RET(1, h);
}

WINAPI_FN(CreateDCA) { ensure_screen(); RET(4, dc_new(&g_screen)); }
WINAPI_FN(CreateICA) { ensure_screen(); RET(4, dc_new(&g_screen)); }
WINAPI_FN(DeleteDC) { gdi_free(ARG(0)); RET(1, 1); }
WINAPI_FN(SaveDC) { RET(1, 1); }
WINAPI_FN(RestoreDC) { RET(2, 1); }
WINAPI_FN(GetCurrentObject) {
    GdiObj *dc = dc_get(ARG(0));
    if (!dc) RET(2, 0);
    switch (ARG(1)) {
    case 1: RET(2, dc->pen);
    case 2: RET(2, dc->brush);
    case 5: RET(2, dc->palette);
    case 6: RET(2, dc->font);
    case 7: RET(2, dc->bitmap);
    }
    RET(2, 0);
}

WINAPI_FN(SelectObject) {
    GdiObj *dc = dc_get(ARG(0));
    GdiObj *o = gdi_get(ARG(1), 0);
    if (!dc || !o) RET(2, 0);
    uint32_t old = 0;
    switch (o->kind) {
    case GO_FONT: old = dc->font; dc->font = ARG(1); break;
    case GO_PEN: old = dc->pen; dc->pen = ARG(1); break;
    case GO_BRUSH: old = dc->brush; dc->brush = ARG(1); break;
    case GO_BITMAP:
        old = dc->bitmap ? dc->bitmap : stock(19);
        dc->bitmap = ARG(1);
        dc->own_target = o->surf;
        dc->target = &dc->own_target;
        break;
    case GO_REGION:
        dc->has_clip = 1;
        dc->clip_l = o->rl; dc->clip_t = o->rt; dc->clip_r = o->rr; dc->clip_b = o->rb;
        RET(2, 2);   /* SIMPLEREGION */
    }
    RET(2, old);
}

WINAPI_FN(DeleteObject) { gdi_free(ARG(0)); RET(1, 1); }

WINAPI_FN(GetObjectA) {
    GdiObj *o = gdi_get(ARG(0), 0);
    uint32_t size = ARG(1), p = ARG(2);
    if (!o) RET(3, 0);
    if (o->kind == GO_BITMAP) {
        if (!p) RET(3, 24);
        memset(HP(p), 0, size < 24 ? size : 24);
        W32(p + 4, (uint32_t)o->surf.w);
        W32(p + 8, (uint32_t)o->surf.h);
        W32(p + 12, (uint32_t)(o->surf.pitch < 0 ? -o->surf.pitch : o->surf.pitch));
        W16(p + 16, 1);
        W16(p + 18, (uint16_t)o->surf.bpp);
        if (size >= 24) W32(p + 20, o->owned_bits ? o->owned_bits : o->surf.addr);
        RET(3, 24);
    }
    if (o->kind == GO_FONT) {
        if (!p) RET(3, 60);
        memset(HP(p), 0, size < 60 ? size : 60);
        W32(p, (uint32_t)o->height);
        W32(p + 4, (uint32_t)o->width);
        W32(p + 16, (uint32_t)o->weight);
        if (size >= 60) snprintf((char *)HP(p + 28), 32, "%s", o->face);
        RET(3, 60);
    }
    if (o->kind == GO_PALETTE) {
        if (p && size >= 2) W16(p, (uint16_t)o->count);
        RET(3, 2);
    }
    if (o->kind == GO_PEN || o->kind == GO_BRUSH) {
        if (!p) RET(3, 12);
        W32(p, (uint32_t)o->style);
        W32(p + 4, o->color);
        if (size >= 12) W32(p + 8, 0);
        RET(3, 12);
    }
    RET(3, 0);
}

WINAPI_FN(GetObjectType) {
    GdiObj *o = gdi_get(ARG(0), 0);
    static const uint32_t types[] = { 0, 3, 6, 1, 2, 7, 5, 8 };   /* OBJ_DC, FONT, PEN, BRUSH, ... */
    RET(1, o ? types[o->kind] : 0);
}

WINAPI_FN(GetDeviceCaps) {
    GdiObj *dc = dc_get(ARG(0));
    Surface *s = dc && dc->target && dc->target->bpp ? dc->target : &g_screen;
    ensure_screen();
    switch (ARG(1)) {
    case 8: RET(2, (uint32_t)(s->w ? s->w : g_screen.w));        /* HORZRES */
    case 10: RET(2, (uint32_t)(s->h ? s->h : g_screen.h));       /* VERTRES */
    case 12: RET(2, (uint32_t)s->bpp);                           /* BITSPIXEL */
    case 14: RET(2, 1);                                          /* PLANES */
    case 24: RET(2, s->bpp == 8 ? 256u : 0xffffffffu);           /* NUMCOLORS */
    case 38: RET(2, 0x7e99u | (s->bpp == 8 ? 0x100u : 0));      /* RASTERCAPS (RC_PALETTE for 8 bpp) */
    case 88: case 90: RET(2, 96);                                /* LOGPIXELSX/Y */
    case 104: RET(2, s->bpp == 8 ? 256u : 0);                    /* SIZEPALETTE */
    case 106: RET(2, s->bpp == 8 ? 20u : 0);                     /* NUMRESERVED */
    case 108: RET(2, 18);                                        /* COLORRES */
    case 116: RET(2, 60);                                        /* VREFRESH */
    case 4: RET(2, 320); case 6: RET(2, 240);                    /* HORZSIZE, VERTSIZE (mm) */
    }
    RET(2, 0);
}

WINAPI_FN(SetTextColor) { GdiObj *dc = dc_get(ARG(0)); uint32_t o = dc ? dc->text_color : 0; if (dc) dc->text_color = ARG(1); RET(2, o); }
WINAPI_FN(GetTextColor) { GdiObj *dc = dc_get(ARG(0)); RET(1, dc ? dc->text_color : 0); }
WINAPI_FN(SetBkColor) { GdiObj *dc = dc_get(ARG(0)); uint32_t o = dc ? dc->bk_color : 0; if (dc) dc->bk_color = ARG(1); RET(2, o); }
WINAPI_FN(GetBkColor) { GdiObj *dc = dc_get(ARG(0)); RET(1, dc ? dc->bk_color : 0); }
WINAPI_FN(SetBkMode) { GdiObj *dc = dc_get(ARG(0)); uint32_t o = dc ? (uint32_t)dc->bk_mode : 0; if (dc) dc->bk_mode = (int)ARG(1); RET(2, o); }
WINAPI_FN(GetBkMode) { GdiObj *dc = dc_get(ARG(0)); RET(1, dc ? (uint32_t)dc->bk_mode : 0); }
WINAPI_FN(SetTextAlign) { GdiObj *dc = dc_get(ARG(0)); uint32_t o = dc ? (uint32_t)dc->text_align : 0; if (dc) dc->text_align = (int)ARG(1); RET(2, o); }
WINAPI_FN(GetTextAlign) { GdiObj *dc = dc_get(ARG(0)); RET(1, dc ? (uint32_t)dc->text_align : 0); }
WINAPI_FN(SetMapMode) { RET(2, 1); }
WINAPI_FN(SetROP2) { RET(2, 13); }
WINAPI_FN(SetStretchBltMode) { RET(2, 1); }
WINAPI_FN(SetViewportOrgEx) { if (ARG(3)) { W32(ARG(3), 0); W32(ARG(3) + 4, 0); } RET(4, 1); }
WINAPI_FN(SetWindowOrgEx) { if (ARG(3)) { W32(ARG(3), 0); W32(ARG(3) + 4, 0); } RET(4, 1); }
WINAPI_FN(GdiFlush) { RET(0, 1); }
WINAPI_FN(GdiSetBatchLimit) { RET(1, 1); }

/* ------------------------------------------------------------------ clipping */

static void clip_bounds(GdiObj *dc, int32_t *l, int32_t *t, int32_t *r, int32_t *b) {
    Surface *s = dc->target;
    *l = 0; *t = 0; *r = s->w; *b = s->h;
    if (dc->has_clip) {
        if (dc->clip_l > *l) *l = dc->clip_l;
        if (dc->clip_t > *t) *t = dc->clip_t;
        if (dc->clip_r < *r) *r = dc->clip_r;
        if (dc->clip_b < *b) *b = dc->clip_b;
    }
}

static void fill_rect(GdiObj *dc, int32_t l, int32_t t, int32_t r, int32_t b, uint32_t px) {
    int32_t cl, ct, cr, cb;
    clip_bounds(dc, &cl, &ct, &cr, &cb);
    if (l < cl) l = cl;
    if (t < ct) t = ct;
    if (r > cr) r = cr;
    if (b > cb) b = cb;
    Surface *s = dc->target;
    for (int32_t y = t; y < b; y++)
        for (int32_t x = l; x < r; x++) put_px(s, x, y, px);
    dc_mark(dc);
}

WINAPI_FN(CreateRectRgn) {
    uint32_t h = gdi_new(GO_REGION);
    GdiObj *o = gdi_get(h, 0);
    o->rl = (int32_t)ARG(0); o->rt = (int32_t)ARG(1); o->rr = (int32_t)ARG(2); o->rb = (int32_t)ARG(3);
    RET(4, h);
}

WINAPI_FN(CreateRectRgnIndirect) {
    uint32_t h = gdi_new(GO_REGION);
    GdiObj *o = gdi_get(h, 0);
    o->rl = (int32_t)R32(ARG(0)); o->rt = (int32_t)R32(ARG(0) + 4);
    o->rr = (int32_t)R32(ARG(0) + 8); o->rb = (int32_t)R32(ARG(0) + 12);
    RET(1, h);
}

WINAPI_FN(SelectClipRgn) {
    GdiObj *dc = dc_get(ARG(0));
    GdiObj *r = gdi_get(ARG(1), GO_REGION);
    if (!dc) RET(2, 0);
    if (!r) { dc->has_clip = 0; RET(2, 1); }
    dc->has_clip = 1;
    dc->clip_l = r->rl; dc->clip_t = r->rt; dc->clip_r = r->rr; dc->clip_b = r->rb;
    RET(2, 2);
}

WINAPI_FN(IntersectClipRect) {
    GdiObj *dc = dc_get(ARG(0));
    if (!dc) RET(5, 0);
    dc->has_clip = 1;
    dc->clip_l = (int32_t)ARG(1); dc->clip_t = (int32_t)ARG(2); dc->clip_r = (int32_t)ARG(3); dc->clip_b = (int32_t)ARG(4);
    RET(5, 2);
}

WINAPI_FN(GetClipBox) {
    GdiObj *dc = dc_get(ARG(0));
    if (!dc) RET(2, 0);
    int32_t l, t, r, b;
    clip_bounds(dc, &l, &t, &r, &b);
    W32(ARG(1), (uint32_t)l); W32(ARG(1) + 4, (uint32_t)t); W32(ARG(1) + 8, (uint32_t)r); W32(ARG(1) + 12, (uint32_t)b);
    RET(2, 2);
}

/* ------------------------------------------------------------------ pens, brushes, lines */

WINAPI_FN(CreatePen) {
    uint32_t h = gdi_new(GO_PEN);
    GdiObj *o = gdi_get(h, 0);
    o->style = (int)ARG(0);
    o->color = ARG(2);
    RET(3, h);
}

WINAPI_FN(CreateSolidBrush) {
    uint32_t h = gdi_new(GO_BRUSH);
    gdi_get(h, 0)->color = ARG(0);
    RET(1, h);
}

WINAPI_FN(CreateBrushIndirect) {
    uint32_t h = gdi_new(GO_BRUSH);
    GdiObj *o = gdi_get(h, 0);
    o->style = (int)R32(ARG(0));
    o->color = R32(ARG(0) + 4);
    RET(1, h);
}

WINAPI_FN(CreatePatternBrush) { uint32_t h = gdi_new(GO_BRUSH); gdi_get(h, 0)->color = 0x808080; RET(1, h); }

static uint32_t brush_color(uint32_t hbrush, int *hollow) {
    *hollow = 0;
    if (hbrush > 0 && hbrush <= 31) return 0;    /* COLOR_x + 1 used as a brush */
    if (hbrush >= 0x00040000u && hbrush < 0x00040020u) return 0xc0c0c0;   /* GetSysColorBrush */
    GdiObj *b = gdi_get(hbrush, GO_BRUSH);
    if (!b) return 0xffffff;
    if (b->style == 1) *hollow = 1;
    return b->color;
}

WINAPI_FN(FillRect) {
    GdiObj *dc = dc_get(ARG(0));
    if (!dc || !dc->target) RET(3, 0);
    int hollow;
    uint32_t col = brush_color(ARG(2), &hollow);
    if (!hollow)
        fill_rect(dc, (int32_t)R32(ARG(1)), (int32_t)R32(ARG(1) + 4), (int32_t)R32(ARG(1) + 8), (int32_t)R32(ARG(1) + 12),
                  pixel_of(dc->target, col));
    RET(3, 1);
}

WINAPI_FN(FrameRect) {
    GdiObj *dc = dc_get(ARG(0));
    if (!dc) RET(3, 0);
    int hollow;
    uint32_t px = pixel_of(dc->target, brush_color(ARG(2), &hollow));
    int32_t l = (int32_t)R32(ARG(1)), t = (int32_t)R32(ARG(1) + 4), r = (int32_t)R32(ARG(1) + 8), b = (int32_t)R32(ARG(1) + 12);
    fill_rect(dc, l, t, r, t + 1, px);
    fill_rect(dc, l, b - 1, r, b, px);
    fill_rect(dc, l, t, l + 1, b, px);
    fill_rect(dc, r - 1, t, r, b, px);
    RET(3, 1);
}

WINAPI_FN(PatBlt) {
    GdiObj *dc = dc_get(ARG(0));
    if (!dc) RET(6, 0);
    uint32_t rop = ARG(5);
    int32_t x = (int32_t)ARG(1), y = (int32_t)ARG(2), w = (int32_t)ARG(3), h = (int32_t)ARG(4);
    uint32_t px;
    if (rop == 0x00000042) px = pixel_of(dc->target, 0);                 /* BLACKNESS */
    else if (rop == 0x00ff0062) px = pixel_of(dc->target, 0xffffff);     /* WHITENESS */
    else { int hollow; px = pixel_of(dc->target, brush_color(dc->brush, &hollow)); }
    fill_rect(dc, x, y, x + w, y + h, px);
    RET(6, 1);
}

static void line(GdiObj *dc, int32_t x0, int32_t y0, int32_t x1, int32_t y1, uint32_t px) {
    int32_t dx = x1 > x0 ? x1 - x0 : x0 - x1, sx = x0 < x1 ? 1 : -1;
    int32_t dy = y1 > y0 ? y0 - y1 : y1 - y0, sy = y0 < y1 ? 1 : -1;
    int32_t err = dx + dy;
    int32_t cl, ct, cr, cb;
    clip_bounds(dc, &cl, &ct, &cr, &cb);
    for (;;) {
        if (x0 == x1 && y0 == y1) break;   /* the end point is not drawn */
        if (x0 >= cl && x0 < cr && y0 >= ct && y0 < cb) put_px(dc->target, x0, y0, px);
        int32_t e2 = 2 * err;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
    dc_mark(dc);
}

static uint32_t pen_px(GdiObj *dc, int *none) {
    GdiObj *p = gdi_get(dc->pen, GO_PEN);
    *none = p && p->style == 5;    /* PS_NULL */
    return pixel_of(dc->target, p ? p->color : 0);
}

WINAPI_FN(MoveToEx) {
    GdiObj *dc = dc_get(ARG(0));
    if (!dc) RET(4, 0);
    if (ARG(3)) { W32(ARG(3), (uint32_t)dc->cur_x); W32(ARG(3) + 4, (uint32_t)dc->cur_y); }
    dc->cur_x = (int32_t)ARG(1);
    dc->cur_y = (int32_t)ARG(2);
    RET(4, 1);
}

WINAPI_FN(LineTo) {
    GdiObj *dc = dc_get(ARG(0));
    if (!dc || !dc->target) RET(3, 0);
    int none;
    uint32_t px = pen_px(dc, &none);
    if (!none) line(dc, dc->cur_x, dc->cur_y, (int32_t)ARG(1), (int32_t)ARG(2), px);
    dc->cur_x = (int32_t)ARG(1);
    dc->cur_y = (int32_t)ARG(2);
    RET(3, 1);
}

WINAPI_FN(Polyline) {
    GdiObj *dc = dc_get(ARG(0));
    if (!dc) RET(3, 0);
    int none;
    uint32_t px = pen_px(dc, &none);
    for (uint32_t i = 1; i < ARG(2) && !none; i++) {
        uint32_t a = ARG(1) + 8 * (i - 1), b = ARG(1) + 8 * i;
        line(dc, (int32_t)R32(a), (int32_t)R32(a + 4), (int32_t)R32(b), (int32_t)R32(b + 4), px);
    }
    RET(3, 1);
}

WINAPI_FN(Rectangle) {
    GdiObj *dc = dc_get(ARG(0));
    if (!dc) RET(5, 0);
    int32_t l = (int32_t)ARG(1), t = (int32_t)ARG(2), r = (int32_t)ARG(3), b = (int32_t)ARG(4);
    int hollow;
    uint32_t fill = brush_color(dc->brush, &hollow);
    if (!hollow) fill_rect(dc, l + 1, t + 1, r - 1, b - 1, pixel_of(dc->target, fill));
    int none;
    uint32_t px = pen_px(dc, &none);
    if (!none) {
        line(dc, l, t, r - 1, t, px); line(dc, r - 1, t, r - 1, b - 1, px);
        line(dc, r - 1, b - 1, l, b - 1, px); line(dc, l, b - 1, l, t, px);
    }
    RET(5, 1);
}

WINAPI_FN(Ellipse) {
    GdiObj *dc = dc_get(ARG(0));
    if (!dc) RET(5, 0);
    int32_t l = (int32_t)ARG(1), t = (int32_t)ARG(2), r = (int32_t)ARG(3), b = (int32_t)ARG(4);
    int hollow;
    uint32_t fill = pixel_of(dc->target, brush_color(dc->brush, &hollow));
    double cx = (l + r - 1) / 2.0, cy = (t + b - 1) / 2.0, rx = (r - l) / 2.0, ry = (b - t) / 2.0;
    for (int32_t y = t; y < b && !hollow; y++)
        for (int32_t x = l; x < r; x++) {
            double nx = (x - cx) / rx, ny = (y - cy) / ry;
            if (nx * nx + ny * ny <= 1.0) put_px(dc->target, x, y, fill);
        }
    dc_mark(dc);
    RET(5, 1);
}

WINAPI_FN(SetPixel) {
    GdiObj *dc = dc_get(ARG(0));
    if (!dc || !dc->target) RET(4, 0xffffffffu);
    put_px(dc->target, (int32_t)ARG(1), (int32_t)ARG(2), pixel_of(dc->target, ARG(3)));
    dc_mark(dc);
    RET(4, ARG(3));
}

WINAPI_FN(GetPixel) {
    GdiObj *dc = dc_get(ARG(0));
    if (!dc || !dc->target) RET(3, 0xffffffffu);
    uint32_t rgb = rgb_of_pixel(dc->target, get_px(dc->target, (int32_t)ARG(1), (int32_t)ARG(2)));
    RET(3, colorref_rgb(rgb));   /* swapping red and blue is its own inverse */
}

/* ------------------------------------------------------------------ fonts and text */

WINAPI_FN(CreateFontA) {
    uint32_t h = gdi_new(GO_FONT);
    GdiObj *o = gdi_get(h, 0);
    o->height = (int32_t)ARG(0);
    o->width = (int32_t)ARG(1);
    o->weight = (int32_t)ARG(4);
    if (ARG(13)) snprintf(o->face, sizeof o->face, "%s", GSTR(ARG(13)));
    RET(14, h);
}

WINAPI_FN(CreateFontIndirectA) {
    uint32_t p = ARG(0);
    uint32_t h = gdi_new(GO_FONT);
    GdiObj *o = gdi_get(h, 0);
    o->height = (int32_t)R32(p);
    o->width = (int32_t)R32(p + 4);
    o->weight = (int32_t)R32(p + 16);
    snprintf(o->face, sizeof o->face, "%s", GSTR(p + 28));
    RET(1, h);
}

WINAPI_FN(AddFontResourceA) { RET(1, 1); }
WINAPI_FN(RemoveFontResourceA) { RET(1, 1); }
WINAPI_FN(EnumFontFamiliesA) { RET(4, 1); }
WINAPI_FN(EnumFontFamiliesExA) { RET(5, 1); }

/* Cell size for a font: lfHeight < 0 is the character height, > 0 the cell height. */
static void font_metrics(GdiObj *dc, int32_t *cell_h, int32_t *advance, int32_t *ascent) {
    GdiObj *f = gdi_get(dc ? dc->font : 0, GO_FONT);
    int32_t h = f ? f->height : 16;
    if (h < 0) h = -h * 5 / 4;
    if (h == 0) h = 16;
    if (h < 6) h = 6;
    *cell_h = h;
    int32_t w = f && f->width > 0 ? f->width : (h * 6 + 5) / 10;
    if (w < 4) w = 4;
    *advance = w;
    *ascent = h * 4 / 5;
}

static void draw_glyph(GdiObj *dc, int32_t x, int32_t y, int ch, int32_t cell_h, int32_t adv, uint32_t px,
                       int bold) {
    if (ch < 32 || ch > 126) ch = '?';
    const unsigned char *g = g_font5x7[ch - 32];
    int32_t gh = cell_h * 7 / 9, gw = adv * 5 / 6;   /* the glyph inside its cell */
    if (gh < 7) gh = 7;
    if (gw < 5) gw = 5;
    int32_t top = y + (cell_h - gh) / 2;
    int32_t cl, ct, cr, cb;
    clip_bounds(dc, &cl, &ct, &cr, &cb);
    for (int32_t yy = 0; yy < gh; yy++) {
        int row = (int)(yy * 7 / gh);
        for (int32_t xx = 0; xx < gw; xx++) {
            int col = (int)(xx * 5 / gw);
            if (g[row] & (0x10 >> col)) {
                int32_t X = x + xx, Y = top + yy;
                if (X >= cl && X < cr && Y >= ct && Y < cb) put_px(dc->target, X, Y, px);
                if (bold && X + 1 >= cl && X + 1 < cr && Y >= ct && Y < cb) put_px(dc->target, X + 1, Y, px);
            }
        }
    }
}

static void text_out(GdiObj *dc, int32_t x, int32_t y, const char *s, int n, const int32_t *opaque_rect) {
    if (!dc || !dc->target || !dc->target->addr) return;
    int32_t cell_h, adv, ascent;
    font_metrics(dc, &cell_h, &adv, &ascent);
    int32_t width = adv * n;
    if (dc->text_align & 1) { x = dc->cur_x; }                    /* TA_UPDATECP */
    if ((dc->text_align & 6) == 6) x -= width / 2;                /* TA_CENTER */
    else if (dc->text_align & 2) x -= width;                      /* TA_RIGHT */
    if (dc->text_align & 8) y -= cell_h;                          /* TA_BOTTOM */
    else if (dc->text_align & 24) y -= ascent;                    /* TA_BASELINE */
    if (opaque_rect) fill_rect(dc, opaque_rect[0], opaque_rect[1], opaque_rect[2], opaque_rect[3],
                               pixel_of(dc->target, dc->bk_color));
    else if (dc->bk_mode == 2) fill_rect(dc, x, y, x + width, y + cell_h, pixel_of(dc->target, dc->bk_color));
    GdiObj *f = gdi_get(dc->font, GO_FONT);
    int bold = f && f->weight >= 700;
    uint32_t px = pixel_of(dc->target, dc->text_color);
    for (int i = 0; i < n; i++) draw_glyph(dc, x + i * adv, y, (unsigned char)s[i], cell_h, adv, px, bold);
    if (dc->text_align & 1) dc->cur_x = x + width;
    dc_mark(dc);
}

WINAPI_FN(TextOutA) {
    text_out(dc_get(ARG(0)), (int32_t)ARG(1), (int32_t)ARG(2), GSTR(ARG(3)), (int)ARG(4), NULL);
    RET(5, 1);
}

WINAPI_FN(ExtTextOutA) {
    int32_t rect[4];
    const int32_t *opaque = NULL;
    if ((ARG(3) & 2) && ARG(4)) {    /* ETO_OPAQUE */
        for (int i = 0; i < 4; i++) rect[i] = (int32_t)R32(ARG(4) + 4 * (uint32_t)i);
        opaque = rect;
    }
    text_out(dc_get(ARG(0)), (int32_t)ARG(1), (int32_t)ARG(2), ARG(5) ? GSTR(ARG(5)) : "", (int)ARG(6), opaque);
    RET(8, 1);
}

WINAPI_FN(GetTextExtentPoint32A) {
    int32_t cell_h, adv, ascent;
    font_metrics(dc_get(ARG(0)), &cell_h, &adv, &ascent);
    W32(ARG(3), (uint32_t)(adv * (int32_t)ARG(2)));
    W32(ARG(3) + 4, (uint32_t)cell_h);
    RET(4, 1);
}

WINAPI_FN(GetTextExtentPointA) {
    int32_t cell_h, adv, ascent;
    font_metrics(dc_get(ARG(0)), &cell_h, &adv, &ascent);
    W32(ARG(3), (uint32_t)(adv * (int32_t)ARG(2)));
    W32(ARG(3) + 4, (uint32_t)cell_h);
    RET(4, 1);
}

WINAPI_FN(GetTextMetricsA) {
    int32_t cell_h, adv, ascent;
    GdiObj *dc = dc_get(ARG(0));
    font_metrics(dc, &cell_h, &adv, &ascent);
    uint32_t p = ARG(1);
    memset(HP(p), 0, 56);
    W32(p + 0, (uint32_t)cell_h);
    W32(p + 4, (uint32_t)ascent);
    W32(p + 8, (uint32_t)(cell_h - ascent));
    W32(p + 20, (uint32_t)adv);
    W32(p + 24, (uint32_t)adv);
    GdiObj *f = gdi_get(dc ? dc->font : 0, GO_FONT);
    W32(p + 28, (uint32_t)(f ? f->weight : 400));
    W8(p + 44, 32);    /* first char */
    W8(p + 45, 126);   /* last char */
    W8(p + 46, '?');
    W8(p + 47, ' ');
    W8(p + 51, 0x01);  /* TMPF_FIXED_PITCH clear means fixed pitch; set variable bit */
    RET(2, 1);
}

WINAPI_FN(GetCharWidthA) {
    int32_t cell_h, adv, ascent;
    font_metrics(dc_get(ARG(0)), &cell_h, &adv, &ascent);
    for (uint32_t ch = ARG(1); ch <= ARG(2); ch++) W32(ARG(3) + 4 * (ch - ARG(1)), (uint32_t)adv);
    RET(4, 1);
}

WINAPI_FN(GetCharABCWidthsA) {
    int32_t cell_h, adv, ascent;
    font_metrics(dc_get(ARG(0)), &cell_h, &adv, &ascent);
    for (uint32_t ch = ARG(1); ch <= ARG(2); ch++) {
        uint32_t p = ARG(3) + 12 * (ch - ARG(1));
        W32(p, 0); W32(p + 4, (uint32_t)adv); W32(p + 8, 0);
    }
    RET(4, 1);
}

WINAPI_FN(GetTextFaceA) {
    GdiObj *dc = dc_get(ARG(0));
    GdiObj *f = gdi_get(dc ? dc->font : 0, GO_FONT);
    const char *face = f ? f->face : "System";
    if (ARG(2) && ARG(1)) snprintf((char *)HP(ARG(2)), ARG(1), "%s", face);
    RET(3, (uint32_t)strlen(face));
}

/* DrawText: single or multiple lines, with DT_CENTER / DT_RIGHT / DT_VCENTER / DT_CALCRECT. */
static uint32_t draw_text(uint32_t hdc, uint32_t str, int32_t n, uint32_t rect, uint32_t fmt) {
    GdiObj *dc = dc_get(hdc);
    if (!dc) return 0;
    const char *s = GSTR(str);
    if (n < 0) n = (int32_t)strlen(s);
    int32_t cell_h, adv, ascent;
    font_metrics(dc, &cell_h, &adv, &ascent);
    int32_t l = (int32_t)R32(rect), t = (int32_t)R32(rect + 4), r = (int32_t)R32(rect + 8), b = (int32_t)R32(rect + 12);
    int single = (fmt & 0x20) != 0;
    int lines = 1, longest = 0, cur = 0;
    for (int32_t i = 0; i < n; i++) {
        if (s[i] == '\n' && !single) { lines++; cur = 0; continue; }
        if (s[i] != '\r' && s[i] != '&') cur++;
        if (cur > longest) longest = cur;
    }
    if (fmt & 0x400) {   /* DT_CALCRECT */
        W32(rect + 8, (uint32_t)(l + longest * adv));
        W32(rect + 12, (uint32_t)(t + lines * cell_h));
        return (uint32_t)(lines * cell_h);
    }
    int32_t y = t;
    if (fmt & 4) y = t + ((b - t) - lines * cell_h) / 2;          /* DT_VCENTER */
    else if (fmt & 8) y = b - lines * cell_h;                     /* DT_BOTTOM */
    int32_t start = 0;
    for (int32_t i = 0; i <= n; i++) {
        if (i == n || (s[i] == '\n' && !single)) {
            char buf[512];
            int k = 0;
            for (int32_t j = start; j < i && k < 511; j++) if (s[j] != '\r' && s[j] != '&') buf[k++] = s[j];
            int32_t width = k * adv;
            int32_t x = l;
            if (fmt & 1) x = l + ((r - l) - width) / 2;           /* DT_CENTER */
            else if (fmt & 2) x = r - width;                      /* DT_RIGHT */
            int saved = dc->text_align;
            dc->text_align = 0;
            text_out(dc, x, y, buf, k, NULL);
            dc->text_align = saved;
            y += cell_h;
            start = i + 1;
        }
    }
    return (uint32_t)(lines * cell_h);
}

WINAPI_FN(DrawTextA) { RET(5, draw_text(ARG(0), ARG(1), (int32_t)ARG(2), ARG(3), ARG(4))); }
WINAPI_FN(DrawTextExA) { RET(6, draw_text(ARG(0), ARG(1), (int32_t)ARG(2), ARG(3), ARG(4))); }

/* ------------------------------------------------------------------ bitmaps */

static uint32_t make_bitmap(int32_t w, int32_t h, int bpp, int top_down, uint32_t *bits_out) {
    if (w <= 0) w = 1;
    if (h == 0) h = 1;
    if (h < 0) { h = -h; top_down = 1; }
    uint32_t hb = gdi_new(GO_BITMAP);
    GdiObj *o = gdi_get(hb, 0);
    int bytes = bpp == 24 ? 3 : bpp <= 8 ? 1 : bpp / 8;
    int32_t stride = (w * bytes + 3) & ~3;
    uint32_t bits = heap_alloc((uint32_t)(stride * h), 1);
    o->owned_bits = bits;
    o->surf.w = w;
    o->surf.h = h;
    o->surf.bpp = bpp <= 8 ? 8 : bpp;
    if (top_down) { o->surf.addr = bits; o->surf.pitch = stride; }
    else { o->surf.addr = bits + (uint32_t)(stride * (h - 1)); o->surf.pitch = -stride; }
    memcpy(o->surf.palette, g_screen.palette, sizeof o->surf.palette);
    if (bits_out) *bits_out = bits;
    return hb;
}

WINAPI_FN(CreateCompatibleBitmap) {
    GdiObj *dc = dc_get(ARG(0));
    ensure_screen();
    int bpp = dc && dc->target && dc->target->bpp ? dc->target->bpp : g_screen.bpp;
    RET(3, make_bitmap((int32_t)ARG(1), (int32_t)ARG(2), bpp, 1, NULL));
}

WINAPI_FN(CreateBitmap) {
    uint32_t bits;
    int bpp = (int)ARG(3) < 8 ? 8 : (int)ARG(3);
    uint32_t h = make_bitmap((int32_t)ARG(0), (int32_t)ARG(1), bpp, 1, &bits);
    if (ARG(4)) {
        GdiObj *o = gdi_get(h, 0);
        memcpy(HP(bits), HP(ARG(4)), (size_t)(o->surf.pitch * o->surf.h));
    }
    RET(5, h);
}

/* Reads a BITMAPINFO colour table into a palette. */
static void read_color_table(uint32_t bmi, uint32_t *pal, uint32_t usage, const Surface *ref) {
    uint32_t hsize = R32(bmi);
    uint32_t used = R32(bmi + 32);
    int bpp = R16(bmi + 14);
    uint32_t n = used ? used : (bpp <= 8 ? (1u << bpp) : 0);
    for (uint32_t i = 0; i < n && i < 256; i++) {
        if (usage == 1 && ref) {   /* DIB_PAL_COLORS: indices into the DC's palette */
            pal[i] = ref->palette[R16(bmi + hsize + 2 * i) & 0xff];
        } else {
            uint32_t q = R32(bmi + hsize + 4 * i);
            pal[i] = q & 0xffffff;
        }
    }
}

WINAPI_FN(CreateDIBSection) {
    uint32_t bmi = ARG(1);
    int32_t w = (int32_t)R32(bmi + 4), h = (int32_t)R32(bmi + 8);
    int bpp = R16(bmi + 14);
    uint32_t bits;
    uint32_t hb = make_bitmap(w, h, bpp, 0, &bits);
    GdiObj *o = gdi_get(hb, 0);
    GdiObj *dc = dc_get(ARG(0));
    if (bpp <= 8) read_color_table(bmi, o->surf.palette, ARG(2), dc && dc->target ? dc->target : &g_screen);
    if (ARG(3)) W32(ARG(3), bits);
    RET(6, hb);
}

WINAPI_FN(CreateDIBitmap) {
    uint32_t bmih = ARG(1);
    int32_t w = (int32_t)R32(bmih + 4), h = (int32_t)R32(bmih + 8);
    int bpp = R16(bmih + 14);
    uint32_t bits;
    uint32_t hb = make_bitmap(w, h, bpp, 0, &bits);
    GdiObj *o = gdi_get(hb, 0);
    if (ARG(5)) read_color_table(ARG(4), o->surf.palette, ARG(5), &g_screen);
    if ((ARG(2) & 4) && ARG(3)) {    /* CBM_INIT */
        int32_t stride = o->surf.pitch < 0 ? -o->surf.pitch : o->surf.pitch;
        memcpy(HP(bits), HP(ARG(3)), (size_t)(stride * (h < 0 ? -h : h)));
    }
    RET(6, hb);
}

WINAPI_FN(GetDIBits) { RET(7, ARG(3)); }
WINAPI_FN(SetDIBits) { RET(7, ARG(3)); }
WINAPI_FN(GetBitmapBits) { RET(3, 0); }
WINAPI_FN(SetBitmapBits) { RET(3, ARG(1)); }

WINAPI_FN(SetDIBColorTable) {
    GdiObj *dc = dc_get(ARG(0));
    if (!dc || !dc->target) RET(4, 0);
    for (uint32_t i = 0; i < ARG(2) && ARG(1) + i < 256; i++)
        dc->target->palette[ARG(1) + i] = R32(ARG(3) + 4 * i) & 0xffffff;
    RET(4, ARG(2));
}

WINAPI_FN(GetDIBColorTable) {
    GdiObj *dc = dc_get(ARG(0));
    if (!dc || !dc->target) RET(4, 0);
    for (uint32_t i = 0; i < ARG(2) && ARG(1) + i < 256; i++) W32(ARG(3) + 4 * i, dc->target->palette[ARG(1) + i]);
    RET(4, ARG(2));
}

/* ------------------------------------------------------------------ blits */

static void blit(Surface *dst, int32_t dx, int32_t dy, int32_t dw, int32_t dh,
                 const Surface *src, int32_t sx, int32_t sy, int32_t sw, int32_t sh, GdiObj *clip_dc) {
    if (dw <= 0 || dh <= 0 || sw == 0 || sh == 0) return;
    int32_t cl = 0, ct = 0, cr = dst->w, cb = dst->h;
    if (clip_dc) clip_bounds(clip_dc, &cl, &ct, &cr, &cb);
    int same = dst->bpp == src->bpp && (dst->bpp != 8 || memcmp(dst->palette, src->palette, 1024) == 0 ||
                                         dst == &g_screen);
    int flip_x = sw < 0, flip_y = sh < 0;
    if (flip_x) sw = -sw;
    if (flip_y) sh = -sh;
    int bpp = bytes_pp(dst);
    for (int32_t y = 0; y < dh; y++) {
        int32_t Y = dy + y;
        if (Y < ct || Y >= cb) continue;
        int32_t syy = sy + (flip_y ? (dh - 1 - y) : y) * sh / dh;
        if (syy < 0 || syy >= src->h) continue;
        if (same && dw == sw && !flip_x) {
            int32_t x0 = dx, x1 = dx + dw, s0 = sx;
            if (x0 < cl) { s0 += cl - x0; x0 = cl; }
            if (x1 > cr) x1 = cr;
            if (s0 < 0) { x0 -= s0; s0 = 0; }
            if (s0 + (x1 - x0) > src->w) x1 = x0 + (src->w - s0);
            if (x1 <= x0) continue;
            memmove(HP(dst->addr + (uint32_t)(Y * dst->pitch) + (uint32_t)(x0 * bpp)),
                    HP(src->addr + (uint32_t)(syy * src->pitch) + (uint32_t)(s0 * bpp)), (size_t)((x1 - x0) * bpp));
            continue;
        }
        for (int32_t x = 0; x < dw; x++) {
            int32_t X = dx + x;
            if (X < cl || X >= cr) continue;
            int32_t sxx = sx + (flip_x ? (dw - 1 - x) : x) * sw / dw;
            if (sxx < 0 || sxx >= src->w) continue;
            uint32_t px = get_px(src, sxx, syy);
            if (!same) {
                uint32_t rgb = rgb_of_pixel(src, px);
                px = pixel_of(dst, colorref_rgb(rgb));
            }
            put_px(dst, X, Y, px);
        }
    }
}

static int is_copy_rop(uint32_t rop) { return rop == 0x00cc0020 || rop == 0x008800c6 || rop == 0x00ee0086; }

WINAPI_FN(BitBlt) {
    GdiObj *d = dc_get(ARG(0)), *s = dc_get(ARG(5));
    if (!d || !d->target) RET(9, 0);
    uint32_t rop = ARG(8);
    int32_t x = (int32_t)ARG(1), y = (int32_t)ARG(2), w = (int32_t)ARG(3), h = (int32_t)ARG(4);
    if (!s || !is_copy_rop(rop)) {
        uint32_t px = rop == 0x00ff0062 ? pixel_of(d->target, 0xffffff) : pixel_of(d->target, 0);
        if (rop == 0x00ff0062 || rop == 0x00000042) fill_rect(d, x, y, x + w, y + h, px);
        RET(9, 1);
    }
    blit(d->target, x, y, w, h, s->target, (int32_t)ARG(6), (int32_t)ARG(7), w, h, d);
    dc_mark(d);
    RET(9, 1);
}

WINAPI_FN(StretchBlt) {
    GdiObj *d = dc_get(ARG(0)), *s = dc_get(ARG(5));
    if (!d || !s || !d->target) RET(11, 0);
    blit(d->target, (int32_t)ARG(1), (int32_t)ARG(2), (int32_t)ARG(3), (int32_t)ARG(4), s->target,
         (int32_t)ARG(6), (int32_t)ARG(7), (int32_t)ARG(8), (int32_t)ARG(9), d);
    dc_mark(d);
    RET(11, 1);
}

/* A DIB described by a BITMAPINFO, as a temporary Surface. */
static void dib_surface(Surface *s, uint32_t bits, uint32_t bmi, uint32_t usage, const Surface *ref) {
    memset(s, 0, sizeof *s);
    int32_t w = (int32_t)R32(bmi + 4), h = (int32_t)R32(bmi + 8);
    int bpp = R16(bmi + 14);
    int top_down = h < 0;
    if (h < 0) h = -h;
    int bytes = bpp == 24 ? 3 : bpp <= 8 ? 1 : bpp / 8;
    int32_t stride = (w * bytes + 3) & ~3;
    s->w = w;
    s->h = h;
    s->bpp = bpp <= 8 ? 8 : bpp;
    if (top_down) { s->addr = bits; s->pitch = stride; }
    else { s->addr = bits + (uint32_t)(stride * (h - 1)); s->pitch = -stride; }
    if (bpp <= 8) read_color_table(bmi, s->palette, usage, ref);
}

WINAPI_FN(StretchDIBits) {
    GdiObj *d = dc_get(ARG(0));
    if (!d || !d->target) RET(13, 0);
    Surface src;
    dib_surface(&src, ARG(9), ARG(10), ARG(11), d->target);
    blit(d->target, (int32_t)ARG(1), (int32_t)ARG(2), (int32_t)ARG(3), (int32_t)ARG(4), &src,
         (int32_t)ARG(5), (int32_t)ARG(6), (int32_t)ARG(7), (int32_t)ARG(8), d);
    dc_mark(d);
    RET(13, ARG(4));
}

WINAPI_FN(SetDIBitsToDevice) {
    GdiObj *d = dc_get(ARG(0));
    if (!d || !d->target) RET(12, 0);
    Surface src;
    dib_surface(&src, ARG(9), ARG(10), ARG(11), d->target);
    int32_t w = (int32_t)ARG(3), h = (int32_t)ARG(4);
    blit(d->target, (int32_t)ARG(1), (int32_t)ARG(2), w, h, &src, (int32_t)ARG(5), (int32_t)ARG(6), w, h, d);
    dc_mark(d);
    RET(12, ARG(8));
}

/* ------------------------------------------------------------------ palettes */

WINAPI_FN(CreatePalette) {
    uint32_t lp = ARG(0);
    uint32_t h = gdi_new(GO_PALETTE);
    GdiObj *o = gdi_get(h, 0);
    o->count = R16(lp + 2);
    if (o->count > 256) o->count = 256;
    for (int i = 0; i < o->count; i++) {
        uint32_t e = R32(lp + 4 + 4 * (uint32_t)i);   /* PALETTEENTRY: r, g, b, flags */
        o->entries[i] = ((e & 0xff) << 16) | (e & 0xff00) | ((e >> 16) & 0xff);
    }
    RET(1, h);
}

WINAPI_FN(SelectPalette) {
    GdiObj *dc = dc_get(ARG(0));
    if (!dc) RET(3, 0);
    uint32_t old = dc->palette ? dc->palette : stock(15);
    dc->palette = ARG(1);
    RET(3, old);
}

WINAPI_FN(RealizePalette) {
    GdiObj *dc = dc_get(ARG(0));
    GdiObj *p = dc ? gdi_get(dc->palette, GO_PALETTE) : NULL;
    if (!dc || !p || !dc->target) RET(1, 0);
    for (int i = 0; i < p->count; i++) dc->target->palette[i] = p->entries[i];
    dc_mark(dc);
    RET(1, (uint32_t)p->count);
}

WINAPI_FN(UnrealizeObject) { RET(1, 1); }

static void palette_entries(GdiObj *p, uint32_t start, uint32_t n, uint32_t out, int set) {
    for (uint32_t i = 0; i < n && start + i < 256; i++) {
        uint32_t a = out + 4 * i;
        if (set) {
            uint32_t e = R32(a);
            p->entries[start + i] = ((e & 0xff) << 16) | (e & 0xff00) | ((e >> 16) & 0xff);
        } else {
            uint32_t c = p->entries[start + i];
            W32(a, ((c >> 16) & 0xff) | (c & 0xff00) | ((c & 0xff) << 16));
        }
    }
}

WINAPI_FN(GetPaletteEntries) {
    GdiObj *p = gdi_get(ARG(0), GO_PALETTE);
    if (!p) RET(4, 0);
    if (!ARG(3)) RET(4, (uint32_t)p->count);
    palette_entries(p, ARG(1), ARG(2), ARG(3), 0);
    RET(4, ARG(2));
}

WINAPI_FN(SetPaletteEntries) {
    GdiObj *p = gdi_get(ARG(0), GO_PALETTE);
    if (!p) RET(4, 0);
    palette_entries(p, ARG(1), ARG(2), ARG(3), 1);
    if ((int)(ARG(1) + ARG(2)) > p->count) p->count = (int)(ARG(1) + ARG(2));
    RET(4, ARG(2));
}

WINAPI_FN(AnimatePalette) {
    GdiObj *p = gdi_get(ARG(0), GO_PALETTE);
    if (p) palette_entries(p, ARG(1), ARG(2), ARG(3), 1);
    RET(4, 1);
}

WINAPI_FN(ResizePalette) {
    GdiObj *p = gdi_get(ARG(0), GO_PALETTE);
    if (p) p->count = (int)(ARG(1) > 256 ? 256 : ARG(1));
    RET(2, p != NULL);
}

WINAPI_FN(GetNearestPaletteIndex) {
    GdiObj *p = gdi_get(ARG(0), GO_PALETTE);
    if (!p) RET(2, 0);
    RET(2, nearest_index(p->entries, p->count ? p->count : 1, colorref_rgb(ARG(1) & 0xffffff)));
}

WINAPI_FN(GetNearestColor) { RET(2, ARG(1)); }

WINAPI_FN(GetSystemPaletteEntries) {
    for (uint32_t i = 0; i < ARG(2) && ARG(1) + i < 256; i++) {
        uint32_t col = g_screen.palette[ARG(1) + i];
        W32(ARG(3) + 4 * i, ((col >> 16) & 0xff) | (col & 0xff00) | ((col & 0xff) << 16));
    }
    RET(4, ARG(2));
}

WINAPI_FN(GetSystemPaletteUse) { RET(1, 1); }
WINAPI_FN(SetSystemPaletteUse) { RET(2, 1); }

TABLE(gdi32_imports,
    IMPORT(G32, GetStockObject), IMPORT(G32, CreateCompatibleDC), IMPORT(G32, CreateDCA), IMPORT(G32, CreateICA),
    IMPORT(G32, DeleteDC), IMPORT(G32, SaveDC), IMPORT(G32, RestoreDC), IMPORT(G32, GetCurrentObject),
    IMPORT(G32, SelectObject), IMPORT(G32, DeleteObject), IMPORT(G32, GetObjectA), IMPORT(G32, GetObjectType),
    IMPORT(G32, GetDeviceCaps), IMPORT(G32, SetTextColor), IMPORT(G32, GetTextColor), IMPORT(G32, SetBkColor),
    IMPORT(G32, GetBkColor), IMPORT(G32, SetBkMode), IMPORT(G32, GetBkMode), IMPORT(G32, SetTextAlign),
    IMPORT(G32, GetTextAlign), IMPORT(G32, SetMapMode), IMPORT(G32, SetROP2), IMPORT(G32, SetStretchBltMode),
    IMPORT(G32, SetViewportOrgEx), IMPORT(G32, SetWindowOrgEx), IMPORT(G32, GdiFlush), IMPORT(G32, GdiSetBatchLimit),
    IMPORT(G32, CreateRectRgn), IMPORT(G32, CreateRectRgnIndirect), IMPORT(G32, SelectClipRgn),
    IMPORT(G32, IntersectClipRect), IMPORT(G32, GetClipBox), IMPORT(G32, CreatePen), IMPORT(G32, CreateSolidBrush),
    IMPORT(G32, CreateBrushIndirect), IMPORT(G32, CreatePatternBrush), IMPORT(G32, PatBlt), IMPORT(G32, MoveToEx),
    IMPORT(G32, LineTo), IMPORT(G32, Polyline), IMPORT(G32, Rectangle), IMPORT(G32, Ellipse), IMPORT(G32, SetPixel),
    IMPORT(G32, GetPixel), IMPORT(G32, CreateFontA), IMPORT(G32, CreateFontIndirectA), IMPORT(G32, AddFontResourceA),
    IMPORT(G32, RemoveFontResourceA), IMPORT(G32, EnumFontFamiliesA), IMPORT(G32, EnumFontFamiliesExA),
    IMPORT(G32, TextOutA), IMPORT(G32, ExtTextOutA), IMPORT(G32, GetTextExtentPoint32A),
    IMPORT(G32, GetTextExtentPointA), IMPORT(G32, GetTextMetricsA), IMPORT(G32, GetCharWidthA),
    IMPORT(G32, GetCharABCWidthsA), IMPORT(G32, GetTextFaceA), IMPORT(G32, CreateCompatibleBitmap),
    IMPORT(G32, CreateBitmap), IMPORT(G32, CreateDIBSection), IMPORT(G32, CreateDIBitmap), IMPORT(G32, GetDIBits),
    IMPORT(G32, SetDIBits), IMPORT(G32, GetBitmapBits), IMPORT(G32, SetBitmapBits), IMPORT(G32, SetDIBColorTable),
    IMPORT(G32, GetDIBColorTable), IMPORT(G32, BitBlt), IMPORT(G32, StretchBlt), IMPORT(G32, StretchDIBits),
    IMPORT(G32, SetDIBitsToDevice), IMPORT(G32, CreatePalette), IMPORT(G32, SelectPalette), IMPORT(G32, RealizePalette),
    IMPORT(G32, UnrealizeObject), IMPORT(G32, GetPaletteEntries), IMPORT(G32, SetPaletteEntries),
    IMPORT(G32, AnimatePalette), IMPORT(G32, ResizePalette), IMPORT(G32, GetNearestPaletteIndex),
    IMPORT(G32, GetNearestColor), IMPORT(G32, GetSystemPaletteEntries), IMPORT(G32, GetSystemPaletteUse),
    IMPORT(G32, SetSystemPaletteUse),
    IMPORT(U32, FillRect), IMPORT(U32, FrameRect), IMPORT(U32, DrawTextA), IMPORT(U32, DrawTextExA),
)
