/* Collects every import table so the loader can bind imports by name, and registers the
 * COM classes the host implements. */
#include "win32.h"

extern const ImportTable kernel32_imports, user32_imports, gdi32_imports, system_imports, ddraw_imports;
void ddraw_register(void);

void register_all_imports(void) {
    import_register_table(&kernel32_imports);
    import_register_table(&user32_imports);
    import_register_table(&gdi32_imports);
    import_register_table(&system_imports);
    import_register_table(&ddraw_imports);
    ddraw_register();
}
