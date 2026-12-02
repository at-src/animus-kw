/* COM objects the host implements and the guest calls through vtables.
 *
 * A guest-visible object is two words in guest memory: the vtable address and the index of
 * its host record. Each vtable entry is a thunk address that reaches a host method.
 */
#ifndef ANIMUS_COM_H
#define ANIMUS_COM_H

#include "win32.h"

#define S_OK 0u
#define S_FALSE 1u
#define E_NOINTERFACE 0x80004002u
#define E_NOTIMPL 0x80004001u
#define E_FAIL 0x80004005u
#define E_INVALIDARG 0x80070057u
#define E_OUTOFMEMORY 0x8007000eu

typedef struct ComMethod {
    const char *name;
    HostFn fn;
} ComMethod;

/* Builds a vtable in guest memory once per interface; `iface` names the methods in logs. */
uint32_t com_vtable(const char *iface, const ComMethod *methods, int count);

/* A new guest object for `host` (any host pointer) with the given vtable. */
uint32_t com_object(uint32_t vtable, void *host);
void *com_host(uint32_t obj);           /* host pointer of a guest object, or NULL */
void com_object_free(uint32_t obj);

int guid_eq(uint32_t guest_guid, const char *text);   /* text like "6C14DB80-A733-11CE-A521-0020AF0BE560" */
void guid_parse(const char *text, uint8_t out[16]);

/* Registered by DirectX modules so CoCreateInstance can make their objects. */
typedef uint32_t (*ComFactory)(Cpu *c, const uint8_t *clsid, const uint8_t *iid, uint32_t *out);
void com_register_class(const uint8_t clsid[16], ComFactory make, const char *name);

/* Unimplemented methods trap with their interface and method name. */
void com_method_missing(Cpu *c);

#endif
