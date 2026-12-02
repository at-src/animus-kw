/* Headless host: no window and no audio. Used by tests and by the porting agent's runs.
 *
 * Options (after the common ones in main.c), given as --host key=value:
 *   frames=N        exit after N presented frames
 *   seconds=S       exit after S seconds of guest time
 *   shots=a,b,c     save frames a, b and c as PPM images in shots_dir
 *   shots_dir=DIR   where screenshots go (default: the current folder)
 *   input=FILE      scripted input: lines "frame key VK down|up", "frame move X Y",
 *                   "frame click X Y [left|right]"
 */
#include <pthread.h>
#include <time.h>

#include "display.h"
#include "win32.h"

static uint64_t g_max_frames;
static double g_max_seconds;
static uint64_t g_shots[64];
static int g_shot_count;
static char g_shots_dir[512] = ".";

typedef struct InputEvent { uint64_t frame; int kind, a, b, c; } InputEvent;
enum { EV_KEY, EV_MOVE, EV_BUTTON };
static InputEvent g_events[4096];
static int g_event_count, g_event_next;

extern double guest_seconds(void);

static void load_input(const char *path) {
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "animus: cannot open input script %s\n", path); return; }
    char line[256];
    while (fgets(line, sizeof line, f) && g_event_count < 4090) {
        unsigned long long frame;
        char what[16], a[32], b[32], d[32];
        int n = sscanf(line, "%llu %15s %31s %31s %31s", &frame, what, a, b, d);
        if (n < 3 || line[0] == '#') continue;
        if (strcmp(what, "key") == 0 && n >= 4) {
            g_events[g_event_count++] = (InputEvent){ frame, EV_KEY, (int)strtol(a, NULL, 0), strcmp(b, "up") != 0, 0 };
        } else if (strcmp(what, "move") == 0 && n >= 4) {
            g_events[g_event_count++] = (InputEvent){ frame, EV_MOVE, atoi(a), atoi(b), 0 };
        } else if (strcmp(what, "click") == 0 && n >= 4) {
            int button = n >= 5 && strcmp(d, "right") == 0 ? 1 : 0;
            g_events[g_event_count++] = (InputEvent){ frame, EV_MOVE, atoi(a), atoi(b), 0 };
            g_events[g_event_count++] = (InputEvent){ frame, EV_BUTTON, button, 1, 0 };
            g_events[g_event_count++] = (InputEvent){ frame + 2, EV_BUTTON, button, 0, 0 };
        } else if (strcmp(what, "tap") == 0) {   /* "frame tap VK": press, release two frames later */
            int vk = (int)strtol(a, NULL, 0);
            g_events[g_event_count++] = (InputEvent){ frame, EV_KEY, vk, 1, 0 };
            g_events[g_event_count++] = (InputEvent){ frame + 2, EV_KEY, vk, 0, 0 };
        }
    }
    fclose(f);
    /* stable sort by frame */
    for (int i = 1; i < g_event_count; i++) {
        InputEvent e = g_events[i];
        int j = i - 1;
        while (j >= 0 && g_events[j].frame > e.frame) { g_events[j + 1] = g_events[j]; j--; }
        g_events[j + 1] = e;
    }
}

static void *watchdog(void *arg) {
    (void)arg;
    for (;;) {
        struct timespec ts = { 0, 100000000L };
        nanosleep(&ts, NULL);
        if (g_max_seconds > 0 && guest_seconds() >= g_max_seconds) {
            log_event("run-end", "{\"reason\":\"seconds\",\"frames\":%llu}",
                      (unsigned long long)display_frame_count());
            fflush(NULL);
            _Exit(0);
        }
    }
    return NULL;
}

int host_platform_init(int argc, char **argv) {
    for (int i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--host") != 0) continue;
        const char *kv = argv[++i];
        if (strncmp(kv, "frames=", 7) == 0) g_max_frames = strtoull(kv + 7, NULL, 10);
        else if (strncmp(kv, "seconds=", 8) == 0) g_max_seconds = atof(kv + 8);
        else if (strncmp(kv, "shots_dir=", 10) == 0) snprintf(g_shots_dir, sizeof g_shots_dir, "%s", kv + 10);
        else if (strncmp(kv, "input=", 6) == 0) load_input(kv + 6);
        else if (strncmp(kv, "shots=", 6) == 0) {
            const char *p = kv + 6;
            while (*p && g_shot_count < 64) {
                g_shots[g_shot_count++] = strtoull(p, (char **)&p, 10);
                if (*p == ',') p++;
                else break;
            }
        } else if (strncmp(kv, "registry=", 9) == 0) {
            extern int registry_load(const char *file);
            if (registry_load(kv + 9) != 0) fprintf(stderr, "animus: cannot read registry file %s\n", kv + 9);
        }
    }
    if (g_max_seconds > 0) {
        pthread_t t;
        pthread_create(&t, NULL, watchdog, NULL);
        pthread_detach(t);
    }
    return 0;
}

static void save_ppm(const uint8_t *rgba, int w, int h, uint64_t frame) {
    char path[640];
    snprintf(path, sizeof path, "%s/frame_%06llu.ppm", g_shots_dir, (unsigned long long)frame);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    fprintf(f, "P6\n%d %d\n255\n", w, h);
    for (int i = 0; i < w * h; i++) fwrite(rgba + 4 * i, 1, 3, f);
    fclose(f);
    log_event("screenshot", "{\"frame\":%llu,\"path\":\"%s\",\"size\":[%d,%d]}", (unsigned long long)frame,
              jesc(path), w, h);
}

void host_show_frame(const uint8_t *rgba, int w, int h, uint64_t frame) {
    for (int i = 0; i < g_shot_count; i++)
        if (g_shots[i] == frame) save_ppm(rgba, w, h, frame);
    if (frame == 1) log_event("first-frame", "{\"size\":[%d,%d]}", w, h);
    if (g_max_frames && frame >= g_max_frames) {
        log_event("run-end", "{\"reason\":\"frames\",\"frames\":%llu}", (unsigned long long)frame);
        fflush(NULL);
        _Exit(0);
    }
}

void host_poll_input(void) {
    uint64_t frame = display_frame_count();
    while (g_event_next < g_event_count && g_events[g_event_next].frame <= frame) {
        InputEvent *e = &g_events[g_event_next++];
        if (e->kind == EV_KEY) input_key(e->a, e->b);
        else if (e->kind == EV_MOVE) input_mouse_move(e->a, e->b);
        else input_mouse_button(e->a, e->b);
    }
}
