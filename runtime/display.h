/* The host display and input state that windows, GDI and DirectX draw to and read from. */
#ifndef ANIMUS_DISPLAY_H
#define ANIMUS_DISPLAY_H

#include <stdint.h>

/* A pixel buffer in guest memory: DirectDraw surfaces, GDI bitmaps and the screen. */
typedef struct Surface {
    uint32_t addr;          /* guest address of the first row */
    int32_t w, h, pitch;    /* pitch in bytes */
    int bpp;                /* 8, 16 (RGB565), 24 or 32 (XRGB) */
    uint32_t palette[256];  /* XRGB, used when bpp == 8 */
} Surface;

/* The screen the game draws to. Sized by the display mode the game sets. */
extern Surface g_screen;
void display_set_mode(int w, int h, int bpp);

/* Hands a finished frame to the host: converts `s` to RGBA and shows or records it. */
void display_present(const Surface *s);

/* Drawn over each presented frame after conversion, for windows the game expects Windows
 * to draw on top of its own picture (edit controls). Set by the Windows layer. */
extern void (*g_display_overlay)(uint8_t *rgba, int w, int h);
uint64_t display_frame_count(void);

/* Implemented by each host (headless, browser). */
void host_show_frame(const uint8_t *rgba, int w, int h, uint64_t frame);
void host_poll_input(void);    /* fills g_input from the page or the input script */

typedef struct InputState {
    uint8_t keys[256];         /* virtual-key codes, 1 = down */
    int32_t mouse_x, mouse_y;  /* in screen pixels */
    int32_t mouse_dx, mouse_dy;
    uint8_t buttons;           /* bit 0 left, 1 right, 2 middle */
    int32_t wheel;
    /* edges since the last poll, so short presses are not lost */
    uint8_t pressed[256], released[256];
    uint8_t button_down_edges, button_up_edges;
} InputState;

extern InputState g_input;

/* Queues input events from the host side (used by the page and the input script). */
void input_key(int vk, int down);
void input_mouse_move(int x, int y);
void input_mouse_button(int button, int down);

#endif
