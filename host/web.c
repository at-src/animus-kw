/* Browser host. The program runs on a worker (PROXY_TO_PTHREAD); the page's main thread
 * draws frames on a canvas and feeds keyboard and mouse input. The player's game folder is
 * in the origin's private file system (OPFS), mounted at /opfs. */
#include <emscripten.h>
#include <emscripten/threading.h>
#include <emscripten/wasmfs.h>

#include "audio.h"
#include "display.h"
#include "gpu.h"
#include "win32.h"

static volatile int g_frame_pending;

/* Runs on the page's main thread. */
static void draw_on_page(uint8_t *rgba, int w, int h) {
    EM_ASM({
        const page = globalThis.animusPage;
        if (page) page.showFrame(HEAPU8.subarray($0, $0 + $1 * $2 * 4), $1, $2);
    }, rgba, w, h);
    free(rgba);
    __atomic_store_n(&g_frame_pending, 0, __ATOMIC_RELEASE);
}

void host_show_frame(const uint8_t *rgba, int w, int h, uint64_t frame) {
    if (frame == 1) log_event("first-frame", "{\"size\":[%d,%d]}", w, h);
    if (__atomic_load_n(&g_frame_pending, __ATOMIC_ACQUIRE)) return;   /* the page is behind: drop this frame */
    size_t n = (size_t)w * h * 4;
    uint8_t *copy = malloc(n);
    if (!copy) return;
    memcpy(copy, rgba, n);
    __atomic_store_n(&g_frame_pending, 1, __ATOMIC_RELEASE);
    emscripten_async_run_in_main_runtime_thread(EM_FUNC_SIG_VIII, draw_on_page, copy, w, h);
}

void host_poll_input(void) {}   /* the page calls input_key / input_mouse_* directly */

/* ------------------------------------------------------------------ audio
 *
 * A ring of interleaved stereo floats in wasm memory; the page's AudioWorklet reads it. */

#define RING_FRAMES 8192
static float g_ring[RING_FRAMES * 2];
static volatile int32_t g_ring_read, g_ring_write;
static int32_t g_audio_info[4];

EMSCRIPTEN_KEEPALIVE int32_t *animus_audio_info(void) {
    g_audio_info[0] = (int32_t)(uintptr_t)g_ring;
    g_audio_info[1] = RING_FRAMES;
    g_audio_info[2] = (int32_t)(uintptr_t)&g_ring_read;
    g_audio_info[3] = (int32_t)(uintptr_t)&g_ring_write;
    return g_audio_info;
}

int host_audio_room(void) {
    int32_t r = __atomic_load_n(&g_ring_read, __ATOMIC_ACQUIRE), w = g_ring_write;
    int32_t used = (w - r + RING_FRAMES) % RING_FRAMES;
    int32_t target = AUDIO_RATE / 10;           /* keep about 100 ms queued */
    return used < target ? target - used : 0;
}

void host_audio_write(const float *stereo, int frames) {
    int32_t w = g_ring_write;
    for (int i = 0; i < frames; i++) {
        g_ring[2 * w] = stereo[2 * i];
        g_ring[2 * w + 1] = stereo[2 * i + 1];
        w = (w + 1) % RING_FRAMES;
    }
    __atomic_store_n(&g_ring_write, w, __ATOMIC_RELEASE);
}

EMSCRIPTEN_KEEPALIVE void animus_key(int vk, int down) { input_key(vk, down); }
EMSCRIPTEN_KEEPALIVE void animus_mouse_move(int x, int y) { input_mouse_move(x, y); }
EMSCRIPTEN_KEEPALIVE void animus_mouse_button(int b, int down) { input_mouse_button(b, down); }

int host_platform_init(int argc, char **argv) {
    backend_t opfs = wasmfs_create_opfs_backend();
    if (wasmfs_create_directory("/opfs", 0777, opfs) != 0) {
        fprintf(stderr, "animus: cannot mount the browser's private storage\n");
        return 1;
    }
    gpu_install();   /* Direct3D draws on the GPU when the page has a WebGPU device */
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--host") != 0) continue;
        const char *kv = argv[++i];
        if (strncmp(kv, "stand_ins=", 10) == 0) {
            extern int standin_load(const char *file);
            standin_load(kv + 10);
        }
        if (strncmp(kv, "registry=", 9) == 0) {
            extern int registry_load(const char *file);
            registry_load(kv + 9);
        }
    }
    return 0;
}
