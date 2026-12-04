/* Tests for the Windows layer, calling host functions the way guest code does: arguments on
 * the guest stack, a return address, then the function at its thunk. Window procedures are
 * host functions registered as thunks, so no guest code is needed. */
#include <stdio.h>
#include <setjmp.h>
#include <string.h>
#include <time.h>

#include "audio.h"
#include "com.h"
#include "display.h"
#include "override.h"
#include "win32.h"

const DispatchEntry g_dispatch_table[1] = { { 0, NULL } };
const uint32_t g_dispatch_count = 0;
const GuestImageBase g_guest_image_bases[] = { { 0, 0 } };

void register_all_imports(void);
int registry_load(const char *file);

static int g_failures, g_checks;
#define CHECK(cond) do { g_checks++; if (!(cond)) { g_failures++; printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } } while (0)

static Cpu *C;
static uint64_t g_frames_shown;
static uint8_t g_last_frame[640 * 480 * 4];
static int g_last_w, g_last_h;

void host_show_frame(const uint8_t *rgba, int w, int h, uint64_t frame) {
    (void)frame;
    g_frames_shown++;
    g_last_w = w;
    g_last_h = h;
    if ((size_t)w * h * 4 <= sizeof g_last_frame) memcpy(g_last_frame, rgba, (size_t)w * h * 4);
}
void host_poll_input(void) {}
static uint64_t g_audio_frames;
static float g_audio_peak;
int host_audio_room(void) { return 4410; }
void host_audio_write(const float *s, int frames) {
    g_audio_frames += (uint64_t)frames;
    for (int i = 0; i < 2 * frames; i++) if (s[i] > g_audio_peak) g_audio_peak = s[i];
}
int host_platform_init(int argc, char **argv) { (void)argc; (void)argv; return 0; }

static uint32_t call(const char *dll, const char *name, int n, ...) {
    HostFn fn = import_lookup(dll, name);
    if (!fn) { printf("FAIL: no import %s!%s\n", dll, name); g_failures++; return 0; }
    uint32_t args[16];
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < n; i++) args[i] = va_arg(ap, uint32_t);
    va_end(ap);
    uint32_t t = thunk_register(fn, name);
    uint32_t esp = C->esp;
    uint32_t r = guest_call(C, t, n, args);
    CHECK(C->esp == esp);
    return r;
}

static uint32_t method(uint32_t obj, int index, int n, ...) {
    uint32_t args[16];
    args[0] = obj;
    va_list ap;
    va_start(ap, n);
    for (int i = 0; i < n; i++) args[i + 1] = va_arg(ap, uint32_t);
    va_end(ap);
    uint32_t fn = R32(R32(obj) + 4u * (uint32_t)index);
    return guest_call(C, fn, n + 1, args);
}

static uint32_t str(const char *s) { return guest_strdup(s); }
static uint32_t buf(uint32_t n) { return heap_alloc(n, 1); }

/* ------------------------------------------------------------------ windows and messages */

static int g_creates, g_timers, g_custom, g_keys, g_paints, g_setfocus, g_killfocus, g_edit_changes;
static uint32_t g_last_key;

static void test_proc(Cpu *c) {
    uint32_t msg = ARG(1), wp = ARG(2);
    uint32_t r = 0;
    if (msg == 0x0001) g_creates++;
    else if (msg == 0x0081) r = 1;          /* WM_NCCREATE */
    else if (msg == 0x0113) g_timers++;
    else if (msg == 0x0400) { g_custom++; r = wp * 2; }
    else if (msg == 0x0100) { g_keys++; g_last_key = wp; }
    else if (msg == 0x000f) g_paints++;
    else if (msg == 0x0007) g_setfocus++;
    else if (msg == 0x0008) g_killfocus++;
    else if (msg == 0x0111 && (wp >> 16) == 0x0300) g_edit_changes++;   /* WM_COMMAND EN_CHANGE */
    RET(4, r);
}

/* Hiding or destroying the focus window gives the focus to its parent. */
static void test_focus(void) {
    uint32_t top = call("user32.dll", "CreateWindowExA", 12, 0, str("TestClass"), str("Top"), 0x10000000u,
                        0, 0, 100, 100, 0, 0, 0x400000, 0);
    uint32_t child = call("user32.dll", "CreateWindowExA", 12, 0, str("TestClass"), str(""), 0x50000000u,
                          0, 0, 50, 20, top, 0, 0x400000, 0);
    CHECK(top && child);
    call("user32.dll", "SetFocus", 1, child);
    CHECK(call("user32.dll", "GetFocus", 0) == child);
    int set = g_setfocus, kill = g_killfocus;
    call("user32.dll", "ShowWindow", 2, child, 0);
    CHECK(call("user32.dll", "GetFocus", 0) == top);
    CHECK(g_killfocus == kill + 1 && g_setfocus == set + 1);
    call("user32.dll", "ShowWindow", 2, child, 5);
    call("user32.dll", "SetFocus", 1, child);
    call("user32.dll", "DestroyWindow", 1, child);
    CHECK(call("user32.dll", "GetFocus", 0) == top);
    call("user32.dll", "DestroyWindow", 1, top);
}

/* An EDIT control takes typed characters, tells its parent, and is drawn over the frame. */
static void test_edit(void) {
    uint32_t top = call("user32.dll", "CreateWindowExA", 12, 0, str("TestClass"), str("Top"), 0x10000000u,
                        0, 0, 640, 480, 0, 0, 0x400000, 0);
    uint32_t ed = call("user32.dll", "CreateWindowExA", 12, 0, str("Edit"), str(""), 0x50000000u,
                       20, 30, 200, 20, top, 7, 0x400000, 0);
    CHECK(ed != 0);
    call("user32.dll", "SetFocus", 1, ed);
    int changes = g_edit_changes;
    call("user32.dll", "SendMessageA", 4, ed, 0x0102, 'H', 0);   /* WM_CHAR */
    call("user32.dll", "SendMessageA", 4, ed, 0x0102, 'i', 0);
    call("user32.dll", "SendMessageA", 4, ed, 0x0102, 'x', 0);
    call("user32.dll", "SendMessageA", 4, ed, 0x0102, 8, 0);     /* backspace */
    uint32_t text = buf(64);
    CHECK(call("user32.dll", "GetWindowTextA", 3, ed, text, 64) == 2 && strcmp(GSTR(text), "Hi") == 0);
    CHECK(g_edit_changes == changes + 4);
    call("user32.dll", "SendMessageA", 4, ed, 0x00c5, 2, 0);     /* EM_LIMITTEXT 2 */
    call("user32.dll", "SendMessageA", 4, ed, 0x0102, 'z', 0);
    CHECK(call("user32.dll", "SendMessageA", 4, ed, 0x000e, 0, 0) == 2);   /* WM_GETTEXTLENGTH */
    Surface small = { buf(320 * 240), 320, 240, 320, 8, { 0 } };
    display_present(&small);
    int white = 0;
    for (int y = 30; y < 50; y++)
        for (int x = 20; x < 60; x++)
            if (g_last_w == 320 && g_last_frame[((size_t)y * g_last_w + x) * 4] == 255 &&
                g_last_frame[((size_t)y * g_last_w + x) * 4 + 1] == 255) white++;
    CHECK(white > 10);
    call("user32.dll", "ShowWindow", 2, ed, 0);
    CHECK(call("user32.dll", "GetFocus", 0) == top);
    call("user32.dll", "DestroyWindow", 1, top);
}

static void test_windows(void) {
    uint32_t wc = buf(40);
    W32(wc + 4, thunk_register(test_proc, "test_proc"));
    W32(wc + 36, str("TestClass"));
    CHECK(call("user32.dll", "RegisterClassA", 1, wc) != 0);
    uint32_t hwnd = call("user32.dll", "CreateWindowExA", 12, 0, str("TestClass"), str("Test"), 0x10000000u,
                         0, 0, 320, 200, 0, 0, 0x400000, 0);
    CHECK(hwnd != 0);
    CHECK(g_creates == 1);
    CHECK(call("user32.dll", "SendMessageA", 4, hwnd, 0x400, 21, 0) == 42);

    uint32_t msg = buf(28);
    call("user32.dll", "PostMessageA", 4, hwnd, 0x400, 1, 0);
    CHECK(call("user32.dll", "PeekMessageA", 5, msg, 0, 0, 0, 1) == 1);
    CHECK(R32(msg + 4) == 0x400);
    call("user32.dll", "DispatchMessageA", 1, msg);
    CHECK(g_custom == 2);

    input_key(0x41, 1);
    int got_key = 0;
    for (int i = 0; i < 4; i++)
        while (call("user32.dll", "PeekMessageA", 5, msg, 0, 0, 0, 1)) {
            call("user32.dll", "DispatchMessageA", 1, msg);
            if (g_keys) got_key = 1;
        }
    CHECK(got_key && g_last_key == 0x41);
    CHECK(call("user32.dll", "GetAsyncKeyState", 1, 0x41) & 0x8000);
    input_key(0x41, 0);

    call("user32.dll", "SetTimer", 4, hwnd, 7, 1, 0);
    for (int i = 0; i < 200 && !g_timers; i++) {
        call("kernel32.dll", "Sleep", 1, 2);
        while (call("user32.dll", "PeekMessageA", 5, msg, 0, 0, 0, 1)) call("user32.dll", "DispatchMessageA", 1, msg);
    }
    CHECK(g_timers > 0);
    call("user32.dll", "KillTimer", 2, hwnd, 7);

    uint32_t rect = buf(16);
    call("user32.dll", "GetClientRect", 2, hwnd, rect);
    CHECK(R32(rect + 8) == 320 && R32(rect + 12) == 200);
    call("user32.dll", "SetWindowLongA", 3, hwnd, (uint32_t)-21, 0x1234);
    CHECK(call("user32.dll", "GetWindowLongA", 2, hwnd, (uint32_t)-21) == 0x1234);
    CHECK(call("user32.dll", "FindWindowA", 2, str("TestClass"), 0) == hwnd);

    call("user32.dll", "PostQuitMessage", 1, 3);
    CHECK(call("user32.dll", "GetMessageA", 4, msg, 0, 0, 0) == 0);
    CHECK(R32(msg + 8) == 3);

    uint32_t out = buf(64);
    uint32_t fmt = str("%d-%s-%04x");
    uint32_t sargs[3] = { 42, str("ok"), 0xbeef };
    PUSH32(C, sargs[2]); PUSH32(C, sargs[1]); PUSH32(C, sargs[0]); PUSH32(C, fmt); PUSH32(C, out);
    PUSH32(C, 0xfffffff0u);
    HostFn wsp = import_lookup("user32.dll", "wsprintfA");
    wsp(C);
    C->esp += 20;
    CHECK(strcmp((const char *)HP(out), "42-ok-beef") == 0);
}

/* ------------------------------------------------------------------ GDI */

static uint32_t pixel32(uint32_t bits, int pitch, int x, int y) { return R32(bits + (uint32_t)(y * pitch + 4 * x)); }

static void test_gdi(void) {
    uint32_t dc = call("gdi32.dll", "CreateCompatibleDC", 1, 0);
    CHECK(dc != 0);
    uint32_t bmi = buf(44), bitsp = buf(4);
    W32(bmi, 40); W32(bmi + 4, 64); W32(bmi + 8, (uint32_t)-16); W16(bmi + 12, 1); W16(bmi + 14, 32);
    uint32_t bmp = call("gdi32.dll", "CreateDIBSection", 6, dc, bmi, 0, bitsp, 0, 0);
    CHECK(bmp != 0);
    uint32_t bits = R32(bitsp);
    call("gdi32.dll", "SelectObject", 2, dc, bmp);

    uint32_t rect = buf(16);
    W32(rect, 0); W32(rect + 4, 0); W32(rect + 8, 64); W32(rect + 12, 16);
    uint32_t red = call("gdi32.dll", "CreateSolidBrush", 1, 0x000000ff);
    call("user32.dll", "FillRect", 3, dc, rect, red);
    CHECK(pixel32(bits, 256, 10, 10) == 0x00ff0000u);

    call("gdi32.dll", "SetBkMode", 2, dc, 1);
    call("gdi32.dll", "SetTextColor", 2, dc, 0x00ffffff);
    call("gdi32.dll", "TextOutA", 5, dc, 2, 2, str("Hi"), 2);
    int white = 0;
    for (int y = 0; y < 16; y++)
        for (int x = 0; x < 20; x++) white += pixel32(bits, 256, x, y) == 0x00ffffffu;
    CHECK(white > 10);

    uint32_t size = buf(8);
    call("gdi32.dll", "GetTextExtentPoint32A", 4, dc, str("abcd"), 4, size);
    CHECK(R32(size) > 0 && R32(size + 4) > 0);

    uint32_t dc2 = call("gdi32.dll", "CreateCompatibleDC", 1, 0);
    uint32_t bitsp2 = buf(4);
    uint32_t bmp2 = call("gdi32.dll", "CreateDIBSection", 6, dc2, bmi, 0, bitsp2, 0, 0);
    call("gdi32.dll", "SelectObject", 2, dc2, bmp2);
    call("gdi32.dll", "BitBlt", 9, dc2, 0, 0, 64, 16, dc, 0, 0, 0x00cc0020);
    CHECK(memcmp(HP(R32(bitsp2)), HP(bits), 64 * 16 * 4) == 0);

    /* An 8-bit DIB with a palette draws through the palette. */
    uint32_t bmi8 = buf(40 + 1024), bitsp8 = buf(4);
    W32(bmi8, 40); W32(bmi8 + 4, 8); W32(bmi8 + 8, (uint32_t)-8); W16(bmi8 + 12, 1); W16(bmi8 + 14, 8);
    W32(bmi8 + 40 + 4 * 3, 0x0000ff00);   /* index 3 = green (RGBQUAD b, g, r) */
    call("gdi32.dll", "CreateDIBSection", 6, dc, bmi8, 0, bitsp8, 0, 0);
    memset(HP(R32(bitsp8)), 3, 64);
    call("gdi32.dll", "StretchDIBits", 13, dc, 0, 0, 8, 8, 0, 0, 8, 8, R32(bitsp8), bmi8, 0, 0x00cc0020);
    CHECK(pixel32(bits, 256, 4, 4) == 0x0000ff00u);
}

/* ------------------------------------------------------------------ registry */

static void test_registry(void) {
    FILE *f = fopen("animus_test_registry.txt", "w");
    fprintf(f, "HKLM\\Software\\Test\\Game\\InstallPath=sz:C:\\Game\n");
    fprintf(f, "HKLM\\Software\\Test\\Game\\Version=dword:0x105\n");
    fclose(f);
    CHECK(registry_load("animus_test_registry.txt") == 0);
    remove("animus_test_registry.txt");
    uint32_t key = buf(4);
    CHECK(call("advapi32.dll", "RegOpenKeyExA", 5, 0x80000002u, str("Software\\Test\\Game"), 0, 0x20019, key) == 0);
    uint32_t type = buf(4), data = buf(64), len = buf(4);
    W32(len, 64);
    CHECK(call("advapi32.dll", "RegQueryValueExA", 6, R32(key), str("InstallPath"), 0, type, data, len) == 0);
    CHECK(R32(type) == 1 && strcmp((const char *)HP(data), "C:\\Game") == 0);
    W32(len, 4);
    CHECK(call("advapi32.dll", "RegQueryValueExA", 6, R32(key), str("Version"), 0, type, data, len) == 0);
    CHECK(R32(type) == 4 && R32(data) == 0x105);
    CHECK(call("advapi32.dll", "RegOpenKeyExA", 5, 0x80000002u, str("Software\\Missing"), 0, 0x20019, key) == 2);
    CHECK(call("advapi32.dll", "RegCreateKeyExA", 9, 0x80000001u, str("Software\\New"), 0, 0, 0, 0, 0, key, 0) == 0);
    W32(data, 77);
    CHECK(call("advapi32.dll", "RegSetValueExA", 6, R32(key), str("V"), 0, 4, data, 4) == 0);
    W32(data, 0);
    W32(len, 4);
    CHECK(call("advapi32.dll", "RegQueryValueExA", 6, R32(key), str("V"), 0, type, data, len) == 0 && R32(data) == 77);
}

/* ------------------------------------------------------------------ DirectDraw */

static void test_ddraw(void) {
    uint32_t pdd = buf(4);
    CHECK(call("ddraw.dll", "DirectDrawCreate", 3, 0, pdd, 0) == 0);
    uint32_t dd = R32(pdd);
    CHECK(method(dd, 20, 2, 0x10010, 0x11) == 0);                 /* SetCooperativeLevel */
    CHECK(method(dd, 21, 3, 640, 480, 8) == 0);                   /* SetDisplayMode (v1) */

    uint32_t desc = buf(124);
    W32(desc, 108);
    W32(desc + 4, 0x1 | 0x20);                                    /* CAPS | BACKBUFFERCOUNT */
    W32(desc + 20, 1);
    W32(desc + 104, 0x200 | 0x8 | 0x10);                          /* PRIMARY | COMPLEX | FLIP */
    uint32_t pprim = buf(4);
    CHECK(method(dd, 6, 3, desc, pprim, 0) == 0);                 /* CreateSurface */
    uint32_t prim = R32(pprim);
    uint32_t caps = buf(16), pback = buf(4);
    W32(caps, 0x4);                                               /* BACKBUFFER */
    CHECK(method(prim, 12, 2, caps, pback) == 0);                 /* GetAttachedSurface */
    uint32_t back = R32(pback);

    uint32_t entries = buf(1024);
    W32(entries + 4 * 5, 0x000000ff);                             /* index 5 = red (r, g, b, flags) */
    W32(entries + 4 * 9, 0x0000ff00);                             /* index 9 = green */
    uint32_t ppal = buf(4);
    CHECK(method(dd, 5, 4, 0x44, entries, ppal, 0) == 0);          /* CreatePalette(8BIT|ALLOW256) */
    CHECK(method(prim, 31, 1, R32(ppal)) == 0);                   /* SetPalette */

    uint32_t ldesc = buf(124);
    W32(ldesc, 108);
    CHECK(method(back, 25, 4, 0, ldesc, 1, 0) == 0);              /* Lock */
    uint32_t pixels = R32(ldesc + 36);
    int32_t pitch = (int32_t)R32(ldesc + 16);
    CHECK(pixels != 0 && pitch >= 640);
    for (int y = 0; y < 480; y++) memset(HP(pixels + (uint32_t)(y * pitch)), 5, 640);
    CHECK(method(back, 32, 1, 0) == 0);                           /* Unlock */
    uint64_t before = g_frames_shown;
    CHECK(method(prim, 11, 2, 0, 1) == 0);                        /* Flip */
    CHECK(g_frames_shown == before + 1);
    CHECK(g_last_w == 640 && g_last_h == 480);
    CHECK(g_last_frame[0] == 255 && g_last_frame[1] == 0 && g_last_frame[2] == 0);

    /* Colour fill and a colour-keyed BltFast from an offscreen surface. */
    uint32_t odesc = buf(124);
    W32(odesc, 108);
    W32(odesc + 4, 0x1 | 0x2 | 0x4);
    W32(odesc + 8, 8);
    W32(odesc + 12, 8);
    W32(odesc + 104, 0x40);                                       /* OFFSCREENPLAIN */
    uint32_t poff = buf(4);
    CHECK(method(dd, 6, 3, odesc, poff, 0) == 0);
    uint32_t off = R32(poff);
    uint32_t fx = buf(100);
    W32(fx, 100);
    W32(fx + 80, 9);
    CHECK(method(off, 5, 5, 0, 0, 0, 0x400 | 0x1000000, fx) == 0); /* Blt COLORFILL */
    uint32_t key = buf(8);
    W32(key, 0); W32(key + 4, 0);
    method(off, 29, 2, 0x8, key);                                 /* SetColorKey SRCBLT = 0 */
    CHECK(method(back, 7, 5, 100, 100, off, 0, 1) == 0);          /* BltFast with SRCCOLORKEY */
    W32(ldesc, 108);
    method(back, 25, 4, 0, ldesc, 1, 0);
    CHECK(R8(R32(ldesc + 36) + (uint32_t)(100 * (int32_t)R32(ldesc + 16) + 100)) == 9);
    method(back, 32, 1, 0);

    /* GDI text onto a DirectDraw surface. */
    uint32_t pdc = buf(4);
    CHECK(method(back, 17, 1, pdc) == 0);                         /* GetDC */
    call("gdi32.dll", "SetBkMode", 2, R32(pdc), 1);
    call("gdi32.dll", "SetTextColor", 2, R32(pdc), 0x0000ff00);   /* nearest palette entry: 9 */
    call("gdi32.dll", "TextOutA", 5, R32(pdc), 10, 10, str("Menu"), 4);
    CHECK(method(back, 26, 1, R32(pdc)) == 0);                    /* ReleaseDC */

    /* Text on an 8-bpp surface with no palette of its own maps through the primary's
     * palette as it is now, not as it was when the surface was created. */
    uint32_t blue = buf(4);
    W32(blue, 0x00ff0000);                                        /* r, g, b, flags: blue */
    CHECK(method(R32(ppal), 6, 4, 0, 77, 1, blue) == 0);          /* SetEntries index 77 */
    uint32_t odc = buf(4);
    CHECK(method(off, 17, 1, odc) == 0);                          /* GetDC */
    call("gdi32.dll", "SetBkMode", 2, R32(odc), 1);
    call("gdi32.dll", "SetTextColor", 2, R32(odc), 0x00ff0000);   /* COLORREF blue */
    call("gdi32.dll", "TextOutA", 5, R32(odc), 0, 0, str("M"), 1);
    CHECK(method(off, 26, 1, R32(odc)) == 0);
    W32(ldesc, 108);
    CHECK(method(off, 25, 4, 0, ldesc, 1, 0) == 0);
    int found77 = 0;
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++)
            if (R8(R32(ldesc + 36) + (uint32_t)(y * (int32_t)R32(ldesc + 16) + x)) == 77) found77 = 1;
    CHECK(found77);
    method(off, 32, 1, 0);
    CHECK(method(off, 15, 1, buf(4)) == 0x88760230u);             /* GetClipper: DDERR_NOCLIPPERATTACHED */
    W32(ldesc, 108);
    method(back, 25, 4, 0, ldesc, 1, 0);
    int green = 0;
    for (int y = 10; y < 30; y++)
        for (int x = 10; x < 60; x++) green += R8(R32(ldesc + 36) + (uint32_t)(y * (int32_t)R32(ldesc + 16) + x)) == 9;
    CHECK(green > 10);
    method(back, 32, 1, 0);

    /* QueryInterface for IDirectDraw2 gives the five-argument SetDisplayMode. */
    uint32_t iid = buf(16), pdd2 = buf(4);
    guid_parse("B3A6F3E0-2B43-11CF-A2DE-00AA00B93356", HP(iid));
    CHECK(method(dd, 0, 2, iid, pdd2) == 0);
    CHECK(method(R32(pdd2), 21, 5, 800, 600, 16, 0, 0) == 0);
    CHECK(g_screen.w == 800 && g_screen.bpp == 16);
}

/* ------------------------------------------------------------------ DirectSound and DirectInput */

static void test_dsound(void) {
    uint32_t pds = buf(4);
    CHECK(call("dsound.dll", "DirectSoundCreate", 3, 0, pds, 0) == 0);
    uint32_t ds = R32(pds);
    CHECK(method(ds, 6, 2, 0x10010, 2) == 0);                     /* SetCooperativeLevel */
    uint32_t wfx = buf(18);
    W16(wfx, 1); W16(wfx + 2, 1); W32(wfx + 4, 22050); W32(wfx + 8, 44100); W16(wfx + 12, 2); W16(wfx + 14, 16);
    uint32_t desc = buf(36);
    W32(desc, 36); W32(desc + 4, 0x100); W32(desc + 8, 22050 * 2); W32(desc + 16, wfx);
    uint32_t pbuf = buf(4);
    CHECK(method(ds, 3, 3, desc, pbuf, 0) == 0);                  /* CreateSoundBuffer */
    uint32_t b = R32(pbuf);
    uint32_t p1 = buf(4), n1 = buf(4), p2 = buf(4), n2 = buf(4);
    CHECK(method(b, 11, 7, 0, 22050 * 2, p1, n1, p2, n2, 0) == 0); /* Lock */
    CHECK(R32(n1) == 22050 * 2);
    for (uint32_t i = 0; i < 22050; i++) W16(R32(p1) + 2 * i, (uint16_t)(int16_t)((i / 25) % 2 ? 16000 : -16000));
    CHECK(method(b, 19, 4, R32(p1), R32(n1), 0, 0) == 0);           /* Unlock */
    uint32_t ev = call("kernel32.dll", "CreateEventA", 4, 0, 0, 0, 0);
    uint32_t iid = buf(16), pn = buf(4);
    guid_parse("B0210783-89CD-11D0-AF08-00A0C925CD16", HP(iid));
    CHECK(method(b, 0, 2, iid, pn) == 0);                         /* QueryInterface(IDirectSoundNotify) */
    uint32_t notes = buf(8);
    W32(notes, 2205 * 2); W32(notes + 4, ev);
    CHECK(method(R32(pn), 3, 2, 1, notes) == 0);                  /* SetNotificationPositions */
    CHECK(method(b, 12, 3, 0, 0, 1) == 0);                        /* Play looping */
    CHECK(call("kernel32.dll", "WaitForSingleObject", 2, ev, 2000) == 0);
    uint32_t play = buf(4), write = buf(4);
    method(b, 4, 2, play, write);                                 /* GetCurrentPosition */
    CHECK(R32(play) > 0);
    CHECK(g_audio_frames > 0 && g_audio_peak > 0.3f);
    CHECK(method(b, 18, 0) == 0);                                 /* Stop */
}

static uint32_t g_enum_types[4];
static int g_enum_count;
static void enum_cb(Cpu *c) {
    if (g_enum_count < 4) g_enum_types[g_enum_count++] = R32(ARG(0) + 36) & 0xff;   /* dwDevType */
    RET(2, 1);                                                                     /* DIENUM_CONTINUE */
}

static void test_dinput(void) {
    uint32_t pdi = buf(4);
    CHECK(call("dinput.dll", "DirectInputCreateA", 4, 0x400000, 0x700, pdi, 0) == 0);
    uint32_t di = R32(pdi);
    uint32_t guid = buf(16), pdev = buf(4);
    guid_parse("6F1D2B61-D5A0-11CF-BFC7-444553540000", HP(guid));
    g_enum_count = 0;
    CHECK(method(di, 4, 4, 0, thunk_register(enum_cb, "enum_cb"), 0, 0) == 0);   /* EnumDevices: all */
    CHECK(g_enum_count == 2 && g_enum_types[0] == 0x12 && g_enum_types[1] == 0x13);   /* mouse, then keyboard */
    CHECK(method(di, 3, 3, guid, pdev, 0) == 0);                  /* CreateDevice(keyboard) */
    uint32_t kb = R32(pdev);
    uint32_t fmt = buf(24);
    W32(fmt, 24); W32(fmt + 12, 256);
    CHECK(method(kb, 11, 1, fmt) == 0);                           /* SetDataFormat */
    uint32_t prop = buf(20);
    W32(prop, 20); W32(prop + 4, 16); W32(prop + 16, 32);
    CHECK(method(kb, 6, 2, 1, prop) == 0);                        /* SetProperty(BUFFERSIZE) */
    CHECK(method(kb, 7, 0) == 0);                                 /* Acquire */
    uint32_t state = buf(256);
    input_key(0x26, 1);                                           /* up arrow */
    CHECK(method(kb, 9, 2, 256, state) == 0);                     /* GetDeviceState */
    CHECK(R8(state + 0xc8) == 0x80);
    uint32_t data = buf(16 * 8), count = buf(4);
    W32(count, 8);
    CHECK(method(kb, 10, 4, 16, data, count, 0) == 0);            /* GetDeviceData */
    CHECK(R32(count) >= 1 && R32(data) == 0xc8 && R32(data + 4) == 0x80);
    input_key(0x26, 0);

    guid_parse("6F1D2B60-D5A0-11CF-BFC7-444553540000", HP(guid));
    CHECK(method(di, 3, 3, guid, pdev, 0) == 0);                  /* mouse */
    uint32_t mouse = R32(pdev);
    W32(fmt + 12, 16);
    method(mouse, 11, 1, fmt);
    method(mouse, 7, 0);
    input_mouse_move(g_input.mouse_x + 10, g_input.mouse_y - 4);
    input_mouse_button(0, 1);
    uint32_t ms = buf(16);
    CHECK(method(mouse, 9, 2, 16, ms) == 0);
    CHECK((int32_t)R32(ms) == 10 && (int32_t)R32(ms + 4) == -4 && R8(ms + 12) == 0x80);
    input_mouse_button(0, 0);
}

/* ------------------------------------------------------------------ Direct3D 8 */

static uint32_t f32(float f) { uint32_t u; memcpy(&u, &f, 4); return u; }

static int frame_pixel(int x, int y, int ch) { return g_last_frame[(y * g_last_w + x) * 4 + ch]; }

static void test_d3d8(void) {
    uint32_t d3d = call("d3d8.dll", "Direct3DCreate8", 1, 220);
    CHECK(d3d != 0);
    uint32_t caps = buf(256);
    CHECK(method(d3d, 13, 3, 0, 1, caps) == 0);                   /* GetDeviceCaps */
    uint32_t pp = buf(52);
    W32(pp, 320); W32(pp + 4, 240); W32(pp + 8, 22); W32(pp + 12, 1); W32(pp + 20, 1);
    W32(pp + 28, 1); W32(pp + 32, 1); W32(pp + 36, 80);           /* windowed, auto depth D16 */
    uint32_t pdev = buf(4);
    CHECK(method(d3d, 15, 6, 0, 1, 0x10010, 0x40, pp, pdev) == 0); /* CreateDevice */
    uint32_t dev = R32(pdev);

    /* Clear to blue, draw a red pre-transformed triangle, present. */
    CHECK(method(dev, 36, 6, 0, 0, 3, 0xff0000ffu, f32(1.0f), 0) == 0);
    CHECK(method(dev, 34, 0) == 0);                               /* BeginScene */
    CHECK(method(dev, 76, 1, 0x4 | 0x40) == 0);                   /* SetVertexShader(XYZRHW | DIFFUSE) */
    method(dev, 50, 2, 137, 0);                                   /* LIGHTING off */
    uint32_t tri = buf(3 * 20);
    float v[3][4] = { {40, 200, 0.5f, 1}, {160, 20, 0.5f, 1}, {280, 200, 0.5f, 1} };
    for (int i = 0; i < 3; i++) {
        for (int k = 0; k < 4; k++) W32(tri + 20 * (uint32_t)i + 4 * (uint32_t)k, f32(v[i][k]));
        W32(tri + 20 * (uint32_t)i + 16, 0xffff0000u);
    }
    CHECK(method(dev, 72, 4, 4, 1, tri, 20) == 0);                /* DrawPrimitiveUP(TRIANGLELIST) */
    CHECK(method(dev, 35, 0) == 0);                               /* EndScene */
    uint64_t before = g_frames_shown;
    CHECK(method(dev, 15, 4, 0, 0, 0, 0) == 0);                   /* Present */
    CHECK(g_frames_shown == before + 1 && g_last_w == 320 && g_last_h == 240);
    CHECK(frame_pixel(160, 150, 0) == 255 && frame_pixel(160, 150, 2) == 0);   /* red inside */
    CHECK(frame_pixel(10, 10, 2) == 255 && frame_pixel(10, 10, 0) == 0);       /* blue outside */

    /* Stencil: the triangle marks stencil 1 (REPLACE), then a full-screen green draw with
     * STENCILFUNC EQUAL 1 only lands inside it. */
    CHECK(method(dev, 36, 6, 0, 0, 1 | 2 | 4, 0xff0000ffu, f32(1.0f), 0) == 0);   /* clear colour, z, stencil 0 */
    method(dev, 50, 2, 52, 1);                                    /* STENCILENABLE */
    method(dev, 50, 2, 56, 8);                                    /* STENCILFUNC always */
    method(dev, 50, 2, 55, 3);                                    /* STENCILPASS replace */
    method(dev, 50, 2, 57, 1);                                    /* STENCILREF 1 */
    method(dev, 50, 2, 168, 0);                                   /* COLORWRITEENABLE off: stencil only */
    CHECK(method(dev, 72, 4, 4, 1, tri, 20) == 0);
    method(dev, 50, 2, 168, 0xf);
    method(dev, 50, 2, 56, 3);                                    /* STENCILFUNC equal */
    method(dev, 50, 2, 55, 1);                                    /* STENCILPASS keep */
    method(dev, 50, 2, 7, 0);                                     /* ZENABLE off */
    uint32_t full = buf(6 * 20);
    float fq[6][2] = { {0, 0}, {320, 0}, {0, 240}, {320, 0}, {320, 240}, {0, 240} };
    for (int i = 0; i < 6; i++) {
        W32(full + 20 * (uint32_t)i, f32(fq[i][0])); W32(full + 20 * (uint32_t)i + 4, f32(fq[i][1]));
        W32(full + 20 * (uint32_t)i + 8, f32(0.5f)); W32(full + 20 * (uint32_t)i + 12, f32(1.0f));
        W32(full + 20 * (uint32_t)i + 16, 0xff00ff00u);
    }
    method(dev, 50, 2, 22, 1);                                    /* CULL none */
    CHECK(method(dev, 72, 4, 4, 2, full, 20) == 0);
    method(dev, 15, 4, 0, 0, 0, 0);
    CHECK(frame_pixel(160, 150, 1) == 255 && frame_pixel(160, 150, 0) == 0);   /* green where stencil is 1 */
    CHECK(frame_pixel(10, 10, 2) == 255 && frame_pixel(10, 10, 1) == 0);       /* still blue elsewhere */
    method(dev, 50, 2, 52, 0);                                    /* STENCILENABLE off */
    method(dev, 50, 2, 7, 1);                                     /* ZENABLE on */
    method(dev, 50, 2, 22, 3);                                    /* CULL ccw */

    /* Transformed geometry: an XYZ triangle through identity world/view and an orthographic
     * projection, coloured by a texture. */
    uint32_t ptex = buf(4);
    CHECK(method(dev, 20, 7, 2, 2, 1, 0, 21, 1, ptex) == 0);       /* CreateTexture 2x2 A8R8G8B8 */
    uint32_t lr = buf(8);
    CHECK(method(R32(ptex), 16, 4, 0, lr, 0, 0) == 0);             /* LockRect */
    for (int y = 0; y < 2; y++)
        for (int x = 0; x < 2; x++) W32(R32(lr + 4) + (uint32_t)(y * (int)R32(lr) + 4 * x), 0xff00ff00u);
    method(R32(ptex), 17, 1, 0);                                   /* UnlockRect */
    CHECK(method(dev, 61, 2, 0, R32(ptex)) == 0);                  /* SetTexture */
    method(dev, 63, 3, 0, 1, 2);                                   /* COLOROP SELECTARG1 */
    CHECK(method(dev, 36, 6, 0, 0, 3, 0xff000000u, f32(1.0f), 0) == 0);
    method(dev, 76, 1, 0x2 | 0x100);                               /* XYZ | TEX1 */
    method(dev, 50, 2, 22, 1);                                     /* CULL none */
    uint32_t q = buf(3 * 20);
    float p[3][5] = { {-0.5f, -0.5f, 0.5f, 0, 1}, {0, 0.5f, 0.5f, 0.5f, 0}, {0.5f, -0.5f, 0.5f, 1, 1} };
    for (int i = 0; i < 3; i++) for (int k = 0; k < 5; k++) W32(q + 20 * (uint32_t)i + 4 * (uint32_t)k, f32(p[i][k]));
    CHECK(method(dev, 72, 4, 4, 1, q, 20) == 0);
    method(dev, 15, 4, 0, 0, 0, 0);
    CHECK(frame_pixel(160, 130, 1) == 255 && frame_pixel(160, 130, 0) == 0);   /* green texture in the middle */
    CHECK(frame_pixel(5, 5, 1) == 0);

    /* A vertex shader: oPos = v0, oD0 = c0 (yellow). */
    uint32_t decl = buf(16);
    W32(decl, 0x20000000u);                                        /* STREAM(0) */
    W32(decl + 4, 0x40020000u);                                    /* REG(0, FLOAT3) */
    W32(decl + 8, 0xffffffffu);
    uint32_t code = buf(32);
    W32(code, 0xfffe0101u);
    W32(code + 4, 0x00000001u); W32(code + 8, 0xc00f0000u); W32(code + 12, 0x90e40000u);   /* mov oPos, v0 */
    W32(code + 16, 0x00000001u); W32(code + 20, 0xd00f0000u); W32(code + 24, 0xa0e40000u); /* mov oD0, c0 */
    W32(code + 28, 0x0000ffffu);
    uint32_t pvs = buf(4);
    CHECK(method(dev, 75, 4, decl, code, pvs, 0) == 0);           /* CreateVertexShader */
    CHECK(R32(pvs) & 1);
    method(dev, 76, 1, R32(pvs));
    uint32_t col = buf(16);
    W32(col, f32(1)); W32(col + 4, f32(1)); W32(col + 8, f32(0)); W32(col + 12, f32(1));
    method(dev, 79, 3, 0, col, 1);                                 /* SetVertexShaderConstant */
    method(dev, 61, 2, 0, 0);                                      /* no texture */
    method(dev, 63, 3, 0, 1, 3);                                   /* COLOROP SELECTARG2 (current = diffuse) */
    uint32_t pvb = buf(4);
    CHECK(method(dev, 23, 5, 36, 0, 0, 1, pvb) == 0);              /* CreateVertexBuffer */
    uint32_t vbmem = buf(4);
    method(R32(pvb), 11, 4, 0, 36, vbmem, 0);                       /* Lock */
    for (int i = 0; i < 3; i++) for (int k = 0; k < 3; k++) W32(R32(vbmem) + 12 * (uint32_t)i + 4 * (uint32_t)k, f32(p[i][k]));
    method(R32(pvb), 12, 0);
    CHECK(method(dev, 83, 3, 0, R32(pvb), 12) == 0);               /* SetStreamSource */
    method(dev, 36, 6, 0, 0, 3, 0xff000000u, f32(1.0f), 0);
    CHECK(method(dev, 70, 3, 4, 0, 1) == 0);                       /* DrawPrimitive */
    method(dev, 15, 4, 0, 0, 0, 0);
    CHECK(frame_pixel(160, 130, 0) == 255 && frame_pixel(160, 130, 1) == 255 && frame_pixel(160, 130, 2) == 0);
}

/* Guest paths resolve under the game or save folder, whatever ".." they contain. */
static void test_paths(void) {
    char host[1024], game[1024], save[1024];
    snprintf(game, sizeof game, "%s", g_game_root);
    snprintf(save, sizeof save, "%s", g_save_root);
    snprintf(g_game_root, sizeof g_game_root, "gameroot");
    snprintf(g_save_root, sizeof g_save_root, "saveroot");
    path_map("C:\\Game\\..\\..\\..\\secret.txt", host, sizeof host, 0);
    CHECK(strcmp(host, "gameroot/secret.txt") == 0);
    path_map("C:\\Game\\data\\..\\maps\\a.map", host, sizeof host, 0);
    CHECK(strcmp(host, "gameroot/maps/a.map") == 0);
    path_map("..\\..\\x\\y.txt", host, sizeof host, 1);
    CHECK(strcmp(host, "saveroot/x/y.txt") == 0);
    path_map("D:\\..\\..\\etc\\passwd", host, sizeof host, 0);
    CHECK(strcmp(host, "gameroot/etc/passwd") == 0);
    /* A relative path follows the current directory; the executable can sit in a subfolder. */
    snprintf(g_current_dir, sizeof g_current_dir, "C:\\Game\\bin");
    path_map("data\\a.txt", host, sizeof host, 0);
    CHECK(strcmp(host, "gameroot/bin/data/a.txt") == 0);
    g_current_dir[0] = 0;
    path_map("data\\a.txt", host, sizeof host, 0);
    CHECK(strcmp(host, "gameroot/data/a.txt") == 0);
    char saved_exe[260];
    snprintf(saved_exe, sizeof saved_exe, "%s", g_exe_guest_path);
    snprintf(g_exe_guest_path, sizeof g_exe_guest_path, "C:\\Game\\bin\\game.exe");
    uint32_t mod = buf(260);
    CHECK(call("kernel32.dll", "GetModuleFileNameA", 3, 0, mod, 260) > 0 && strcmp(GSTR(mod), "C:\\Game\\bin\\game.exe") == 0);
    snprintf(g_exe_guest_path, sizeof g_exe_guest_path, "%s", saved_exe);
    snprintf(g_game_root, sizeof g_game_root, "%s", game);
    snprintf(g_save_root, sizeof g_save_root, "%s", save);
}

extern char g_cd_label[64];
extern char g_cd_root[1024];

#ifdef _WIN32
#include <direct.h>
static void make_dir(const char *p) { _mkdir(p); }
#else
#include <sys/stat.h>
static void make_dir(const char *p) { mkdir(p, 0777); }
#endif

/* The disc drive reads from its own folder, is a CD-ROM with the profile's label, and is
 * read-only. */
static void test_cd_drive(void) {
    make_dir("disc");
    make_dir("disc/Data");
    FILE *f = fopen("disc/Data/intro.txt", "wb");
    fwrite("on the disc", 1, 11, f);
    fclose(f);
    snprintf(g_cd_label, sizeof g_cd_label, "TESTDISC");
    snprintf(g_cd_root, sizeof g_cd_root, "disc");
    CHECK(call("kernel32.dll", "GetDriveTypeA", 1, str("D:\\")) == 5);
    uint32_t label = buf(64);
    CHECK(call("kernel32.dll", "GetVolumeInformationA", 8, str("D:\\"), label, 64, 0, 0, 0, 0, 0) == 1);
    CHECK(strcmp(GSTR(label), "TESTDISC") == 0);
    uint32_t h = call("kernel32.dll", "CreateFileA", 7, str("d:\\DATA\\INTRO.TXT"), 0x80000000u, 1, 0, 3, 0x80, 0);
    CHECK(h != 0xffffffffu);
    uint32_t data = buf(16), got = buf(4);
    CHECK(call("kernel32.dll", "ReadFile", 5, h, data, 16, got, 0) == 1 && R32(got) == 11);
    CHECK(memcmp(HP(data), "on the disc", 11) == 0);
    call("kernel32.dll", "CloseHandle", 1, h);
    CHECK(call("kernel32.dll", "CreateFileA", 7, str("D:\\new.txt"), 0x40000000u, 0, 0, 2, 0x80, 0) == 0xffffffffu);
    g_cd_root[0] = 0;
    g_cd_label[0] = 0;

    /* The temporary folder exists, and a temporary file made in it can be opened. */
    uint32_t tmp = buf(260), tname = buf(260);
    CHECK(call("kernel32.dll", "GetTempPathA", 2, 260, tmp) > 0);
    uint32_t attr = call("kernel32.dll", "GetFileAttributesA", 1, tmp);
    CHECK(attr != 0xffffffffu && (attr & 0x10));
    CHECK(call("kernel32.dll", "GetTempFileNameA", 4, tmp, str("anm"), 0, tname) != 0);
    CHECK(call("kernel32.dll", "CreateFileA", 7, tname, 0x80000000u, 1, 0, 3, 0x80, 0) != 0xffffffffu);
}

/* A view stays readable after the guest closes the file handle the mapping was made from. */
static void test_mapping(void) {
    FILE *f = fopen("map.bin", "wb");
    fwrite("mapped bytes", 1, 12, f);
    fclose(f);
    uint32_t h = call("kernel32.dll", "CreateFileA", 7, str("C:\\Game\\map.bin"), 0x80000000u, 1, 0, 3, 0x80, 0);
    CHECK(h != 0xffffffffu);
    uint32_t m = call("kernel32.dll", "CreateFileMappingA", 6, h, 0, 2, 0, 0, 0);
    CHECK(m != 0);
    CHECK(call("kernel32.dll", "CloseHandle", 1, h) == 1);
    uint32_t v = call("kernel32.dll", "MapViewOfFile", 5, m, 4, 0, 0, 0);
    CHECK(v != 0 && memcmp(HP(v), "mapped bytes", 12) == 0);
}

/* Old file calls, MulDiv, and the offline network and DirectPlay answers. */
static void test_legacy(void) {
    CHECK(call("kernel32.dll", "MulDiv", 3, 7, 3, 2) == 11);                  /* 10.5 rounds up */
    CHECK(call("kernel32.dll", "MulDiv", 3, (uint32_t)-7, 3, 2) == (uint32_t)-11);
    CHECK(call("kernel32.dll", "MulDiv", 3, 1, 1, 0) == 0xffffffffu);
    CHECK(call("kernel32.dll", "MulDiv", 3, 0x40000000u, 8, 2) == 0xffffffffu);   /* overflow */
    FILE *f = fopen("old.bin", "wb");
    fwrite("0123456789", 1, 10, f);
    fclose(f);
    uint32_t h = call("kernel32.dll", "_lopen", 2, str("C:\\Game\\old.bin"), 0);
    CHECK(h != 0xffffffffu);
    CHECK(call("kernel32.dll", "_llseek", 3, h, 4, 0) == 4);
    uint32_t rb = str("xxxxxxxx");
    CHECK(call("kernel32.dll", "_lread", 3, h, rb, 3) == 3 && memcmp(HP(rb), "456", 3) == 0);
    CHECK(call("kernel32.dll", "_llseek", 3, h, 0, 2) == 10);
    CHECK(call("kernel32.dll", "_lclose", 1, h) == 0);
    uint32_t of = str("..........................................................................................................................................");
    CHECK(call("kernel32.dll", "OpenFile", 3, str("C:\\Game\\old.bin"), of, 0x4000) == 1);
    CHECK(R8(of) == 136 && R16(of + 2) == 0);
    CHECK(call("kernel32.dll", "OpenFile", 3, str("C:\\Game\\none.bin"), of, 0x4000) == 0xffffffffu);
    CHECK(R16(of + 2) == 2);
    uint32_t pp = str("....");
    uint32_t sp = buf(16);
    W32(sp, 0x12345678u);
    CHECK(call("dplayx.dll", "DirectPlayCreate", 3, sp, pp, 0) == 0x8877010Eu && R32(pp) == 0);
    CHECK(call("dplayx.dll", "DirectPlayCreate", 3, 0, pp, 0) == 0 && R32(pp) != 0);
    uint32_t dp = R32(pp), dp4 = buf(4), iid = buf(16);
    CHECK(guest_call(C, R32(R32(dp)), 3, (uint32_t[]){ dp, iid, dp4 }) == 0 && R32(dp4) != 0);
    uint32_t vt4 = R32(R32(dp4));
    CHECK(guest_call(C, R32(vt4 + 4 * 35), 5, (uint32_t[]){ R32(dp4), 0, 0, 0, 0 }) == 0);   /* EnumConnections */
    CHECK(guest_call(C, R32(vt4 + 4 * 24), 3, (uint32_t[]){ R32(dp4), 0, 0 }) == 0x887700BEu);   /* Open */
    CHECK(call("dplayx.dll", "DirectPlayLobbyCreateA", 5, 0, pp, 0, 0, 0) == 0 && R32(pp) != 0);
    uint32_t lb = R32(pp);
    CHECK(guest_call(C, R32(R32(lb) + 4 * 8), 4, (uint32_t[]){ lb, 0, 0, buf(4) }) == 0x887703F2u);   /* GetConnectionSettings */
    uint32_t he = call("wsock32.dll", "gethostbyname", 1, str("localhost"));
    CHECK(he != 0 && R16(he + 8) == 2 && R8(R32(R32(he + 12))) == 127);
    CHECK(call("wsock32.dll", "gethostbyname", 1, str("example.invalid")) == 0);
}

/* A DLL the host stands in for has a system path and a version block games can read. */
static void test_versions(void) {
    uint32_t h = call("kernel32.dll", "GetModuleHandleA", 1, str("dplayx.dll"));
    CHECK(h != 0);
    uint32_t path = buf(260);
    CHECK(call("kernel32.dll", "GetModuleFileNameA", 3, h, path, 260) > 0);
    CHECK(strcmp(GSTR(path), "C:\\Windows\\System32\\dplayx.dll") == 0);
    uint32_t size = call("version.dll", "GetFileVersionInfoSizeA", 2, path, 0);
    CHECK(size >= 92);
    uint32_t blk = buf(size);
    CHECK(call("version.dll", "GetFileVersionInfoA", 4, path, 0, size, blk) == 1);
    uint32_t out = buf(4), len = buf(4);
    CHECK(call("version.dll", "VerQueryValueA", 4, blk, str("\\"), out, len) == 1);
    CHECK(R32(len) == 52 && R32(R32(out)) == 0xFEEF04BDu && R32(R32(out) + 8) == 0x00050003u);
    CHECK(call("version.dll", "GetFileVersionInfoSizeA", 2, str("C:\\Game\\none.dll"), 0) == 0);
}

static const uint8_t k_deflate_dynamic[464] = {
    0x95, 0xd8, 0xd9, 0x71, 0x15, 0x31, 0x10, 0x85, 0xe1, 0x77, 0x47, 0xa1, 0x10, 0xd4, 0xea, 0x3d,
    0x1c, 0xc0, 0x66, 0x87, 0x0b, 0xe6, 0x9a, 0x2d, 0x7a, 0x08, 0x40, 0x9a, 0xaa, 0xff, 0xfd, 0x74,
    0x4d, 0x4d, 0xeb, 0xab, 0x59, 0xce, 0xfd, 0xfd, 0xd3, 0xf8, 0xfe, 0xf2, 0xe1, 0xcd, 0xa7, 0xf1,
    0xfa, 0xf9, 0xf6, 0xeb, 0xeb, 0x78, 0x7b, 0xfb, 0x3d, 0xe6, 0xf8, 0xf8, 0xf2, 0xe5, 0xdb, 0x8f,
    0x71, 0xfb, 0xf9, 0xf4, 0x3c, 0xee, 0xff, 0x03, 0x9f, 0x5f, 0xfd, 0xfd, 0x33, 0x1e, 0x6f, 0xef,
    0xc6, 0x7c, 0xb8, 0x6f, 0xf2, 0x72, 0xcc, 0xe7, 0x36, 0xbf, 0x8e, 0x79, 0xd9, 0xe6, 0xf5, 0x98,
    0xaf, 0x6d, 0xde, 0x8e, 0xf9, 0xb5, 0xcd, 0xfb, 0x31, 0xdf, 0xdb, 0x7c, 0x1c, 0xf3, 0xba, 0xcd,
    0xe7, 0xf9, 0x7e, 0xf7, 0x0b, 0xad, 0xe3, 0x80, 0x6d, 0xf3, 0x7d, 0xbe, 0xc0, 0x7e, 0xa3, 0x72,
    0x3e, 0x62, 0xdf, 0x0f, 0x9c, 0xcf, 0x58, 0xf6, 0x4b, 0x95, 0xf3, 0x29, 0xc7, 0x7e, 0x40, 0x29,
    0x3b, 0x83, 0xee, 0xc4, 0x21, 0x3c, 0x09, 0x28, 0x4f, 0x12, 0xd2, 0x93, 0x82, 0xf6, 0xa4, 0x21,
    0xbe, 0x35, 0xa9, 0xbe, 0x25, 0x90, 0xdf, 0x5a, 0xd4, 0xdf, 0x52, 0xe8, 0x6f, 0x19, 0xf5, 0xb7,
    0x1c, 0xfa, 0x5b, 0x01, 0xfd, 0xad, 0xa4, 0xcf, 0xbd, 0x82, 0xfe, 0x56, 0x43, 0x7f, 0x3a, 0xa1,
    0x3f, 0x15, 0xe8, 0x4f, 0x17, 0xf4, 0xa7, 0x4a, 0xfd, 0xa9, 0x41, 0x7f, 0xea, 0xd4, 0x9f, 0x06,
    0xf4, 0xa7, 0x49, 0xfd, 0x69, 0x41, 0x7f, 0xda, 0xd0, 0x9f, 0x4d, 0xe8, 0xcf, 0x04, 0xfa, 0xb3,
    0x45, 0xdf, 0xbc, 0x0a, 0xfd, 0x99, 0x41, 0x7f, 0xe6, 0xd0, 0x9f, 0x05, 0xf5, 0x67, 0x09, 0xfd,
    0x59, 0x51, 0x7f, 0xd6, 0xd0, 0x9f, 0x4f, 0xea, 0xcf, 0x05, 0xfa, 0xf3, 0x05, 0xfd, 0xb9, 0x42,
    0x7f, 0x6e, 0xd0, 0x9f, 0x3b, 0xf4, 0xe7, 0x41, 0x3f, 0xfd, 0x12, 0xfa, 0xf3, 0x82, 0xfe, 0xbc,
    0xa9, 0xbf, 0x98, 0xd0, 0x5f, 0x08, 0xf5, 0x17, 0x0b, 0xfa, 0x0b, 0xa5, 0xfe, 0xc2, 0xa0, 0xbf,
    0x70, 0xe8, 0x2f, 0x02, 0xfa, 0x8b, 0x84, 0xfe, 0xa2, 0xa0, 0xbf, 0x68, 0xe8, 0x2f, 0x27, 0xf4,
    0x97, 0x42, 0x7f, 0x3e, 0x16, 0xf5, 0x97, 0x0a, 0xfd, 0xa5, 0x51, 0x7f, 0xe9, 0xd0, 0x5f, 0x06,
    0xf5, 0x97, 0x09, 0xfd, 0x65, 0x41, 0x7f, 0xd9, 0xd0, 0x5f, 0x4d, 0xe8, 0xaf, 0x04, 0xfa, 0xab,
    0x05, 0xfd, 0x95, 0x42, 0x7f, 0x65, 0xd0, 0x5f, 0x39, 0xfe, 0xfb, 0x0d, 0xe8, 0xaf, 0x92, 0xfa,
    0xab, 0x82, 0xfe, 0xaa, 0xa9, 0xbf, 0x9e, 0xd0, 0x5f, 0x0b, 0xf4, 0xd7, 0x0b, 0xfa, 0x6b, 0x85,
    0xfe, 0xda, 0xa0, 0xbf, 0x76, 0xe8, 0xaf, 0x03, 0xfa, 0xeb, 0x84, 0xfe, 0xba, 0xa8, 0xbf, 0x6e,
    0xe8, 0x4f, 0xe6, 0xe4, 0x05, 0x8c, 0xd0, 0x06, 0x66, 0x2e, 0x5c, 0xc1, 0x4c, 0xa5, 0x1d, 0xcc,
    0x34, 0x5a, 0xc2, 0x4c, 0xa7, 0x2d, 0xcc, 0x0c, 0x5a, 0xc3, 0xcc, 0xa4, 0x3d, 0xcc, 0x2c, 0x5a,
    0xc4, 0xcc, 0xa6, 0x4d, 0xcc, 0x45, 0x89, 0xa6, 0x87, 0x09, 0xa1, 0x16, 0xe5, 0xa2, 0x46, 0x3b,
    0x60, 0xbc, 0xe8, 0xd1, 0x4e, 0x18, 0x2f, 0x9a, 0xb4, 0x53, 0x1d, 0xe8, 0x18, 0xe3, 0x45, 0x99,
    0x76, 0xc0, 0x78, 0xd1, 0xa6, 0x9d, 0xb6, 0x55, 0x14, 0xe3, 0x45, 0x9f, 0x26, 0x0f, 0xff, 0x00
};
static const uint8_t k_deflate_stored[32] = {
    0x01, 0x1b, 0x00, 0xe4, 0xff, 0x73, 0x74, 0x6f, 0x72, 0x65, 0x64, 0x20, 0x62, 0x6c, 0x6f, 0x63,
    0x6b, 0x2c, 0x20, 0x6b, 0x65, 0x70, 0x74, 0x20, 0x61, 0x73, 0x20, 0x69, 0x74, 0x20, 0x69, 0x73
};
static const uint8_t k_deflate_fixed[8] = {
    0x4b, 0x4c, 0x4a, 0x4e, 0x44, 0x45, 0x8a, 0x00
};

static const Override k_inflate_ov = {0x00401000u, "raw-inflate-step", -1, {0, 1, 2, 3, 4, 5, 6}, {0x10, 2, 0, -2, -1}};
static void inflate_thunk(Cpu *c) { override_call(c, &k_inflate_ov); }

/* Feeds one stream through raw-inflate-step with `room` bytes of output space a call and
 * returns the bytes produced; checks the counts it reports on the way. */
static uint32_t inflate_through(const uint8_t *src, uint32_t n, uint32_t out, uint32_t room, uint32_t state) {
    uint32_t in = buf(n + 8), p_in = buf(4), p_out = buf(4), t = thunk_register(inflate_thunk, "inflate");
    memcpy(HP(in + 8), src, n);
    uint32_t produced = 0, consumed = 0;
    for (int i = 0; i < 1000; i++) {
        W32(p_in, n + 8);
        W32(p_out, room);
        uint32_t r = guest_call(C, t, 8, (uint32_t[]){ in, 8, p_in, out, produced, p_out, state, 0 });
        produced += R32(p_out);
        consumed += R32(p_in);
        if (r == 0) { CHECK(consumed == n); return produced; }
        CHECK(r == 0xFFFFFFFEu && R32(p_out) == room && R32(state + 0x10) == 2);
    }
    CHECK(!"stream never ended");
    return produced;
}

/* A guest function handed to a host routine by the profile: raw deflate, in pieces. */
static void test_inflate_override(void) {
    char want[8192];
    int len = 0;
    for (int i = 0; i < 120; i++)
        len += snprintf(want + len, sizeof want - len, "the quick brown fox %d jumps over the lazy dog %d\n", i, i * 7 % 13);
    uint32_t out = buf(8192), state = buf(0x40);
    CHECK(inflate_through(k_deflate_dynamic, sizeof k_deflate_dynamic, out, 1000, state) == (uint32_t)len);
    CHECK(memcmp(HP(out), want, (size_t)len) == 0);
    W32(state + 0x10, 0);
    CHECK(inflate_through(k_deflate_stored, sizeof k_deflate_stored, out, 4096, state) == 27);
    CHECK(memcmp(HP(out), "stored block, kept as it is", 27) == 0);
    W32(state + 0x10, 0);
    CHECK(inflate_through(k_deflate_fixed, sizeof k_deflate_fixed, out, 5, state) == 19);
    CHECK(memcmp(HP(out), "abcabcabcabcabcabc!", 19) == 0);
    /* corrupt data: the error result and no output */
    uint8_t bad[4] = {0x07, 0xff, 0xff, 0xff};
    uint32_t in = buf(8), p_in = buf(4), p_out = buf(4);
    memcpy(HP(in), bad, 4);
    W32(state + 0x10, 0);
    W32(p_in, 4);
    W32(p_out, 100);
    CHECK(guest_call(C, thunk_register(inflate_thunk, "inflate"), 8, (uint32_t[]){ in, 0, p_in, out, 0, p_out, state, 0 }) == 0xFFFFFFFFu);
    CHECK(R32(p_out) == 0);
}

/* 16-bit idiv: a quotient that does not fit is the guest's divide error, including
 * 0x80000000 / -1, whose quotient does not fit 32 bits either. */
extern jmp_buf *g_fatal_recovery;
extern const char *g_fatal_kind;
static void test_idiv16(void) {
    C->edx = 0xfffful; C->eax = 0xfff6ul;                 /* DX:AX = -10 */
    idiv16(C, 3);
    CHECK((C->eax & 0xffff) == 0xfffd && (C->edx & 0xffff) == 0xffff);   /* -3 remainder -1 */
    jmp_buf jb;
    g_fatal_recovery = &jb;
    g_fatal_kind = NULL;
    if (!setjmp(jb)) {
        C->edx = 0x8000; C->eax = 0;                       /* DX:AX = INT32_MIN */
        idiv16(C, 0xffff);                                 /* / -1 */
    }
    g_fatal_recovery = NULL;
    CHECK(g_fatal_kind && strcmp(g_fatal_kind, "divide-error") == 0);
}

/* Multimedia timers: a periodic timer keeps firing on one service thread, a one-shot fires
 * once, and a killed timer stops. */
static volatile int g_tick_periodic, g_tick_once;
static void tick_periodic(Cpu *c) { __atomic_add_fetch(&g_tick_periodic, 1, __ATOMIC_SEQ_CST); RET(5, 0); }
static void tick_once(Cpu *c) { __atomic_add_fetch(&g_tick_once, 1, __ATOMIC_SEQ_CST); RET(5, 0); }

static void test_mm_timers(void) {
    uint32_t per = call("winmm.dll", "timeSetEvent", 5, 10, 1, thunk_register(tick_periodic, "tick_periodic"), 0, 1);
    uint32_t once = call("winmm.dll", "timeSetEvent", 5, 20, 1, thunk_register(tick_once, "tick_once"), 0, 0);
    CHECK(per != 0 && once != 0 && per != once);
    struct timespec ts = { 0, 300000000L };
    nanosleep(&ts, NULL);
    CHECK(call("winmm.dll", "timeKillEvent", 1, per) == 0);
    int seen = g_tick_periodic;
    CHECK(seen >= 10);
    CHECK(g_tick_once == 1);
    CHECK(call("winmm.dll", "timeKillEvent", 1, once) != 0);      /* already gone */
    nanosleep(&ts, NULL);
    CHECK(g_tick_periodic <= seen + 1);
}

/* WaitForMultipleObjects waiting for all takes no signal until every object is signaled. */
static void test_wait_all(void) {
    uint32_t a = call("kernel32.dll", "CreateEventA", 4, 0, 0, 1, 0);       /* auto-reset, signaled */
    uint32_t b = call("kernel32.dll", "CreateEventA", 4, 0, 0, 0, 0);       /* auto-reset, not signaled */
    uint32_t hs = buf(8);
    W32(hs, a); W32(hs + 4, b);
    CHECK(call("kernel32.dll", "WaitForMultipleObjects", 4, 2, hs, 1, 0) == 0x102u);   /* WAIT_TIMEOUT */
    CHECK(call("kernel32.dll", "WaitForSingleObject", 2, a, 0) == 0);                  /* a kept its signal */
    call("kernel32.dll", "SetEvent", 1, a);
    call("kernel32.dll", "SetEvent", 1, b);
    CHECK(call("kernel32.dll", "WaitForMultipleObjects", 4, 2, hs, 1, 0) == 0);
    CHECK(call("kernel32.dll", "WaitForSingleObject", 2, a, 0) == 0x102u);            /* both taken */
    CHECK(call("kernel32.dll", "WaitForSingleObject", 2, b, 0) == 0x102u);
}

/* Profile strings: setting a key again replaces it; a NULL value removes it. */
static void test_profile_strings(void) {
    uint32_t file = str("C:\\Game\\settings.ini"), out = buf(64);
    call("kernel32.dll", "WritePrivateProfileStringA", 4, str("Video"), str("Mode"), str("640"), file);
    call("kernel32.dll", "WritePrivateProfileStringA", 4, str("Sound"), str("On"), str("1"), file);
    call("kernel32.dll", "WritePrivateProfileStringA", 4, str("video"), str("mode"), str("800"), file);
    call("kernel32.dll", "GetPrivateProfileStringA", 6, str("Video"), str("Mode"), str(""), out, 64, file);
    CHECK(strcmp(GSTR(out), "800") == 0);
    call("kernel32.dll", "GetPrivateProfileStringA", 6, str("Sound"), str("On"), str(""), out, 64, file);
    CHECK(strcmp(GSTR(out), "1") == 0);
    call("kernel32.dll", "WritePrivateProfileStringA", 4, str("Video"), str("Mode"), 0, file);
    call("kernel32.dll", "GetPrivateProfileStringA", 6, str("Video"), str("Mode"), str("none"), out, 64, file);
    CHECK(strcmp(GSTR(out), "none") == 0);
    char host[1024];
    path_map("C:\\Game\\settings.ini", host, sizeof host, 0);
    FILE *f = fopen(host, "rb");
    char text[256] = { 0 };
    if (f) { fread(text, 1, sizeof text - 1, f); fclose(f); }
    CHECK(strstr(text, "800") == NULL && strstr(text, "640") == NULL);   /* no stale or duplicate key */
}

/* GetFileTime gives the file's own time, not the clock's. */
static void test_file_time(void) {
    FILE *f = fopen("stamp.bin", "wb");
    fputs("x", f);
    fclose(f);
    uint32_t h = call("kernel32.dll", "CreateFileA", 7, str("C:\\Game\\stamp.bin"), 0x80000000u, 1, 0, 3, 0x80, 0);
    uint32_t t1 = buf(8), t2 = buf(8);
    CHECK(call("kernel32.dll", "GetFileTime", 4, h, 0, 0, t1) == 1);
    struct timespec ts = { 1, 100000000L };
    nanosleep(&ts, NULL);
    CHECK(call("kernel32.dll", "GetFileTime", 4, h, 0, 0, t2) == 1);
    CHECK(R64(t1) == R64(t2) && R64(t1) != 0);
    call("kernel32.dll", "CloseHandle", 1, h);
}

/* Punctuation and shifted digits reach the focus window as WM_CHAR. */
static uint32_t g_chars[8];
static int g_nchars;
static void char_proc(Cpu *c) {
    if (ARG(1) == 0x0102 && g_nchars < 8) g_chars[g_nchars++] = ARG(2);
    RET(4, ARG(1) == 0x0081 ? 1 : 0);   /* WM_NCCREATE: go on creating */
}
static void test_wm_char(void) {
    uint32_t wc = buf(40);
    W32(wc + 4, thunk_register(char_proc, "char_proc"));
    W32(wc + 36, str("CharClass"));
    call("user32.dll", "RegisterClassA", 1, wc);
    uint32_t w = call("user32.dll", "CreateWindowExA", 12, 0, str("CharClass"), str(""), 0x10000000u,
                      0, 0, 10, 10, 0, 0, 0x400000, 0);
    call("user32.dll", "SetFocus", 1, w);
    uint32_t msg = buf(28);
    while (call("user32.dll", "PeekMessageA", 5, msg, 0, 0, 0, 1)) {}
    g_nchars = 0;
    input_key(0xbe, 1); input_key(0xbe, 0);                       /* . */
    for (int i = 0; i < 4; i++)
        while (call("user32.dll", "PeekMessageA", 5, msg, 0, 0, 0, 1)) call("user32.dll", "DispatchMessageA", 1, msg);
    input_key(0x10, 1);                                           /* Shift held while 1 is pressed: ! */
    input_key(0x31, 1); input_key(0x31, 0);
    for (int i = 0; i < 4; i++)
        while (call("user32.dll", "PeekMessageA", 5, msg, 0, 0, 0, 1)) call("user32.dll", "DispatchMessageA", 1, msg);
    input_key(0x10, 0);
    for (int i = 0; i < 4; i++)
        while (call("user32.dll", "PeekMessageA", 5, msg, 0, 0, 0, 1)) call("user32.dll", "DispatchMessageA", 1, msg);
    CHECK(g_nchars == 2 && g_chars[0] == '.' && g_chars[1] == '!');
    call("user32.dll", "DestroyWindow", 1, w);
}

/* A duplicated sound buffer plays the original's data. */
static void test_duplicate_sound(void) {
    uint32_t pds = buf(4);
    call("dsound.dll", "DirectSoundCreate", 3, 0, pds, 0);
    uint32_t ds = R32(pds), wfx = buf(18), desc = buf(36), pbuf = buf(4), pdup = buf(4);
    W16(wfx, 1); W16(wfx + 2, 1); W32(wfx + 4, 22050); W32(wfx + 8, 44100); W16(wfx + 12, 2); W16(wfx + 14, 16);
    W32(desc, 36); W32(desc + 8, 4096); W32(desc + 16, wfx);
    CHECK(method(ds, 3, 3, desc, pbuf, 0) == 0);
    CHECK(method(ds, 5, 2, R32(pbuf), pdup) == 0);                 /* DuplicateSoundBuffer */
    uint32_t p1 = buf(4), n1 = buf(4), q1 = buf(4), m1 = buf(4);
    method(R32(pbuf), 11, 7, 0, 16, p1, n1, 0, 0, 0);              /* Lock the original */
    W32(R32(p1), 0x12345678u);
    method(R32(pbuf), 19, 4, R32(p1), R32(n1), 0, 0);
    method(R32(pdup), 11, 7, 0, 16, q1, m1, 0, 0, 0);              /* Lock the duplicate */
    CHECK(R32(R32(q1)) == 0x12345678u);
    method(R32(pdup), 19, 4, R32(q1), R32(m1), 0, 0);
    method(R32(pdup), 2, 0);                                       /* Release the duplicate */
    method(R32(pbuf), 11, 7, 0, 16, p1, n1, 0, 0, 0);
    CHECK(R32(R32(p1)) == 0x12345678u);                            /* the original keeps its data */
    method(R32(pbuf), 19, 4, R32(p1), R32(n1), 0, 0);
    method(R32(pbuf), 2, 0);
}

/* Released address space is used again. */
static void test_valloc_reuse(void) {
    uint32_t a = call("kernel32.dll", "VirtualAlloc", 4, 0, 1u << 20, 0x3000, 4);
    CHECK(a != 0);
    CHECK(call("kernel32.dll", "VirtualFree", 3, a, 0, 0x8000) == 1);
    uint32_t b = call("kernel32.dll", "VirtualAlloc", 4, 0, 1u << 20, 0x3000, 4);
    CHECK(b == a);
    call("kernel32.dll", "VirtualFree", 3, b, 0, 0x8000);
}

/* A DLL the game ships but that cannot run here: its exports answer with the profile's values. */
static void test_stand_ins(void) {
    extern int standin_load(const char *file);
    FILE *f = fopen("stand_ins.txt", "w");
    fputs("HelpDlg.dll|ShowAgreement|cdecl|4|1\nhelpdlg.dll|Version|stdcall|0|7\n", f);
    fclose(f);
    CHECK(standin_load("stand_ins.txt") == 0);
    uint32_t h = call("kernel32.dll", "LoadLibraryA", 1, str("C:\\Game\\HELPDLG.DLL"));
    CHECK(h != 0);
    uint32_t show = call("kernel32.dll", "GetProcAddress", 2, h, str("ShowAgreement"));
    uint32_t ver = call("kernel32.dll", "GetProcAddress", 2, h, str("Version"));
    CHECK(show && ver && call("kernel32.dll", "GetProcAddress", 2, h, str("Other")) == 0);
    uint32_t esp = C->esp;
    PUSH32(C, 0); PUSH32(C, 0); PUSH32(C, str("terms.txt")); PUSH32(C, str("Software\\Key"));
    CHECK(guest_call(C, show, 0, NULL) == 1);
    C->esp = esp;
    CHECK(guest_call(C, ver, 0, NULL) == 7);
}

int main(void) {
    if (memory_init() != 0) return 2;
    register_all_imports();
    GuestThread *t = thread_create_record(0x100000);
    t_self = t;
    C = &t->cpu;
    test_windows();
    test_focus();
    test_gdi();
    test_registry();
    test_ddraw();
    test_edit();
    test_dsound();
    test_dinput();
    test_d3d8();
    test_paths();
    test_cd_drive();
    test_mapping();
    test_legacy();
    test_versions();
    test_inflate_override();
    test_stand_ins();
    test_mm_timers();
    test_idiv16();
    test_wait_all();
    test_profile_strings();
    test_file_time();
    test_wm_char();
    test_duplicate_sound();
    test_valloc_reuse();
    printf("%d checks, %d failures\n", g_checks, g_failures);
    return g_failures ? 1 : 0;
}
