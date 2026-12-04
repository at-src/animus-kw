/* user32: window classes and windows, the message queue, timers, input state, the cursor,
 * system metrics, rectangles, strings and message boxes.
 *
 * Every window shares the one host display. A window's procedure is guest code, called
 * through guest_call. Input arrives from the host as key and mouse edges and becomes
 * window messages on the next PeekMessage or GetMessage.
 */
#include <ctype.h>
#include <pthread.h>
#include <sched.h>
#include <time.h>

#include "display.h"
#include "font5x7.h"
#include "win32.h"

#define U32 "user32.dll"

#define WM_CREATE 0x0001
#define WM_DESTROY 0x0002
#define WM_MOVE 0x0003
#define WM_SIZE 0x0005
#define WM_ACTIVATE 0x0006
#define WM_SETFOCUS 0x0007
#define WM_KILLFOCUS 0x0008
#define WM_PAINT 0x000f
#define WM_CLOSE 0x0010
#define WM_QUIT 0x0012
#define WM_ERASEBKGND 0x0014
#define WM_SHOWWINDOW 0x0018
#define WM_ACTIVATEAPP 0x001c
#define WM_SETCURSOR 0x0020
#define WM_GETMINMAXINFO 0x0024
#define WM_WINDOWPOSCHANGING 0x0046
#define WM_WINDOWPOSCHANGED 0x0047
#define WM_NCCREATE 0x0081
#define WM_NCDESTROY 0x0082
#define WM_NCCALCSIZE 0x0083
#define WM_NCHITTEST 0x0084
#define WM_NCACTIVATE 0x0086
#define WM_KEYDOWN 0x0100
#define WM_KEYUP 0x0101
#define WM_CHAR 0x0102
#define WM_COMMAND 0x0111
#define WM_SYSKEYDOWN 0x0104
#define WM_SYSKEYUP 0x0105
#define WM_TIMER 0x0113
#define WM_MOUSEMOVE 0x0200
#define WM_LBUTTONDOWN 0x0201
#define WM_LBUTTONUP 0x0202
#define WM_RBUTTONDOWN 0x0204
#define WM_RBUTTONUP 0x0205
#define WM_MBUTTONDOWN 0x0207
#define WM_MBUTTONUP 0x0208
#define WM_MOUSEWHEEL 0x020a

#define GWL_WNDPROC (-4)
#define GWL_HINSTANCE (-6)
#define GWL_ID (-12)
#define GWL_STYLE (-16)
#define GWL_EXSTYLE (-20)
#define GWL_USERDATA (-21)

/* ------------------------------------------------------------------ classes and windows */

typedef struct WndClass {
    char name[64];
    uint32_t atom;
    uint32_t style, proc, extra_class, extra_window, instance, icon, cursor, background, menu;
    uint32_t class_extra_addr;
    int is_edit;              /* the built-in EDIT class */
} WndClass;

typedef struct Window {
    int used;
    uint32_t hwnd;
    WndClass *cls;
    uint32_t proc;
    uint32_t parent;
    uint32_t style, exstyle, id, instance, userdata;
    int32_t x, y, w, h;
    int visible;
    char text[256];
    uint32_t extra;            /* guest memory for GetWindowLong offsets >= 0 */
    uint32_t extra_size;
    uint32_t create_param;
    uint32_t userdata_edit_limit;   /* EM_LIMITTEXT for edit controls; 0 = the text buffer */
} Window;

static void edit_proc(Cpu *c);
static void draw_edits(uint8_t *rgba, int fw, int fh);

#define MAX_CLASSES 128
#define MAX_WINDOWS 512
static WndClass g_classes[MAX_CLASSES];
static int g_class_count;
static Window g_windows[MAX_WINDOWS];
static uint32_t g_focus, g_active, g_capture, g_foreground;

static int name_ieq(const char *a, const char *b) { return strncasecmp_portable(a, b, 1 << 20) == 0; }

static WndClass *class_find(uint32_t name_or_atom) {
    for (int i = 0; i < g_class_count; i++) {
        if (name_or_atom < 0x10000) { if (g_classes[i].atom == name_or_atom) return &g_classes[i]; }
        else if (name_ieq(g_classes[i].name, GSTR(name_or_atom))) return &g_classes[i];
    }
    return NULL;
}

Window *window_get(uint32_t hwnd) {
    if (hwnd < 0x10000 || (hwnd & 3)) return NULL;
    uint32_t i = (hwnd - 0x10000) / 4;
    return i < MAX_WINDOWS && g_windows[i].used ? &g_windows[i] : NULL;
}

uint32_t window_main(void) {
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (g_windows[i].used && !g_windows[i].parent) return g_windows[i].hwnd;
    return 0;
}

static uint32_t call_proc(Window *w, uint32_t msg, uint32_t wp, uint32_t lp);

static uint32_t register_class(uint32_t wc, int ex) {
    if (g_class_count >= MAX_CLASSES) return 0;
    WndClass *k = &g_classes[g_class_count];
    memset(k, 0, sizeof *k);
    uint32_t p = ex ? wc + 4 : wc;   /* WNDCLASSEX starts with cbSize */
    k->style = R32(p);
    k->proc = R32(p + 4);
    k->extra_class = R32(p + 8);
    k->extra_window = R32(p + 12);
    k->instance = R32(p + 16);
    k->icon = R32(p + 20);
    k->cursor = R32(p + 24);
    k->background = R32(p + 28);
    k->menu = R32(p + 32);
    uint32_t name = R32(p + 36);
    if (name < 0x10000) snprintf(k->name, sizeof k->name, "#%u", name);
    else snprintf(k->name, sizeof k->name, "%s", GSTR(name));
    k->atom = 0xc000u + (uint32_t)g_class_count;
    if (k->extra_class) k->class_extra_addr = heap_alloc(k->extra_class, 1);
    g_class_count++;
    log_event("user32", "{\"register_class\":\"%s\",\"proc\":%u}", jesc(k->name), k->proc);
    return k->atom;
}

WINAPI_FN(RegisterClassA) { RET(1, register_class(ARG(0), 0)); }
WINAPI_FN(RegisterClassExA) { RET(1, register_class(ARG(0), 1)); }
WINAPI_FN(UnregisterClassA) { RET(2, 1); }

WINAPI_FN(GetClassInfoA) {
    WndClass *k = class_find(ARG(1));
    if (!k) RET(3, 0);
    uint32_t p = ARG(2);
    W32(p, k->style); W32(p + 4, k->proc); W32(p + 8, k->extra_class); W32(p + 12, k->extra_window);
    W32(p + 16, k->instance); W32(p + 20, k->icon); W32(p + 24, k->cursor); W32(p + 28, k->background);
    W32(p + 32, k->menu); W32(p + 36, ARG(1));
    RET(3, 1);
}

WINAPI_FN(GetClassLongA) {
    Window *w = window_get(ARG(0));
    if (!w || !w->cls) RET(2, 0);
    int32_t idx = (int32_t)ARG(1);
    switch (idx) {
    case -24: RET(2, w->cls->proc);         /* GCL_WNDPROC */
    case -12: RET(2, w->cls->cursor);        /* GCL_HCURSOR */
    case -14: RET(2, w->cls->icon);          /* GCL_HICON */
    case -10: RET(2, w->cls->background);    /* GCL_HBRBACKGROUND */
    case -26: RET(2, w->cls->style);         /* GCL_STYLE */
    }
    if (idx >= 0 && (uint32_t)idx + 4 <= w->cls->extra_class) RET(2, R32(w->cls->class_extra_addr + (uint32_t)idx));
    RET(2, 0);
}

WINAPI_FN(SetClassLongA) {
    Window *w = window_get(ARG(0));
    if (!w || !w->cls) RET(3, 0);
    int32_t idx = (int32_t)ARG(1);
    uint32_t v = ARG(2), old = 0;
    switch (idx) {
    case -24: old = w->cls->proc; w->cls->proc = v; break;
    case -12: old = w->cls->cursor; w->cls->cursor = v; break;
    case -14: old = w->cls->icon; w->cls->icon = v; break;
    case -10: old = w->cls->background; w->cls->background = v; break;
    case -26: old = w->cls->style; w->cls->style = v; break;
    default:
        if (idx >= 0 && (uint32_t)idx + 4 <= w->cls->extra_class) {
            old = R32(w->cls->class_extra_addr + (uint32_t)idx);
            W32(w->cls->class_extra_addr + (uint32_t)idx, v);
        }
    }
    RET(3, old);
}

/* CREATESTRUCTA in guest memory, passed with WM_NCCREATE and WM_CREATE. */
static uint32_t make_createstruct(Window *w, uint32_t class_name, uint32_t title) {
    uint32_t cs = heap_alloc(48, 1);
    W32(cs + 0, w->create_param);
    W32(cs + 4, w->instance);
    W32(cs + 8, 0);
    W32(cs + 12, w->parent);
    W32(cs + 16, (uint32_t)w->h);
    W32(cs + 20, (uint32_t)w->w);
    W32(cs + 24, (uint32_t)w->y);
    W32(cs + 28, (uint32_t)w->x);
    W32(cs + 32, w->style);
    W32(cs + 36, title);
    W32(cs + 40, class_name);
    W32(cs + 44, w->exstyle);
    return cs;
}

#define CW_USEDEFAULT 0x80000000u

static uint32_t create_window(Cpu *c, uint32_t exstyle, uint32_t class_name, uint32_t title, uint32_t style,
                              int32_t x, int32_t y, int32_t width, int32_t height, uint32_t parent, uint32_t menu,
                              uint32_t instance, uint32_t param) {
    (void)c;
    WndClass *k = class_find(class_name);
    if (!k && class_name >= 0x10000) {
        /* system classes (BUTTON, EDIT, STATIC, ...) are plain windows with the default procedure */
        if (g_class_count < MAX_CLASSES) {
            k = &g_classes[g_class_count];
            memset(k, 0, sizeof *k);
            snprintf(k->name, sizeof k->name, "%s", GSTR(class_name));
            k->atom = 0xc000u + (uint32_t)g_class_count++;
            if (name_ieq(k->name, "EDIT")) {
                k->proc = thunk_register(edit_proc, "EDIT");
                k->is_edit = 1;
                g_display_overlay = draw_edits;
            }
        }
    }
    int i = 0;
    while (i < MAX_WINDOWS && g_windows[i].used) i++;
    if (i == MAX_WINDOWS || !k) return 0;
    Window *w = &g_windows[i];
    memset(w, 0, sizeof *w);
    w->used = 1;
    w->hwnd = 0x10000u + 4u * (uint32_t)i;
    w->cls = k;
    w->proc = k->proc;
    w->parent = parent;
    w->style = style;
    w->exstyle = exstyle;
    w->id = menu;
    w->instance = instance;
    w->create_param = param;
    int screen_w = g_screen.w ? g_screen.w : 640, screen_h = g_screen.h ? g_screen.h : 480;
    w->x = (uint32_t)x == CW_USEDEFAULT ? 0 : x;
    w->y = (uint32_t)y == CW_USEDEFAULT ? 0 : y;
    w->w = (uint32_t)width == CW_USEDEFAULT ? screen_w : width;
    w->h = (uint32_t)height == CW_USEDEFAULT ? screen_h : height;
    w->visible = (style & 0x10000000u) != 0;    /* WS_VISIBLE */
    if (title) snprintf(w->text, sizeof w->text, "%s", GSTR(title));
    w->extra_size = k->extra_window;
    if (w->extra_size) w->extra = heap_alloc(w->extra_size, 1);
    log_event("user32", "{\"create_window\":%u,\"class\":\"%s\",\"title\":\"%s\",\"size\":[%d,%d]}",
              w->hwnd, jesc(k->name), jesc(w->text), w->w, w->h);
    if (!parent && !g_focus) { g_focus = g_active = g_foreground = w->hwnd; }
    if (w->proc) {
        uint32_t cs = make_createstruct(w, class_name, title);
        if (!call_proc(w, WM_NCCREATE, 0, cs)) { w->used = 0; return 0; }
        call_proc(w, WM_NCCALCSIZE, 0, 0);
        if ((int32_t)call_proc(w, WM_CREATE, 0, cs) == -1) { w->used = 0; return 0; }
        if (w->visible) {
            call_proc(w, WM_SHOWWINDOW, 1, 0);
            call_proc(w, WM_SIZE, 0, (uint32_t)(w->h << 16 | (w->w & 0xffff)));
        }
    }
    return w->hwnd;
}

/* ------------------------------------------------------------------ edit controls
 *
 * The EDIT class: a single line of text the user types into, with WM_SETTEXT/WM_GETTEXT,
 * EM_LIMITTEXT and EN_CHANGE to the parent. A game that puts edit controls over its own
 * DirectDraw picture expects Windows to draw them on top, so their text and caret are
 * drawn over each presented frame. */

#define WM_SETTEXT 0x000c
#define WM_GETTEXT 0x000d
#define WM_GETTEXTLENGTH 0x000e
#define WM_GETDLGCODE 0x0087
#define EM_GETSEL 0x00b0
#define EM_SETSEL 0x00b1
#define EM_LIMITTEXT 0x00c5
#define EN_CHANGE 0x0300
#define ES_PASSWORD 0x0020u

static void edit_changed(Window *w) {
    Window *p = window_get(w->parent);
    if (p) call_proc(p, WM_COMMAND, (EN_CHANGE << 16) | (w->id & 0xffff), w->hwnd);
}

static void edit_proc(Cpu *c) {
    Window *w = window_get(ARG(0));
    uint32_t msg = ARG(1), wp = ARG(2), lp = ARG(3);
    if (!w) RET(4, 0);
    size_t len = strlen(w->text);
    uint32_t limit = w->userdata_edit_limit ? w->userdata_edit_limit : sizeof w->text - 1;
    switch (msg) {
    case WM_NCCREATE: RET(4, 1);
    case WM_CHAR:
        if (wp == 8) {
            if (len) { w->text[len - 1] = 0; edit_changed(w); }
        } else if (wp >= 0x20 && wp < 0x7f && len < limit && len + 1 < sizeof w->text) {
            w->text[len] = (char)wp;
            w->text[len + 1] = 0;
            edit_changed(w);
        }
        RET(4, 0);
    case WM_SETTEXT:
        snprintf(w->text, sizeof w->text, "%s", lp ? GSTR(lp) : "");
        RET(4, 1);
    case WM_GETTEXT:
        if (!wp) RET(4, 0);
        snprintf((char *)HP(lp), wp, "%s", w->text);
        RET(4, (uint32_t)strlen((char *)HP(lp)));
    case WM_GETTEXTLENGTH: RET(4, (uint32_t)len);
    case WM_GETDLGCODE: RET(4, 0x0081u);                  /* DLGC_WANTCHARS | DLGC_HASSETSEL-ish */
    case EM_LIMITTEXT: w->userdata_edit_limit = wp ? wp : sizeof w->text - 1; RET(4, 0);
    case EM_GETSEL:
        if (wp) W32(wp, (uint32_t)len);
        if (lp) W32(lp, (uint32_t)len);
        RET(4, (uint32_t)len | (uint32_t)len << 16);
    case EM_SETSEL: RET(4, 0);
    }
    RET(4, 0);
}

/* A window is shown only if it and every window it lies inside are visible. */
static int shown_at(Window *w, int32_t *x, int32_t *y) {
    *x = 0, *y = 0;
    for (Window *v = w; v; v = window_get(v->parent)) {
        if (!v->visible) return 0;
        *x += v->x, *y += v->y;
    }
    return 1;
}

static void overlay_px(uint8_t *rgba, int fw, int fh, int x, int y, uint8_t v) {
    if (x < 0 || y < 0 || x >= fw || y >= fh) return;
    uint8_t *p = rgba + ((size_t)y * fw + x) * 4;
    p[0] = p[1] = p[2] = v;
}

static void draw_edits(uint8_t *rgba, int fw, int fh) {
    extern double guest_seconds(void);
    int caret_on = ((int)(guest_seconds() * 2.0) & 1) == 0;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        Window *w = &g_windows[i];
        int32_t x0, y0;
        if (!w->used || !w->cls || !w->cls->is_edit || !shown_at(w, &x0, &y0)) continue;
        int scale = w->h >= 18 ? 2 : 1;
        int adv = 6 * scale, gy = y0 + (w->h - 7 * scale) / 2, gx = x0 + 2;
        size_t n = strlen(w->text);
        size_t fit = (size_t)(w->w > 4 ? (w->w - 4) / adv : 0);
        size_t first = n > fit ? n - fit : 0;     /* keep the end of the text, where typing is */
        for (size_t k = first; k < n; k++) {
            int ch = (w->style & ES_PASSWORD) ? '*' : (unsigned char)w->text[k];
            if (ch < 32 || ch > 126) ch = '?';
            const unsigned char *g = g_font5x7[ch - 32];
            int cx = gx + (int)(k - first) * adv;
            for (int r = 0; r < 7; r++)
                for (int col = 0; col < 5; col++)
                    if (g[r] & (0x10 >> col))
                        for (int sy = 0; sy < scale; sy++)
                            for (int sx = 0; sx < scale; sx++) {
                                overlay_px(rgba, fw, fh, cx + col * scale + sx + 1, gy + r * scale + sy + 1, 0);
                                overlay_px(rgba, fw, fh, cx + col * scale + sx, gy + r * scale + sy, 255);
                            }
        }
        if (g_focus == w->hwnd && caret_on) {
            int cx = gx + (int)(n - first) * adv;
            for (int r = -1; r < 7 * scale + 1; r++) overlay_px(rgba, fw, fh, cx, gy + r, 255);
        }
    }
}

WINAPI_FN(CreateWindowExA) {
    RET(12, create_window(c, ARG(0), ARG(1), ARG(2), ARG(3), (int32_t)ARG(4), (int32_t)ARG(5), (int32_t)ARG(6),
                          (int32_t)ARG(7), ARG(8), ARG(9), ARG(10), ARG(11)));
}

/* Focus changes send WM_KILLFOCUS to the window losing it and WM_SETFOCUS to the one
 * gaining it, each naming the other. */
static uint32_t set_focus(uint32_t hwnd) {
    uint32_t old = g_focus;
    if (old == hwnd) return old;
    g_focus = hwnd;
    Window *o = window_get(old), *n = window_get(hwnd);
    if (o) call_proc(o, WM_KILLFOCUS, hwnd, 0);
    if (n && g_focus == hwnd) call_proc(n, WM_SETFOCUS, old, 0);
    return old;
}

/* When the focus window, or a window it lies inside, is hidden or destroyed, the focus
 * moves to that window's parent (no focus for a top-level window). */
static void focus_leaves(Window *w) {
    for (Window *f = window_get(g_focus); f; f = window_get(f->parent))
        if (f == w) {
            set_focus(w->parent);
            return;
        }
}

WINAPI_FN(DestroyWindow) {
    Window *w = window_get(ARG(0));
    if (!w) RET(1, 0);
    focus_leaves(w);
    call_proc(w, WM_DESTROY, 0, 0);
    call_proc(w, WM_NCDESTROY, 0, 0);
    w->used = 0;
    if (g_focus == ARG(0)) g_focus = 0;
    RET(1, 1);
}

WINAPI_FN(IsWindow) { RET(1, window_get(ARG(0)) != NULL); }
WINAPI_FN(IsWindowVisible) { Window *w = window_get(ARG(0)); RET(1, w && w->visible); }
WINAPI_FN(IsWindowEnabled) { RET(1, window_get(ARG(0)) != NULL); }
WINAPI_FN(EnableWindow) { RET(2, 0); }
WINAPI_FN(IsIconic) { RET(1, 0); }
WINAPI_FN(IsZoomed) { RET(1, 0); }
WINAPI_FN(GetParent) { Window *w = window_get(ARG(0)); RET(1, w ? w->parent : 0); }
WINAPI_FN(GetDesktopWindow) { RET(0, 0x0000fff0u); }
WINAPI_FN(GetWindow) { RET(2, 0); }
WINAPI_FN(GetTopWindow) { RET(1, window_main()); }
WINAPI_FN(GetLastActivePopup) { RET(1, ARG(0)); }
WINAPI_FN(GetWindowThreadProcessId) {
    if (ARG(1)) W32(ARG(1), 1);
    RET(2, t_self ? t_self->id : 1);
}

WINAPI_FN(ShowWindow) {
    Window *w = window_get(ARG(0));
    if (!w) RET(2, 0);
    int was = w->visible;
    w->visible = ARG(1) != 0;
    if (was && !w->visible) focus_leaves(w);
    if (w->visible && !was) {
        call_proc(w, WM_SHOWWINDOW, 1, 0);
        call_proc(w, WM_SIZE, 0, (uint32_t)(w->h << 16 | (w->w & 0xffff)));
        call_proc(w, WM_ACTIVATEAPP, 1, 0);
        call_proc(w, WM_ACTIVATE, 1, 0);
        call_proc(w, WM_SETFOCUS, 0, 0);
    }
    RET(2, (uint32_t)was);
}

WINAPI_FN(UpdateWindow) {
    Window *w = window_get(ARG(0));
    if (w && w->proc) call_proc(w, WM_PAINT, 0, 0);
    RET(1, 1);
}

static void set_pos(Window *w, int32_t x, int32_t y, int32_t cx, int32_t cy, int move, int size) {
    if (move) { w->x = x; w->y = y; }
    if (size) {
        w->w = cx; w->h = cy;
        call_proc(w, WM_SIZE, 0, (uint32_t)(cy << 16 | (cx & 0xffff)));
    }
}

WINAPI_FN(MoveWindow) {
    Window *w = window_get(ARG(0));
    if (w) set_pos(w, (int32_t)ARG(1), (int32_t)ARG(2), (int32_t)ARG(3), (int32_t)ARG(4), 1, 1);
    RET(6, w != NULL);
}

WINAPI_FN(SetWindowPos) {
    Window *w = window_get(ARG(0));
    uint32_t flags = ARG(6);
    if (w) {
        set_pos(w, (int32_t)ARG(2), (int32_t)ARG(3), (int32_t)ARG(4), (int32_t)ARG(5), !(flags & 2), !(flags & 1));
        if (flags & 0x40) w->visible = 1;       /* SWP_SHOWWINDOW */
        if ((flags & 0x80) && w->visible) {     /* SWP_HIDEWINDOW */
            w->visible = 0;
            focus_leaves(w);
        }
    }
    RET(7, w != NULL);
}

WINAPI_FN(BringWindowToTop) { RET(1, 1); }
WINAPI_FN(SetForegroundWindow) { g_foreground = ARG(0); RET(1, 1); }
WINAPI_FN(GetForegroundWindow) { RET(0, g_foreground ? g_foreground : window_main()); }
WINAPI_FN(SetActiveWindow) { uint32_t o = g_active; g_active = ARG(0); RET(1, o); }
WINAPI_FN(GetActiveWindow) { RET(0, g_active ? g_active : window_main()); }
WINAPI_FN(SetFocus) { RET(1, set_focus(ARG(0))); }
WINAPI_FN(GetFocus) { RET(0, g_focus); }
WINAPI_FN(SetCapture) { uint32_t o = g_capture; g_capture = ARG(0); RET(1, o); }
WINAPI_FN(ReleaseCapture) { g_capture = 0; RET(0, 1); }
WINAPI_FN(GetCapture) { RET(0, g_capture); }

WINAPI_FN(FindWindowA) {
    for (int i = 0; i < MAX_WINDOWS; i++) {
        Window *w = &g_windows[i];
        if (!w->used) continue;
        if (ARG(0) && ARG(0) >= 0x10000 && !name_ieq(w->cls->name, GSTR(ARG(0)))) continue;
        if (ARG(1) && strcmp(w->text, GSTR(ARG(1))) != 0) continue;
        if (!ARG(0) && !ARG(1)) continue;
        RET(2, w->hwnd);
    }
    RET(2, 0);
}

WINAPI_FN(SetWindowTextA) {
    Window *w = window_get(ARG(0));
    if (w) snprintf(w->text, sizeof w->text, "%s", ARG(1) ? GSTR(ARG(1)) : "");
    RET(2, w != NULL);
}

WINAPI_FN(GetWindowTextA) {
    Window *w = window_get(ARG(0));
    if (!w || !ARG(2)) RET(3, 0);
    snprintf((char *)HP(ARG(1)), ARG(2), "%s", w->text);
    RET(3, (uint32_t)strlen((char *)HP(ARG(1))));
}

WINAPI_FN(GetWindowTextLengthA) { Window *w = window_get(ARG(0)); RET(1, w ? (uint32_t)strlen(w->text) : 0); }

static uint32_t window_long(Window *w, int32_t idx, int set, uint32_t v) {
    uint32_t *slot = NULL;
    switch (idx) {
    case GWL_WNDPROC: slot = &w->proc; break;
    case GWL_HINSTANCE: slot = &w->instance; break;
    case GWL_ID: slot = &w->id; break;
    case GWL_STYLE: slot = &w->style; break;
    case GWL_EXSTYLE: slot = &w->exstyle; break;
    case GWL_USERDATA: slot = &w->userdata; break;
    case -8: slot = &w->parent; break;   /* GWL_HWNDPARENT */
    }
    if (slot) {
        uint32_t old = *slot;
        if (set) *slot = v;
        return old;
    }
    if (idx >= 0 && (uint32_t)idx + 4 <= w->extra_size) {
        uint32_t old = R32(w->extra + (uint32_t)idx);
        if (set) W32(w->extra + (uint32_t)idx, v);
        return old;
    }
    return 0;
}

WINAPI_FN(GetWindowLongA) { Window *w = window_get(ARG(0)); RET(2, w ? window_long(w, (int32_t)ARG(1), 0, 0) : 0); }
WINAPI_FN(SetWindowLongA) { Window *w = window_get(ARG(0)); RET(3, w ? window_long(w, (int32_t)ARG(1), 1, ARG(2)) : 0); }

static void write_rect(uint32_t p, int32_t l, int32_t t, int32_t r, int32_t b) {
    W32(p, (uint32_t)l); W32(p + 4, (uint32_t)t); W32(p + 8, (uint32_t)r); W32(p + 12, (uint32_t)b);
}

WINAPI_FN(GetClientRect) {
    Window *w = window_get(ARG(0));
    if (!w) { write_rect(ARG(1), 0, 0, g_screen.w, g_screen.h); RET(2, 1); }
    write_rect(ARG(1), 0, 0, w->w, w->h);
    RET(2, 1);
}

WINAPI_FN(GetWindowRect) {
    Window *w = window_get(ARG(0));
    if (!w) { write_rect(ARG(1), 0, 0, g_screen.w ? g_screen.w : 640, g_screen.h ? g_screen.h : 480); RET(2, 1); }
    write_rect(ARG(1), w->x, w->y, w->x + w->w, w->y + w->h);
    RET(2, 1);
}

WINAPI_FN(AdjustWindowRect) { RET(3, 1); }
WINAPI_FN(AdjustWindowRectEx) { RET(4, 1); }

WINAPI_FN(ClientToScreen) {
    Window *w = window_get(ARG(0));
    if (w) { W32(ARG(1), R32(ARG(1)) + (uint32_t)w->x); W32(ARG(1) + 4, R32(ARG(1) + 4) + (uint32_t)w->y); }
    RET(2, 1);
}

WINAPI_FN(ScreenToClient) {
    Window *w = window_get(ARG(0));
    if (w) { W32(ARG(1), R32(ARG(1)) - (uint32_t)w->x); W32(ARG(1) + 4, R32(ARG(1) + 4) - (uint32_t)w->y); }
    RET(2, 1);
}

WINAPI_FN(MapWindowPoints) { RET(4, 0); }
WINAPI_FN(WindowFromPoint) { RET(2, window_main()); }
WINAPI_FN(ChildWindowFromPoint) { RET(3, ARG(0)); }

/* ------------------------------------------------------------------ messages */

typedef struct Msg { uint32_t hwnd, msg, wp, lp, time, x, y; } Msg;

#define QUEUE_SIZE 1024
static Msg g_queue[QUEUE_SIZE];
static int g_qhead, g_qtail;
static pthread_mutex_t g_qlock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_qcond = PTHREAD_COND_INITIALIZER;
static int g_quit_posted;
static uint32_t g_quit_code;
static uint32_t g_last_msg_time;

static uint32_t now_ms(void) {
    extern double guest_seconds(void);
    return (uint32_t)(guest_seconds() * 1000.0) + 10000u;
}

void post_message(uint32_t hwnd, uint32_t msg, uint32_t wp, uint32_t lp) {
    pthread_mutex_lock(&g_qlock);
    int next = (g_qtail + 1) % QUEUE_SIZE;
    if (next != g_qhead) {
        g_queue[g_qtail] = (Msg){ hwnd, msg, wp, lp, now_ms(), (uint32_t)g_input.mouse_x, (uint32_t)g_input.mouse_y };
        g_qtail = next;
        pthread_cond_signal(&g_qcond);
    }
    pthread_mutex_unlock(&g_qlock);
}

static uint32_t call_proc(Window *w, uint32_t msg, uint32_t wp, uint32_t lp) {
    if (!w || !w->proc) return 0;
    uint32_t args[4] = { w->hwnd, msg, wp, lp };
    Cpu *c = &t_self->cpu;
    return guest_call(c, w->proc, 4, args);
}

/* Timers: posted as WM_TIMER when due, or calling the TIMERPROC. */
typedef struct Timer { int used; uint32_t hwnd, id, ms, proc, due; } Timer;
#define MAX_TIMERS 64
static Timer g_timers[MAX_TIMERS];

static void fire_timers(void) {
    uint32_t t = now_ms();
    for (int i = 0; i < MAX_TIMERS; i++) {
        Timer *tm = &g_timers[i];
        if (!tm->used || (int32_t)(t - tm->due) < 0) continue;
        tm->due = t + (tm->ms ? tm->ms : 1);
        post_message(tm->hwnd, WM_TIMER, tm->id, tm->proc);
    }
}

WINAPI_FN(SetTimer) {
    uint32_t hwnd = ARG(0), id = ARG(1);
    for (int i = 0; i < MAX_TIMERS; i++)
        if (g_timers[i].used && g_timers[i].hwnd == hwnd && g_timers[i].id == id) { g_timers[i].used = 0; }
    for (int i = 0; i < MAX_TIMERS; i++)
        if (!g_timers[i].used) {
            g_timers[i] = (Timer){ 1, hwnd, hwnd ? id : (uint32_t)(i + 1), ARG(2), ARG(3), now_ms() + ARG(2) };
            RET(4, g_timers[i].id);
        }
    RET(4, 0);
}

WINAPI_FN(KillTimer) {
    for (int i = 0; i < MAX_TIMERS; i++)
        if (g_timers[i].used && g_timers[i].hwnd == ARG(0) && g_timers[i].id == ARG(1)) {
            g_timers[i].used = 0;
            RET(2, 1);
        }
    RET(2, 0);
}

/* Turns host input edges into messages for the focus window. */
static uint32_t key_lparam(int vk, int up) {
    extern uint32_t vk_to_scan(uint32_t vk);
    return 1u | (vk_to_scan((uint32_t)vk) << 16) | (up ? 0xc0000000u : 0);
}

/* The character a key gives on the US layout, or 0 for a key with none. */
static uint32_t vk_char(int vk, int shift) {
    if (vk >= 0x41 && vk <= 0x5a) return shift ? (uint32_t)vk : (uint32_t)vk + 32;
    if (vk >= 0x30 && vk <= 0x39) return shift ? (uint8_t)")!@#$%^&*("[vk - 0x30] : (uint32_t)vk;
    if (vk >= 0x60 && vk <= 0x69) return (uint32_t)('0' + vk - 0x60);
    switch (vk) {
    case 0x08: return 8;
    case 0x09: return 9;
    case 0x0d: return 13;
    case 0x1b: return 27;
    case 0x20: return ' ';
    case 0x6a: return '*';
    case 0x6b: return '+';
    case 0x6d: return '-';
    case 0x6e: return '.';
    case 0x6f: return '/';
    case 0xba: return shift ? ':' : ';';
    case 0xbb: return shift ? '+' : '=';
    case 0xbc: return shift ? '<' : ',';
    case 0xbd: return shift ? '_' : '-';
    case 0xbe: return shift ? '>' : '.';
    case 0xbf: return shift ? '?' : '/';
    case 0xc0: return shift ? '~' : '`';
    case 0xdb: return shift ? '{' : '[';
    case 0xdc: return shift ? '|' : '\\';
    case 0xdd: return shift ? '}' : ']';
    case 0xde: return shift ? '"' : '\'';
    }
    return 0;
}

static int g_last_mx = -1, g_last_my = -1;

static void pump_input(void) {
    host_poll_input();
    uint32_t target = g_capture ? g_capture : (g_focus ? g_focus : window_main());
    if (!target) return;
    for (int vk = 0; vk < 256; vk++) {
        if (g_input.pressed[vk]) {
            g_input.pressed[vk] = 0;
            int sys = vk == 0x12;   /* VK_MENU */
            post_message(target, sys ? WM_SYSKEYDOWN : WM_KEYDOWN, (uint32_t)vk, key_lparam(vk, 0));
            uint32_t ch = g_input.keys[0x11] || g_input.keys[0x12] ? 0 : vk_char(vk, g_input.keys[0x10]);
            if (ch) post_message(target, WM_CHAR, ch, key_lparam(vk, 0));
        }
        if (g_input.released[vk]) {
            g_input.released[vk] = 0;
            post_message(target, vk == 0x12 ? WM_SYSKEYUP : WM_KEYUP, (uint32_t)vk, key_lparam(vk, 1));
        }
    }
    uint32_t pos = ((uint32_t)g_input.mouse_y << 16) | ((uint32_t)g_input.mouse_x & 0xffff);
    uint32_t mk = (g_input.buttons & 1 ? 1u : 0) | (g_input.buttons & 2 ? 2u : 0) | (g_input.buttons & 4 ? 0x10u : 0);
    if (g_input.mouse_x != g_last_mx || g_input.mouse_y != g_last_my) {
        g_last_mx = g_input.mouse_x;
        g_last_my = g_input.mouse_y;
        post_message(target, WM_MOUSEMOVE, mk, pos);
    }
    static const uint32_t downs[3] = { WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MBUTTONDOWN };
    static const uint32_t ups[3] = { WM_LBUTTONUP, WM_RBUTTONUP, WM_MBUTTONUP };
    for (int b = 0; b < 3; b++) {
        if (g_input.button_down_edges & (1 << b)) post_message(target, downs[b], mk, pos);
        if (g_input.button_up_edges & (1 << b)) post_message(target, ups[b], mk, pos);
    }
    g_input.button_down_edges = g_input.button_up_edges = 0;
}

/* A game that only draws through GDI shows its window here, at most once per 16 ms. */
extern int g_gdi_screen_dirty;
static double g_last_gdi_present;

static void present_gdi_if_dirty(void) {
    extern double guest_seconds(void);
    if (!g_gdi_screen_dirty) return;
    double t = guest_seconds();
    if (t - g_last_gdi_present < 0.016) return;
    g_last_gdi_present = t;
    g_gdi_screen_dirty = 0;
    display_present(&g_screen);
}

static int queue_take(Msg *out, uint32_t hwnd, uint32_t lo, uint32_t hi, int remove) {
    pthread_mutex_lock(&g_qlock);
    for (int i = g_qhead; i != g_qtail; i = (i + 1) % QUEUE_SIZE) {
        Msg *m = &g_queue[i];
        if (hwnd && m->hwnd != hwnd) continue;
        if ((lo || hi) && (m->msg < lo || m->msg > hi)) continue;
        *out = *m;
        if (remove) {
            for (int j = i; j != g_qhead; j = (j - 1 + QUEUE_SIZE) % QUEUE_SIZE)
                g_queue[j] = g_queue[(j - 1 + QUEUE_SIZE) % QUEUE_SIZE];
            g_qhead = (g_qhead + 1) % QUEUE_SIZE;
        }
        pthread_mutex_unlock(&g_qlock);
        return 1;
    }
    pthread_mutex_unlock(&g_qlock);
    return 0;
}

static void write_msg(uint32_t p, const Msg *m) {
    W32(p, m->hwnd); W32(p + 4, m->msg); W32(p + 8, m->wp); W32(p + 12, m->lp);
    W32(p + 16, m->time); W32(p + 20, m->x); W32(p + 24, m->y);
    g_last_msg_time = m->time;
}

static int peek(uint32_t pmsg, uint32_t hwnd, uint32_t lo, uint32_t hi, int remove) {
    fire_timers();
    pump_input();
    present_gdi_if_dirty();
    Msg m;
    if (queue_take(&m, hwnd, lo, hi, remove)) { write_msg(pmsg, &m); return 1; }
    if (g_quit_posted) {
        Msg q = { 0, WM_QUIT, g_quit_code, 0, now_ms(), 0, 0 };
        write_msg(pmsg, &q);
        if (remove) g_quit_posted = 0;
        return 1;
    }
    return 0;
}

WINAPI_FN(PeekMessageA) {
    int got = peek(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4) & 1);
    if (!got) sched_yield();
    RET(5, (uint32_t)got);
}

WINAPI_FN(GetMessageA) {
    for (;;) {
        if (peek(ARG(0), ARG(1), ARG(2), ARG(3), 1)) RET(4, R32(ARG(0) + 4) != WM_QUIT);
        pthread_mutex_lock(&g_qlock);
        struct timespec ts;
        timespec_get(&ts, TIME_UTC);
        ts.tv_nsec += 5000000L;
        if (ts.tv_nsec >= 1000000000L) { ts.tv_sec++; ts.tv_nsec -= 1000000000L; }
        if (g_qhead == g_qtail) pthread_cond_timedwait(&g_qcond, &g_qlock, &ts);
        pthread_mutex_unlock(&g_qlock);
    }
}

WINAPI_FN(WaitMessage) {
    struct timespec ts = { 0, 2000000L };
    nanosleep(&ts, NULL);
    RET(0, 1);
}

WINAPI_FN(MsgWaitForMultipleObjects) {
    struct timespec ts = { 0, 1000000L };
    nanosleep(&ts, NULL);
    RET(5, ARG(0));   /* WAIT_OBJECT_0 + nCount: input available */
}

WINAPI_FN(TranslateMessage) { RET(1, 0); }

WINAPI_FN(DispatchMessageA) {
    uint32_t p = ARG(0);
    uint32_t hwnd = R32(p), msg = R32(p + 4), wp = R32(p + 8), lp = R32(p + 12);
    if (msg == WM_TIMER && lp) {
        uint32_t args[4] = { hwnd, msg, wp, now_ms() };
        guest_call(c, lp, 4, args);
        RET(1, 0);
    }
    Window *w = window_get(hwnd);
    if (!w) w = window_get(window_main());
    RET(1, call_proc(w, msg, wp, lp));
}

WINAPI_FN(PostMessageA) { post_message(ARG(0), ARG(1), ARG(2), ARG(3)); RET(4, 1); }
WINAPI_FN(PostThreadMessageA) { post_message(0, ARG(1), ARG(2), ARG(3)); RET(4, 1); }

WINAPI_FN(SendMessageA) {
    Window *w = window_get(ARG(0));
    if (ARG(0) == 0xffffu) RET(4, 0);    /* HWND_BROADCAST */
    RET(4, w ? call_proc(w, ARG(1), ARG(2), ARG(3)) : 0);
}

WINAPI_FN(SendNotifyMessageA) { post_message(ARG(0), ARG(1), ARG(2), ARG(3)); RET(4, 1); }

WINAPI_FN(CallWindowProcA) {
    uint32_t args[4] = { ARG(1), ARG(2), ARG(3), ARG(4) };
    RET(5, ARG(0) ? guest_call(c, ARG(0), 4, args) : 0);
}

WINAPI_FN(PostQuitMessage) {
    g_quit_posted = 1;
    g_quit_code = ARG(0);
    RET(1, 0);
}

WINAPI_FN(GetMessageTime) { RET(0, g_last_msg_time); }
WINAPI_FN(GetMessagePos) { RET(0, ((uint32_t)g_input.mouse_y << 16) | ((uint32_t)g_input.mouse_x & 0xffff)); }
WINAPI_FN(GetQueueStatus) { RET(1, g_qhead != g_qtail ? 0x00ff00ffu : 0); }
WINAPI_FN(InSendMessage) { RET(0, 0); }
WINAPI_FN(RegisterWindowMessageA) { static uint32_t next = 0xc100; RET(1, next++); }

WINAPI_FN(DefWindowProcA) {
    uint32_t hwnd = ARG(0), msg = ARG(1);
    switch (msg) {
    case WM_NCCREATE: RET(4, 1);
    case WM_CLOSE: {
        Window *w = window_get(hwnd);
        if (w) { call_proc(w, WM_DESTROY, 0, 0); w->used = 0; }
        RET(4, 0);
    }
    case WM_ERASEBKGND: RET(4, 1);
    case WM_NCHITTEST: RET(4, 1);          /* HTCLIENT */
    case WM_SETCURSOR: RET(4, 1);
    case WM_NCACTIVATE: RET(4, 1);
    case WM_SYSKEYDOWN:
        if (ARG(2) == 0x73 && g_input.keys[0x12]) post_message(hwnd, WM_CLOSE, 0, 0);   /* Alt+F4 */
        RET(4, 0);
    }
    RET(4, 0);
}

/* ------------------------------------------------------------------ painting */

WINAPI_FN(InvalidateRect) {
    Window *w = window_get(ARG(0));
    if (w) post_message(w->hwnd, WM_PAINT, 0, 0);
    RET(3, 1);
}

WINAPI_FN(InvalidateRgn) { RET(3, 1); }
WINAPI_FN(ValidateRect) { RET(2, 1); }
WINAPI_FN(ValidateRgn) { RET(2, 1); }
WINAPI_FN(RedrawWindow) { RET(4, 1); }

WINAPI_FN(GetUpdateRect) {
    if (ARG(1)) write_rect(ARG(1), 0, 0, 0, 0);
    RET(3, 0);
}

uint32_t gdi_window_dc(uint32_t hwnd);
void gdi_release_dc(uint32_t hdc);

WINAPI_FN(BeginPaint) {
    uint32_t ps = ARG(1);
    uint32_t hdc = gdi_window_dc(ARG(0));
    memset(HP(ps), 0, 64);
    W32(ps, hdc);
    Window *w = window_get(ARG(0));
    write_rect(ps + 8, 0, 0, w ? w->w : g_screen.w, w ? w->h : g_screen.h);
    RET(2, hdc);
}

WINAPI_FN(EndPaint) { gdi_release_dc(R32(ARG(1))); RET(2, 1); }
WINAPI_FN(GetDC) { RET(1, gdi_window_dc(ARG(0))); }
WINAPI_FN(GetWindowDC) { RET(1, gdi_window_dc(ARG(0))); }
WINAPI_FN(GetDCEx) { RET(3, gdi_window_dc(ARG(0))); }
WINAPI_FN(ReleaseDC) { gdi_release_dc(ARG(1)); RET(2, 1); }

/* ------------------------------------------------------------------ input state and cursor */

static int g_cursor_count;

WINAPI_FN(GetAsyncKeyState) {
    host_poll_input();
    uint32_t vk = ARG(0) & 0xff;
    int down = g_input.keys[vk];
    if (vk == 1) down = g_input.buttons & 1;
    else if (vk == 2) down = (g_input.buttons >> 1) & 1;
    else if (vk == 4) down = (g_input.buttons >> 2) & 1;
    RET(1, down ? 0x8000u : 0);
}

WINAPI_FN(GetKeyState) {
    uint32_t vk = ARG(0) & 0xff;
    int down = g_input.keys[vk];
    if (vk == 1) down = g_input.buttons & 1;
    else if (vk == 2) down = (g_input.buttons >> 1) & 1;
    RET(1, down ? 0xff80u : 0);
}

WINAPI_FN(GetKeyboardState) {
    for (int i = 0; i < 256; i++) W8(ARG(0) + (uint32_t)i, g_input.keys[i] ? 0x80 : 0);
    RET(1, 1);
}

WINAPI_FN(SetKeyboardState) { RET(1, 1); }
WINAPI_FN(GetKeyboardLayout) { RET(1, 0x04090409u); }
WINAPI_FN(GetKeyboardType) { RET(1, ARG(0) == 0 ? 4u : ARG(0) == 2 ? 12u : 0u); }

/* Set 1 scan codes for the common keys. */
static const uint8_t g_scan_of_vk[256] = {
    [0x08] = 0x0e, [0x09] = 0x0f, [0x0d] = 0x1c, [0x10] = 0x2a, [0x11] = 0x1d, [0x12] = 0x38, [0x1b] = 0x01,
    [0x20] = 0x39, [0x21] = 0x49, [0x22] = 0x51, [0x23] = 0x4f, [0x24] = 0x47, [0x25] = 0x4b, [0x26] = 0x48,
    [0x27] = 0x4d, [0x28] = 0x50, [0x2d] = 0x52, [0x2e] = 0x53,
    [0x30] = 0x0b, [0x31] = 0x02, [0x32] = 0x03, [0x33] = 0x04, [0x34] = 0x05, [0x35] = 0x06, [0x36] = 0x07,
    [0x37] = 0x08, [0x38] = 0x09, [0x39] = 0x0a,
    [0x41] = 0x1e, [0x42] = 0x30, [0x43] = 0x2e, [0x44] = 0x20, [0x45] = 0x12, [0x46] = 0x21, [0x47] = 0x22,
    [0x48] = 0x23, [0x49] = 0x17, [0x4a] = 0x24, [0x4b] = 0x25, [0x4c] = 0x26, [0x4d] = 0x32, [0x4e] = 0x31,
    [0x4f] = 0x18, [0x50] = 0x19, [0x51] = 0x10, [0x52] = 0x13, [0x53] = 0x1f, [0x54] = 0x14, [0x55] = 0x16,
    [0x56] = 0x2f, [0x57] = 0x11, [0x58] = 0x2d, [0x59] = 0x15, [0x5a] = 0x2c,
    [0x70] = 0x3b, [0x71] = 0x3c, [0x72] = 0x3d, [0x73] = 0x3e, [0x74] = 0x3f, [0x75] = 0x40, [0x76] = 0x41,
    [0x77] = 0x42, [0x78] = 0x43, [0x79] = 0x44, [0x7a] = 0x57, [0x7b] = 0x58,
    [0xa0] = 0x2a, [0xa1] = 0x36, [0xa2] = 0x1d, [0xa3] = 0x1d, [0xba] = 0x27, [0xbb] = 0x0d, [0xbc] = 0x33,
    [0xbd] = 0x0c, [0xbe] = 0x34, [0xbf] = 0x35, [0xc0] = 0x29, [0xdb] = 0x1a, [0xdc] = 0x2b, [0xdd] = 0x1b,
    [0xde] = 0x28,
};

uint32_t vk_to_scan(uint32_t vk) { return vk < 256 ? g_scan_of_vk[vk] : 0; }

static uint32_t scan_to_vk(uint32_t scan) {
    for (uint32_t vk = 1; vk < 256; vk++)
        if (g_scan_of_vk[vk] == scan) return vk;
    return 0;
}

WINAPI_FN(MapVirtualKeyA) {
    uint32_t code = ARG(0), type = ARG(1);
    switch (type) {
    case 0: RET(2, vk_to_scan(code));
    case 1: case 3: RET(2, scan_to_vk(code));
    case 2: RET(2, (code >= 0x30 && code <= 0x5a) ? code : 0);
    }
    RET(2, 0);
}

WINAPI_FN(MapVirtualKeyExA) {
    uint32_t code = ARG(0), type = ARG(1);
    if (type == 0) RET(3, vk_to_scan(code));
    if (type == 1 || type == 3) RET(3, scan_to_vk(code));
    RET(3, (code >= 0x30 && code <= 0x5a) ? code : 0);
}

WINAPI_FN(GetKeyNameTextA) {
    uint32_t scan = (ARG(0) >> 16) & 0xff;
    uint32_t vk = scan_to_vk(scan);
    char name[32];
    if ((vk >= 0x30 && vk <= 0x39) || (vk >= 0x41 && vk <= 0x5a)) snprintf(name, sizeof name, "%c", (char)vk);
    else if (vk >= 0x70 && vk <= 0x7b) snprintf(name, sizeof name, "F%u", vk - 0x6f);
    else {
        const char *n = "Key";
        switch (vk) {
        case 0x20: n = "Space"; break; case 0x0d: n = "Enter"; break; case 0x1b: n = "Esc"; break;
        case 0x08: n = "Backspace"; break; case 0x09: n = "Tab"; break; case 0x10: n = "Shift"; break;
        case 0x11: n = "Ctrl"; break; case 0x12: n = "Alt"; break; case 0x25: n = "Left"; break;
        case 0x26: n = "Up"; break; case 0x27: n = "Right"; break; case 0x28: n = "Down"; break;
        }
        snprintf(name, sizeof name, "%s", n);
    }
    if (!ARG(2)) RET(3, 0);
    snprintf((char *)HP(ARG(1)), ARG(2), "%s", name);
    RET(3, (uint32_t)strlen(name));
}

WINAPI_FN(ToAscii) {
    uint32_t vk = ARG(0);
    if ((vk >= 0x30 && vk <= 0x39) || vk == 0x20) { W16(ARG(3), (uint16_t)vk); RET(5, 1); }
    if (vk >= 0x41 && vk <= 0x5a) {
        int shift = R8(ARG(2) + 0x10) & 0x80;
        W16(ARG(3), (uint16_t)(shift ? vk : (uint32_t)tolower((int)vk)));
        RET(5, 1);
    }
    RET(5, 0);
}

WINAPI_FN(ToAsciiEx) {
    uint32_t vk = ARG(0);
    if ((vk >= 0x30 && vk <= 0x39) || vk == 0x20) { W16(ARG(3), (uint16_t)vk); RET(6, 1); }
    if (vk >= 0x41 && vk <= 0x5a) {
        int shift = R8(ARG(2) + 0x10) & 0x80;
        W16(ARG(3), (uint16_t)(shift ? vk : (uint32_t)tolower((int)vk)));
        RET(6, 1);
    }
    RET(6, 0);
}

WINAPI_FN(VkKeyScanA) { uint32_t ch = ARG(0) & 0xff; RET(1, isalpha((int)ch) ? (uint32_t)toupper((int)ch) : ch); }
WINAPI_FN(keybd_event) { input_key((int)(ARG(0) & 0xff), !(ARG(2) & 2)); RET(4, 0); }

WINAPI_FN(GetCursorPos) {
    W32(ARG(0), (uint32_t)g_input.mouse_x);
    W32(ARG(0) + 4, (uint32_t)g_input.mouse_y);
    RET(1, 1);
}

WINAPI_FN(SetCursorPos) {
    g_input.mouse_x = (int32_t)ARG(0);
    g_input.mouse_y = (int32_t)ARG(1);
    g_last_mx = g_input.mouse_x;
    g_last_my = g_input.mouse_y;
    RET(2, 1);
}

WINAPI_FN(ShowCursor) { g_cursor_count += ARG(0) ? 1 : -1; RET(1, (uint32_t)g_cursor_count); }
WINAPI_FN(SetCursor) { static uint32_t cur; uint32_t o = cur; cur = ARG(0); RET(1, o); }
WINAPI_FN(GetCursor) { RET(0, 0x00020001u); }
WINAPI_FN(ClipCursor) { RET(1, 1); }
WINAPI_FN(GetClipCursor) { write_rect(ARG(0), 0, 0, g_screen.w, g_screen.h); RET(1, 1); }
WINAPI_FN(LoadCursorA) { RET(2, 0x00020001u); }
WINAPI_FN(LoadCursorFromFileA) { RET(1, 0x00020001u); }
WINAPI_FN(CreateCursor) { RET(7, 0x00020002u); }
WINAPI_FN(DestroyCursor) { RET(1, 1); }
WINAPI_FN(LoadIconA) { RET(2, 0x00020010u); }
WINAPI_FN(DestroyIcon) { RET(1, 1); }
WINAPI_FN(LoadImageA) { RET(6, 0x00020020u); }
WINAPI_FN(GetCaretBlinkTime) { RET(0, 530); }
WINAPI_FN(GetDoubleClickTime) { RET(0, 500); }
WINAPI_FN(CreateCaret) { RET(4, 1); }
WINAPI_FN(DestroyCaret) { RET(0, 1); }
WINAPI_FN(SetCaretPos) { RET(2, 1); }
WINAPI_FN(ShowCaret) { RET(1, 1); }
WINAPI_FN(HideCaret) { RET(1, 1); }
WINAPI_FN(SetWindowsHookExA) { RET(4, 0x00030001u); }
WINAPI_FN(UnhookWindowsHookEx) { RET(1, 1); }
WINAPI_FN(CallNextHookEx) { RET(4, 0); }
WINAPI_FN(MessageBeep) { RET(1, 1); }

/* ------------------------------------------------------------------ metrics and settings */

WINAPI_FN(GetSystemMetrics) {
    int w = g_screen.w ? g_screen.w : 800, h = g_screen.h ? g_screen.h : 600;
    switch (ARG(0)) {
    case 0: RET(1, (uint32_t)w);              /* SM_CXSCREEN */
    case 1: RET(1, (uint32_t)h);              /* SM_CYSCREEN */
    case 2: case 3: RET(1, 16);               /* scroll bar sizes */
    case 4: RET(1, 19);                       /* SM_CYCAPTION */
    case 5: case 6: RET(1, 1);                /* border */
    case 7: case 8: RET(1, 3);                /* dialog frame */
    case 11: case 12: RET(1, 32);             /* icon */
    case 13: case 14: RET(1, 32);             /* cursor */
    case 15: RET(1, 19);                      /* SM_CYMENU */
    case 16: RET(1, (uint32_t)w);             /* SM_CXFULLSCREEN */
    case 17: RET(1, (uint32_t)h);
    case 19: RET(1, 1);                       /* SM_MOUSEPRESENT */
    case 32: case 33: RET(1, 4);              /* frame */
    case 43: RET(1, 3);                       /* SM_CMOUSEBUTTONS */
    case 75: RET(1, 1);                       /* SM_MOUSEWHEELPRESENT */
    case 78: RET(1, (uint32_t)w);             /* SM_CXVIRTUALSCREEN */
    case 79: RET(1, (uint32_t)h);
    case 80: RET(1, 1);                       /* SM_CMONITORS */
    }
    RET(1, 0);
}

WINAPI_FN(SystemParametersInfoA) {
    uint32_t action = ARG(0), pv = ARG(2);
    if (action == 0x0030 && pv) write_rect(pv, 0, 0, g_screen.w ? g_screen.w : 800, g_screen.h ? g_screen.h : 600);
    else if (pv && (action == 0x0003 || action == 0x000a || action == 0x0068 || action == 0x0070)) W32(pv, 0);
    RET(4, 1);
}

static const uint32_t g_sys_colors[31] = {
    0xc8c8c8, 0x000000, 0x800000, 0x808080, 0xc0c0c0, 0xffffff, 0x000000, 0x000000, 0x000000, 0xffffff,
    0xc0c0c0, 0xc0c0c0, 0x808080, 0x800000, 0xffffff, 0xc0c0c0, 0x808080, 0x808080, 0x000000, 0xc0c0c0,
    0xffffff, 0x404040, 0xc0c0c0, 0x000000, 0xffffe1, 0xb5b5b5, 0x0000ff, 0x1084d0, 0xb5b5b5, 0x0066cc, 0xf0f0f0,
};

WINAPI_FN(GetSysColor) { RET(1, ARG(0) < 31 ? g_sys_colors[ARG(0)] : 0); }
WINAPI_FN(SetSysColors) { RET(3, 1); }
WINAPI_FN(GetSysColorBrush) { RET(1, 0x00040000u + ARG(0)); }

/* ------------------------------------------------------------------ rectangles */

WINAPI_FN(SetRect) { write_rect(ARG(0), (int32_t)ARG(1), (int32_t)ARG(2), (int32_t)ARG(3), (int32_t)ARG(4)); RET(5, 1); }
WINAPI_FN(SetRectEmpty) { write_rect(ARG(0), 0, 0, 0, 0); RET(1, 1); }
WINAPI_FN(CopyRect) { memmove(HP(ARG(0)), HP(ARG(1)), 16); RET(2, 1); }

WINAPI_FN(IsRectEmpty) {
    int32_t l = (int32_t)R32(ARG(0)), t = (int32_t)R32(ARG(0) + 4), r = (int32_t)R32(ARG(0) + 8),
            b = (int32_t)R32(ARG(0) + 12);
    RET(1, r <= l || b <= t);
}

WINAPI_FN(PtInRect) {
    int32_t x = (int32_t)ARG(1), y = (int32_t)ARG(2);
    uint32_t r = ARG(0);
    RET(3, x >= (int32_t)R32(r) && x < (int32_t)R32(r + 8) && y >= (int32_t)R32(r + 4) && y < (int32_t)R32(r + 12));
}

WINAPI_FN(OffsetRect) {
    uint32_t r = ARG(0);
    int32_t dx = (int32_t)ARG(1), dy = (int32_t)ARG(2);
    write_rect(r, (int32_t)R32(r) + dx, (int32_t)R32(r + 4) + dy, (int32_t)R32(r + 8) + dx, (int32_t)R32(r + 12) + dy);
    RET(3, 1);
}

WINAPI_FN(InflateRect) {
    uint32_t r = ARG(0);
    int32_t dx = (int32_t)ARG(1), dy = (int32_t)ARG(2);
    write_rect(r, (int32_t)R32(r) - dx, (int32_t)R32(r + 4) - dy, (int32_t)R32(r + 8) + dx, (int32_t)R32(r + 12) + dy);
    RET(3, 1);
}

static int32_t max32(int32_t a, int32_t b) { return a > b ? a : b; }
static int32_t min32(int32_t a, int32_t b) { return a < b ? a : b; }

WINAPI_FN(IntersectRect) {
    uint32_t d = ARG(0), a = ARG(1), b = ARG(2);
    int32_t l = max32((int32_t)R32(a), (int32_t)R32(b)), t = max32((int32_t)R32(a + 4), (int32_t)R32(b + 4));
    int32_t r = min32((int32_t)R32(a + 8), (int32_t)R32(b + 8)), bo = min32((int32_t)R32(a + 12), (int32_t)R32(b + 12));
    if (r <= l || bo <= t) { write_rect(d, 0, 0, 0, 0); RET(3, 0); }
    write_rect(d, l, t, r, bo);
    RET(3, 1);
}

WINAPI_FN(UnionRect) {
    uint32_t d = ARG(0), a = ARG(1), b = ARG(2);
    write_rect(d, min32((int32_t)R32(a), (int32_t)R32(b)), min32((int32_t)R32(a + 4), (int32_t)R32(b + 4)),
               max32((int32_t)R32(a + 8), (int32_t)R32(b + 8)), max32((int32_t)R32(a + 12), (int32_t)R32(b + 12)));
    RET(3, 1);
}

WINAPI_FN(EqualRect) { RET(2, memcmp(HP(ARG(0)), HP(ARG(1)), 16) == 0); }

/* ------------------------------------------------------------------ strings */

WINAPI_FN(CharUpperA) {
    uint32_t p = ARG(0);
    if (p < 0x10000) RET(1, (uint32_t)toupper((int)p));
    for (uint32_t a = p; R8(a); a++) W8(a, (uint8_t)toupper(R8(a)));
    RET(1, p);
}

WINAPI_FN(CharLowerA) {
    uint32_t p = ARG(0);
    if (p < 0x10000) RET(1, (uint32_t)tolower((int)p));
    for (uint32_t a = p; R8(a); a++) W8(a, (uint8_t)tolower(R8(a)));
    RET(1, p);
}

WINAPI_FN(CharUpperBuffA) {
    for (uint32_t i = 0; i < ARG(1); i++) W8(ARG(0) + i, (uint8_t)toupper(R8(ARG(0) + i)));
    RET(2, ARG(1));
}

WINAPI_FN(CharNextA) { RET(1, R8(ARG(0)) ? ARG(0) + 1 : ARG(0)); }
WINAPI_FN(CharPrevA) { RET(2, ARG(1) > ARG(0) ? ARG(1) - 1 : ARG(0)); }
WINAPI_FN(IsCharAlphaA) { RET(1, isalpha((int)(ARG(0) & 0xff)) != 0); }
WINAPI_FN(IsCharAlphaNumericA) { RET(1, isalnum((int)(ARG(0) & 0xff)) != 0); }
WINAPI_FN(IsCharUpperA) { RET(1, isupper((int)(ARG(0) & 0xff)) != 0); }
WINAPI_FN(IsCharLowerA) { RET(1, islower((int)(ARG(0) & 0xff)) != 0); }

/* wsprintf: the guest's own format string and stack arguments (cdecl). */
uint32_t guest_vsprintf(uint32_t dst, uint32_t cap, uint32_t fmt, uint32_t args);

WINAPI_FN(wsprintfA) { RET_CDECL(guest_vsprintf(ARG(0), 1024, ARG(1), c->esp + 12)); }
WINAPI_FN(wvsprintfA) { RET(3, guest_vsprintf(ARG(0), 1024, ARG(1), ARG(2))); }

/* LoadString reads string table resources: block (id / 16 + 1), entry id % 16. */
uint32_t resource_find(uint32_t module, uint32_t name, uint32_t type);

WINAPI_FN(LoadStringA) {
    uint32_t module = ARG(0), id = ARG(1), buf = ARG(2), cap = ARG(3);
    if (!cap) RET(4, 0);
    W8(buf, 0);
    uint32_t data = resource_find(module, id / 16 + 1, 6);
    if (!data) RET(4, 0);
    uint32_t p = data;
    for (uint32_t i = 0; i < (id & 15); i++) p += 2 + 2 * (uint32_t)R16(p);
    uint32_t len = R16(p);
    if (len >= cap) len = cap - 1;
    for (uint32_t i = 0; i < len; i++) {
        uint16_t ch = R16(p + 2 + 2 * i);
        W8(buf + i, ch < 0x100 ? (uint8_t)ch : '?');
    }
    W8(buf + len, 0);
    RET(4, len);
}

/* ------------------------------------------------------------------ dialogs and misc */

WINAPI_FN(MessageBoxA) {
    log_event("message-box", "{\"title\":\"%s\",\"text\":\"%s\",\"type\":%u}",
              jesc(ARG(2) ? GSTR(ARG(2)) : ""), jesc(ARG(1) ? GSTR(ARG(1)) : ""), ARG(3));
    uint32_t type = ARG(3) & 0xf;
    RET(4, type == 4 || type == 3 ? 6u : 1u);   /* IDYES for yes/no, otherwise IDOK */
}

WINAPI_FN(DialogBoxParamA) {
    log_event("dialog", "{\"template\":%u}", ARG(1));
    RET(5, 1);
}

WINAPI_FN(CreateDialogParamA) { RET(5, 0); }
WINAPI_FN(EndDialog) { RET(2, 1); }
WINAPI_FN(GetDlgItem) { RET(2, 0); }
WINAPI_FN(SetDlgItemTextA) { RET(3, 1); }
WINAPI_FN(GetDlgItemTextA) { if (ARG(3)) W8(ARG(2), 0); RET(4, 0); }
WINAPI_FN(SendDlgItemMessageA) { RET(5, 0); }
WINAPI_FN(CheckDlgButton) { RET(3, 1); }
WINAPI_FN(IsDlgButtonChecked) { RET(2, 0); }
WINAPI_FN(WinHelpA) { RET(4, 1); }

WINAPI_FN(OpenClipboard) { RET(1, 1); }
WINAPI_FN(CloseClipboard) { RET(0, 1); }
WINAPI_FN(EmptyClipboard) { RET(0, 1); }
WINAPI_FN(GetClipboardData) { RET(1, 0); }
WINAPI_FN(SetClipboardData) { RET(2, ARG(1)); }
WINAPI_FN(IsClipboardFormatAvailable) { RET(1, 0); }

WINAPI_FN(GetMenu) { RET(1, 0); }
WINAPI_FN(SetMenu) { RET(2, 1); }
WINAPI_FN(DrawMenuBar) { RET(1, 1); }
WINAPI_FN(GetSystemMenu) { RET(2, 0); }
WINAPI_FN(EnumDisplaySettingsA) {
    uint32_t mode = ARG(1), dm = ARG(2);
    static const int modes[][3] = { {640, 480, 8}, {640, 480, 16}, {800, 600, 8}, {800, 600, 16}, {800, 600, 32},
                                    {1024, 768, 16}, {1024, 768, 32} };
    uint32_t n = sizeof modes / sizeof modes[0];
    if (mode != 0xffffffffu && mode >= n) RET(3, 0);
    uint32_t k = mode == 0xffffffffu ? 4 : mode;
    W32(dm + 104, (uint32_t)modes[k][2]);
    W32(dm + 108, (uint32_t)modes[k][0]);
    W32(dm + 112, (uint32_t)modes[k][1]);
    W32(dm + 120, 60);
    RET(3, 1);
}

WINAPI_FN(ChangeDisplaySettingsA) {
    uint32_t dm = ARG(0);
    if (dm) display_set_mode((int)R32(dm + 108), (int)R32(dm + 112), (int)R32(dm + 104) ? (int)R32(dm + 104) : 32);
    RET(2, 0);   /* DISP_CHANGE_SUCCESSFUL */
}

WINAPI_FN(EnumWindows) { RET(2, 1); }
WINAPI_FN(EnumThreadWindows) { RET(3, 1); }
WINAPI_FN(ExitWindowsEx) { RET(2, 0); }
WINAPI_FN(GetProcessWindowStation) { RET(0, 0x00050001u); }
WINAPI_FN(GetUserObjectInformationA) { if (ARG(4)) W32(ARG(4), 0); RET(5, 1); }
WINAPI_FN(MonitorFromWindow) { RET(2, 0x00060001u); }
WINAPI_FN(GetMonitorInfoA) {
    uint32_t p = ARG(1);
    write_rect(p + 4, 0, 0, g_screen.w ? g_screen.w : 800, g_screen.h ? g_screen.h : 600);
    write_rect(p + 20, 0, 0, g_screen.w ? g_screen.w : 800, g_screen.h ? g_screen.h : 600);
    W32(p + 36, 1);
    RET(2, 1);
}

TABLE(user32_imports,
    IMPORT(U32, RegisterClassA), IMPORT(U32, RegisterClassExA), IMPORT(U32, UnregisterClassA), IMPORT(U32, GetClassInfoA),
    IMPORT(U32, GetClassLongA), IMPORT(U32, SetClassLongA), IMPORT(U32, CreateWindowExA), IMPORT(U32, DestroyWindow),
    IMPORT(U32, IsWindow), IMPORT(U32, IsWindowVisible), IMPORT(U32, IsWindowEnabled), IMPORT(U32, EnableWindow),
    IMPORT(U32, IsIconic), IMPORT(U32, IsZoomed), IMPORT(U32, GetParent), IMPORT(U32, GetDesktopWindow),
    IMPORT(U32, GetWindow), IMPORT(U32, GetTopWindow), IMPORT(U32, GetLastActivePopup),
    IMPORT(U32, GetWindowThreadProcessId), IMPORT(U32, ShowWindow), IMPORT(U32, UpdateWindow), IMPORT(U32, MoveWindow),
    IMPORT(U32, SetWindowPos), IMPORT(U32, BringWindowToTop), IMPORT(U32, SetForegroundWindow),
    IMPORT(U32, GetForegroundWindow), IMPORT(U32, SetActiveWindow), IMPORT(U32, GetActiveWindow), IMPORT(U32, SetFocus),
    IMPORT(U32, GetFocus), IMPORT(U32, SetCapture), IMPORT(U32, ReleaseCapture), IMPORT(U32, GetCapture),
    IMPORT(U32, FindWindowA), IMPORT(U32, SetWindowTextA), IMPORT(U32, GetWindowTextA), IMPORT(U32, GetWindowTextLengthA),
    IMPORT(U32, GetWindowLongA), IMPORT(U32, SetWindowLongA), IMPORT(U32, GetClientRect), IMPORT(U32, GetWindowRect),
    IMPORT(U32, AdjustWindowRect), IMPORT(U32, AdjustWindowRectEx), IMPORT(U32, ClientToScreen), IMPORT(U32, ScreenToClient),
    IMPORT(U32, MapWindowPoints), IMPORT(U32, WindowFromPoint), IMPORT(U32, ChildWindowFromPoint),
    IMPORT(U32, SetTimer), IMPORT(U32, KillTimer), IMPORT(U32, PeekMessageA), IMPORT(U32, GetMessageA),
    IMPORT(U32, WaitMessage), IMPORT(U32, MsgWaitForMultipleObjects), IMPORT(U32, TranslateMessage),
    IMPORT(U32, DispatchMessageA), IMPORT(U32, PostMessageA), IMPORT(U32, PostThreadMessageA), IMPORT(U32, SendMessageA),
    IMPORT(U32, SendNotifyMessageA), IMPORT(U32, CallWindowProcA), IMPORT(U32, PostQuitMessage), IMPORT(U32, GetMessageTime),
    IMPORT(U32, GetMessagePos), IMPORT(U32, GetQueueStatus), IMPORT(U32, InSendMessage), IMPORT(U32, RegisterWindowMessageA),
    IMPORT(U32, DefWindowProcA), IMPORT(U32, InvalidateRect), IMPORT(U32, InvalidateRgn), IMPORT(U32, ValidateRect),
    IMPORT(U32, ValidateRgn), IMPORT(U32, RedrawWindow), IMPORT(U32, GetUpdateRect), IMPORT(U32, BeginPaint),
    IMPORT(U32, EndPaint), IMPORT(U32, GetDC), IMPORT(U32, GetWindowDC), IMPORT(U32, GetDCEx), IMPORT(U32, ReleaseDC),
    IMPORT(U32, GetAsyncKeyState), IMPORT(U32, GetKeyState), IMPORT(U32, GetKeyboardState), IMPORT(U32, SetKeyboardState),
    IMPORT(U32, GetKeyboardLayout), IMPORT(U32, GetKeyboardType), IMPORT(U32, MapVirtualKeyA), IMPORT(U32, MapVirtualKeyExA),
    IMPORT(U32, GetKeyNameTextA), IMPORT(U32, ToAscii), IMPORT(U32, ToAsciiEx), IMPORT(U32, VkKeyScanA),
    IMPORT(U32, keybd_event), IMPORT(U32, GetCursorPos), IMPORT(U32, SetCursorPos), IMPORT(U32, ShowCursor),
    IMPORT(U32, SetCursor), IMPORT(U32, GetCursor), IMPORT(U32, ClipCursor), IMPORT(U32, GetClipCursor),
    IMPORT(U32, LoadCursorA), IMPORT(U32, LoadCursorFromFileA), IMPORT(U32, CreateCursor), IMPORT(U32, DestroyCursor),
    IMPORT(U32, LoadIconA), IMPORT(U32, DestroyIcon), IMPORT(U32, LoadImageA), IMPORT(U32, GetCaretBlinkTime),
    IMPORT(U32, GetDoubleClickTime), IMPORT(U32, CreateCaret), IMPORT(U32, DestroyCaret), IMPORT(U32, SetCaretPos),
    IMPORT(U32, ShowCaret), IMPORT(U32, HideCaret), IMPORT(U32, SetWindowsHookExA), IMPORT(U32, UnhookWindowsHookEx),
    IMPORT(U32, CallNextHookEx), IMPORT(U32, MessageBeep), IMPORT(U32, GetSystemMetrics), IMPORT(U32, SystemParametersInfoA),
    IMPORT(U32, GetSysColor), IMPORT(U32, SetSysColors), IMPORT(U32, GetSysColorBrush), IMPORT(U32, SetRect),
    IMPORT(U32, SetRectEmpty), IMPORT(U32, CopyRect), IMPORT(U32, IsRectEmpty), IMPORT(U32, PtInRect),
    IMPORT(U32, OffsetRect), IMPORT(U32, InflateRect), IMPORT(U32, IntersectRect), IMPORT(U32, UnionRect),
    IMPORT(U32, EqualRect), IMPORT(U32, CharUpperA), IMPORT(U32, CharLowerA), IMPORT(U32, CharUpperBuffA),
    IMPORT(U32, CharNextA), IMPORT(U32, CharPrevA), IMPORT(U32, IsCharAlphaA), IMPORT(U32, IsCharAlphaNumericA),
    IMPORT(U32, IsCharUpperA), IMPORT(U32, IsCharLowerA), IMPORT(U32, wsprintfA), IMPORT(U32, wvsprintfA),
    IMPORT(U32, LoadStringA), IMPORT(U32, MessageBoxA), IMPORT(U32, DialogBoxParamA), IMPORT(U32, CreateDialogParamA),
    IMPORT(U32, EndDialog), IMPORT(U32, GetDlgItem), IMPORT(U32, SetDlgItemTextA), IMPORT(U32, GetDlgItemTextA),
    IMPORT(U32, SendDlgItemMessageA), IMPORT(U32, CheckDlgButton), IMPORT(U32, IsDlgButtonChecked), IMPORT(U32, WinHelpA),
    IMPORT(U32, OpenClipboard), IMPORT(U32, CloseClipboard), IMPORT(U32, EmptyClipboard), IMPORT(U32, GetClipboardData),
    IMPORT(U32, SetClipboardData), IMPORT(U32, IsClipboardFormatAvailable), IMPORT(U32, GetMenu), IMPORT(U32, SetMenu),
    IMPORT(U32, DrawMenuBar), IMPORT(U32, GetSystemMenu), IMPORT(U32, EnumDisplaySettingsA),
    IMPORT(U32, ChangeDisplaySettingsA), IMPORT(U32, EnumWindows), IMPORT(U32, EnumThreadWindows),
    IMPORT(U32, ExitWindowsEx), IMPORT(U32, GetProcessWindowStation), IMPORT(U32, GetUserObjectInformationA),
    IMPORT(U32, MonitorFromWindow), IMPORT(U32, GetMonitorInfoA),
)
