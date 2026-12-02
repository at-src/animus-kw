/* Collects every import table so the loader can bind imports by name. */
#include "win32.h"

extern const ImportTable kernel32_imports;

void register_all_imports(void) {
    import_register_table(&kernel32_imports);
}
