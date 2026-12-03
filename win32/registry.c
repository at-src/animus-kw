/* Collects every import table so the loader can bind imports by name, and registers the
 * COM classes the host implements. */
#include "win32.h"

extern const ImportTable kernel32_imports, user32_imports, gdi32_imports, system_imports, ddraw_imports,
    dsound_imports, dinput_imports, d3d8_imports, offline_imports;
void ddraw_register(void);
void dsound_register(void);
void dinput_register(void);
void dplay_register(void);

void register_all_imports(void) {
    import_register_table(&kernel32_imports);
    import_register_table(&user32_imports);
    import_register_table(&gdi32_imports);
    import_register_table(&system_imports);
    import_register_table(&ddraw_imports);
    import_register_table(&dsound_imports);
    import_register_table(&dinput_imports);
    import_register_table(&d3d8_imports);
    import_register_table(&offline_imports);
    ddraw_register();
    dsound_register();
    dinput_register();
    dplay_register();
}
