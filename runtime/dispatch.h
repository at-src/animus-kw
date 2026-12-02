/* Guest address -> translated function lookup, and host functions reached through thunks. */
#ifndef ANIMUS_DISPATCH_H
#define ANIMUS_DISPATCH_H

#include "cpu.h"

typedef struct DispatchEntry {
    uint32_t addr;
    GuestFn fn;
} DispatchEntry;

/* Provided by the translation (dispatch_table.c), sorted by address. */
extern const DispatchEntry g_dispatch_table[];
extern const uint32_t g_dispatch_count;

/* The bases the game's own DLLs were translated at, so the loader maps each one there.
 * Provided by the translation; ends with a { 0, 0 } entry. */
typedef struct GuestImageBase {
    const char *name;    /* lower case, e.g. "game.dll" */
    uint32_t base;
} GuestImageBase;
extern const GuestImageBase g_guest_image_bases[];

/* Host functions (imports, COM methods) live at thunk addresses the runtime hands out. */
typedef void (*HostFn)(Cpu *c);
uint32_t thunk_register(HostFn fn, const char *name);
const char *thunk_name(uint32_t addr);

GuestFn dispatch_lookup(uint32_t addr);

/* Fatal stop: logs the reason with the current guest state. If a recovery point is set
 * (tests, the headless host), control returns there; otherwise the process exits. */
void runtime_fatal(Cpu *c, const char *kind, uint32_t addr, const char *detail);

/* Bracket a structured-exception handler call, so a dispatch miss inside it is reported as
 * the handler continuing at an except block. */
void seh_active_enter(void);
void seh_active_leave(void);

#endif
