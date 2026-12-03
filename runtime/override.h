/* Host routines that take the place of a guest function.
 *
 * A profile can name a guest function whose translated body cannot work as C (for example
 * code that copies its own stack frames out and back in) and the host routine that does
 * the same job. The translation then calls override_call() for that address, both for
 * direct calls and through the dispatch table. How the guest passes the routine its
 * arguments is data from the profile: the stack slot of each argument, the calling
 * convention and the values the routine works with. */
#ifndef ANIMUS_OVERRIDE_H
#define ANIMUS_OVERRIDE_H

#include "cpu.h"

#define OVERRIDE_SLOTS 8
#define OVERRIDE_VALUES 8

typedef struct Override {
    uint32_t address;                 /* the guest function it replaces */
    const char *routine;              /* host routine name, e.g. "raw-inflate-step" */
    int stdcall_args;                 /* 4-byte arguments the callee pops; -1 for cdecl */
    int slot[OVERRIDE_SLOTS];         /* stack slot (0 = first argument) of each routine argument */
    int32_t value[OVERRIDE_VALUES];   /* the routine's settings, in the order it documents */
} Override;

/* Run the routine for `o` on the guest's current call frame, set eax and return as the
 * guest function would. An unknown routine is a fatal stop. */
void override_call(Cpu *c, const Override *o);

/* The routine's argument `i`: the 4-byte stack value at o->slot[i]. */
uint32_t override_arg(const Cpu *c, const Override *o, int i);

/* Raw deflate (RFC 1951) decoder for the host. Decodes all of src; returns 0 and the
 * output (malloc'd) with its length and the number of input bytes the stream used, or a
 * negative value for a malformed stream. */
int inflate_raw(const uint8_t *src, size_t srclen, uint8_t **out, size_t *outlen, size_t *used);

#endif
