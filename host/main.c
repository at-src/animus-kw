/* Process start shared by the headless and browser hosts.
 *
 *   animus-run --game <folder> --exe <name> [--save <folder>] [--guest-root C:\Game]
 *              [--log <file>] [--cd-label LABEL] [--cd-folder <folder>] [-- <guest command line>]
 *
 * --cd-folder names the folder, inside the game folder, that the disc drive reads from.
 *
 * Loads the executable from the game folder, binds its imports, sets up the main thread and
 * runs the entry point until the guest exits.
 */
#include <setjmp.h>

#include "win32.h"

extern jmp_buf *g_exit_jump;
extern jmp_buf *g_fatal_recovery;
extern const char *g_fatal_kind;
extern char g_command_line[1024];
extern char g_cd_label[64];
extern char g_cd_root[1024];

void register_all_imports(void);
Cpu *g_main_cpu;   /* the game's main thread, for hang samples */
int host_platform_init(int argc, char **argv);   /* window, audio, input; per host */

static int usage(void) {
    fprintf(stderr, "usage: animus-run --game <folder> --exe <name> [--save <folder>] [--guest-root C:\\Game] "
                    "[--log <file>] [--cd-label LABEL] [--cd-folder <folder>] [-- args]\n");
    return 2;
}

int main(int argc, char **argv) {
    const char *exe = NULL;
    const char *log_path = NULL;
    const char *cd_folder = NULL;
    int i = 1;
    for (; i < argc; i++) {
        const char *a = argv[i];
        if (strcmp(a, "--") == 0) { i++; break; }
        if (i + 1 >= argc) return usage();
        if (strcmp(a, "--game") == 0) snprintf(g_game_root, sizeof g_game_root, "%s", argv[++i]);
        else if (strcmp(a, "--exe") == 0) exe = argv[++i];
        else if (strcmp(a, "--save") == 0) snprintf(g_save_root, sizeof g_save_root, "%s", argv[++i]);
        else if (strcmp(a, "--guest-root") == 0) snprintf(g_guest_root, sizeof g_guest_root, "%s", argv[++i]);
        else if (strcmp(a, "--log") == 0) log_path = argv[++i];
        else if (strcmp(a, "--cd-label") == 0) snprintf(g_cd_label, sizeof g_cd_label, "%s", argv[++i]);
        else if (strcmp(a, "--cd-folder") == 0) cd_folder = argv[++i];
        else if (strcmp(a, "--host") == 0) i++;   /* host-specific option with a value */
        else return usage();
    }
    if (!exe) return usage();
    if (cd_folder && cd_folder[0]) snprintf(g_cd_root, sizeof g_cd_root, "%s/%s", g_game_root, cd_folder);
    snprintf(g_exe_guest_path, sizeof g_exe_guest_path, "%s\\%s", g_guest_root, exe);
    for (char *p = g_exe_guest_path; *p; p++) if (*p == '/') *p = '\\';
    snprintf(g_command_line, sizeof g_command_line, "\"%s\"", g_exe_guest_path);
    for (; i < argc; i++) {
        size_t n = strlen(g_command_line);
        snprintf(g_command_line + n, sizeof g_command_line - n, " %s", argv[i]);
    }
    if (log_path) log_open(log_path);
    if (memory_init() != 0) return 1;
    register_all_imports();
    if (host_platform_init(argc, argv) != 0) return 1;

    char path[1200];
    snprintf(path, sizeof path, "%s/%s", g_game_root, exe);
    LoadedImage img;
    if (image_load(path, &img) != 0) {
        fprintf(stderr, "animus: cannot load %s\n", path);
        return 1;
    }
    log_event("start", "{\"exe\":\"%s\",\"entry\":%u,\"imports\":%u,\"missing\":%u}",
              jesc(img.name), img.entry, img.imports_total, img.imports_missing);

    GuestThread *t = thread_create_record(0x400000u);
    t_self = t;
    Cpu *c = &t->cpu;
    g_main_cpu = c;

    jmp_buf exit_jb, fatal_jb;
    g_exit_jump = &exit_jb;
    g_fatal_recovery = &fatal_jb;
    if (setjmp(exit_jb)) {
        fflush(stdout);
        return (int)g_exit_code;
    }
    if (setjmp(fatal_jb)) {
        fflush(stdout);
        return 3;
    }
    guest_call(c, img.entry, 0, NULL);
    log_event("exit", "{\"returned_from_entry\":%u}", c->eax);
    return (int)c->eax;
}
