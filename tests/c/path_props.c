/* Maps guest paths read from stdin, one per line, and prints the host path for each.
 * A line starts with 'R' (read) or 'W' (write). Used by tests/test_properties.py. */
#include <stdio.h>
#include <string.h>

#include "win32.h"

const DispatchEntry g_dispatch_table[1] = { { 0, NULL } };
const uint32_t g_dispatch_count = 0;
const GuestImageBase g_guest_image_bases[] = { { 0, 0 } };

void host_show_frame(const uint8_t *rgba, int w, int h, uint64_t frame) { (void)rgba; (void)w; (void)h; (void)frame; }
void host_poll_input(void) {}
int host_audio_room(void) { return 0; }
void host_audio_write(const float *s, int frames) { (void)s; (void)frames; }
int host_platform_init(int argc, char **argv) { (void)argc; (void)argv; return 0; }

int main(void) {
    snprintf(g_game_root, sizeof g_game_root, "gameroot");
    snprintf(g_save_root, sizeof g_save_root, "saveroot");
    snprintf(g_guest_root, sizeof g_guest_root, "C:\\Game");
    g_current_dir[0] = 0;
    char line[2048], host[1024];
    while (fgets(line, sizeof line, stdin)) {
        line[strcspn(line, "\r\n")] = 0;
        if (!line[0]) continue;
        host[0] = 0;
        path_map(line + 1, host, sizeof host, line[0] == 'W');
        printf("%s\n", host);
    }
    return 0;
}
