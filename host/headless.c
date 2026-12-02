/* Headless host: no window, no audio. Used by tests and by the porting agent's runs. */
#include "win32.h"

int host_platform_init(int argc, char **argv) {
    (void)argc;
    (void)argv;
    return 0;
}
