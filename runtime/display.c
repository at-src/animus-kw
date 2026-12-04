/* Screen surface, frame presentation and the shared input state. */
#include "display.h"

#include <string.h>

#include "win32.h"

Surface g_screen;
InputState g_input;
void (*g_display_overlay)(uint8_t *rgba, int w, int h);
static uint64_t g_frames;
static uint8_t *g_rgba;
static size_t g_rgba_size;
static volatile uint8_t g_input_lock;

static void in_lock(void) { while (__atomic_test_and_set(&g_input_lock, __ATOMIC_ACQUIRE)) { } }
static void in_unlock(void) { __atomic_clear(&g_input_lock, __ATOMIC_RELEASE); }

void display_set_mode(int w, int h, int bpp) {
    if (g_screen.addr && g_screen.w == w && g_screen.h == h && g_screen.bpp == bpp) return;
    int bytes = bpp == 24 ? 3 : bpp / 8;
    g_screen.w = w;
    g_screen.h = h;
    g_screen.bpp = bpp;
    g_screen.pitch = (w * bytes + 3) & ~3;
    if (g_screen.addr) valloc_release(g_screen.addr);   /* the previous mode's buffer */
    g_screen.addr = valloc_reserve(0, (uint32_t)(g_screen.pitch * h));
    log_event("display", "{\"mode\":[%d,%d,%d]}", w, h, bpp);
}

static void to_rgba(const Surface *s, uint8_t *out) {
    for (int y = 0; y < s->h; y++) {
        const uint8_t *row = HP(s->addr + (uint32_t)(y * s->pitch));
        uint8_t *o = out + (size_t)y * s->w * 4;
        for (int x = 0; x < s->w; x++, o += 4) {
            uint32_t px;
            switch (s->bpp) {
            case 8: px = s->palette[row[x]]; break;
            case 16: {
                uint16_t v = (uint16_t)(row[2 * x] | row[2 * x + 1] << 8);
                uint32_t r = (v >> 11) & 31, g = (v >> 5) & 63, b = v & 31;
                px = ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) | (b << 3 | b >> 2);
                break;
            }
            case 24: px = (uint32_t)row[3 * x] | (uint32_t)row[3 * x + 1] << 8 | (uint32_t)row[3 * x + 2] << 16; break;
            default: memcpy(&px, row + 4 * x, 4); break;
            }
            o[0] = (uint8_t)(px >> 16);
            o[1] = (uint8_t)(px >> 8);
            o[2] = (uint8_t)px;
            o[3] = 255;
        }
    }
}

void display_present(const Surface *s) {
    if (!s || !s->addr || s->w <= 0 || s->h <= 0) return;
    size_t need = (size_t)s->w * s->h * 4;
    if (need > g_rgba_size) {
        free(g_rgba);
        g_rgba = malloc(need);
        g_rgba_size = need;
    }
    to_rgba(s, g_rgba);
    if (g_display_overlay) g_display_overlay(g_rgba, s->w, s->h);
    host_show_frame(g_rgba, s->w, s->h, ++g_frames);
}

uint64_t display_frame_count(void) { return g_frames; }

void input_key(int vk, int down) {
    if (vk < 0 || vk > 255) return;
    in_lock();
    g_input.keys[vk] = (uint8_t)(down != 0);
    if (down) g_input.pressed[vk] = 1; else g_input.released[vk] = 1;
    in_unlock();
}

void input_mouse_move(int x, int y) {
    in_lock();
    g_input.mouse_dx += x - g_input.mouse_x;
    g_input.mouse_dy += y - g_input.mouse_y;
    g_input.mouse_x = x;
    g_input.mouse_y = y;
    in_unlock();
}

void input_mouse_button(int button, int down) {
    in_lock();
    uint8_t bit = (uint8_t)(1u << button);
    if (down) { g_input.buttons |= bit; g_input.button_down_edges |= bit; }
    else { g_input.buttons &= (uint8_t)~bit; g_input.button_up_edges |= bit; }
    in_unlock();
}
