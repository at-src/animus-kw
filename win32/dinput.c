/* DirectInput (versions 1-8): the keyboard and the mouse, with immediate and buffered data.
 * One vtable per interface family covers every version; DirectInput 8 objects get their own
 * because IDirectInput8 drops methods and adds others. */
#include "com.h"
#include "display.h"

#define DI "dinput.dll"
#define DI8 "dinput8.dll"

#define DI_OK 0u
#define DI_BUFFEROVERFLOW 1u
#define DIERR_INVALIDPARAM 0x80070057u
#define DIERR_DEVICENOTREG 0x80040154u
#define DIERR_NOTACQUIRED 0x8007000cu
#define DIERR_INPUTLOST 0x8007001eu

#define DIENUM_CONTINUE 1u

static const char *GUID_SysKeyboard = "6F1D2B61-D5A0-11CF-BFC7-444553540000";
static const char *GUID_SysMouse = "6F1D2B60-D5A0-11CF-BFC7-444553540000";

enum { DEV_KEYBOARD, DEV_MOUSE };

typedef struct DIEvent { uint32_t ofs, data, time, seq; } DIEvent;

typedef struct DIDevice {
    int refs;
    uint32_t obj;
    int kind;
    int v8;
    int acquired;
    uint32_t data_size;            /* from SetDataFormat */
    uint32_t buffer_size;          /* DIPROP_BUFFERSIZE */
    uint32_t event_handle;
    DIEvent queue[256];
    int qhead, qtail;
    uint8_t last_keys[256];
    uint8_t last_buttons;
    int32_t last_x, last_y;
    uint32_t seq;
    struct DIDevice *next;
} DIDevice;

typedef struct DInput { int refs; uint32_t obj; int v8; } DInput;

static uint32_t g_vt_di, g_vt_di8, g_vt_dev;
static DIDevice *g_devices;
extern double guest_seconds(void);
void event_signal(uint32_t handle);
uint32_t vk_to_scan(uint32_t vk);

/* DirectInput key codes are scan codes, with extended keys in 0x80-0xff. */
static uint32_t dik_of_vk(uint32_t vk) {
    switch (vk) {
    case 0x21: return 0xc9; case 0x22: return 0xd1; case 0x23: return 0xcf; case 0x24: return 0xc7;
    case 0x25: return 0xcb; case 0x26: return 0xc8; case 0x27: return 0xcd; case 0x28: return 0xd0;
    case 0x2d: return 0xd2; case 0x2e: return 0xd3; case 0xa3: return 0x9d; case 0xa5: return 0xb8;
    case 0x6f: return 0xb5; case 0x5b: return 0xdb;
    }
    return vk_to_scan(vk);
}

static void queue_push(DIDevice *d, uint32_t ofs, uint32_t data) {
    if (!d->buffer_size) return;
    int next = (d->qtail + 1) % 256;
    if (next == d->qhead) return;
    d->queue[d->qtail] = (DIEvent){ ofs, data, (uint32_t)(guest_seconds() * 1000), ++d->seq };
    d->qtail = next;
    if (d->event_handle) event_signal(d->event_handle);
}

/* Compares the shared input state with what the device saw last and queues the changes. */
static void sample(DIDevice *d) {
    host_poll_input();
    if (d->kind == DEV_KEYBOARD) {
        uint8_t now[256] = {0};
        for (int vk = 1; vk < 256; vk++)
            if (g_input.keys[vk]) { uint32_t k = dik_of_vk((uint32_t)vk); if (k) now[k] = 0x80; }
        for (int k = 0; k < 256; k++)
            if (now[k] != d->last_keys[k]) queue_push(d, (uint32_t)k, now[k]);
        memcpy(d->last_keys, now, 256);
    } else {
        int32_t dx = g_input.mouse_x - d->last_x, dy = g_input.mouse_y - d->last_y;
        if (dx) queue_push(d, 0, (uint32_t)dx);
        if (dy) queue_push(d, 4, (uint32_t)dy);
        for (int b = 0; b < 3; b++) {
            uint8_t was = (d->last_buttons >> b) & 1, now = (g_input.buttons >> b) & 1;
            if (was != now) queue_push(d, 12 + (uint32_t)b, now ? 0x80 : 0);
        }
    }
}

/* ------------------------------------------------------------------ devices */

static DIDevice *dev(uint32_t obj) { return com_host(obj); }

static void d_QueryInterface(Cpu *c) {
    DIDevice *d = dev(ARG(0));
    if (d) d->refs++;
    W32(ARG(2), ARG(0));
    RET(3, S_OK);
}

static void d_AddRef(Cpu *c) { DIDevice *d = dev(ARG(0)); RET(1, d ? (uint32_t)++d->refs : 0); }
static void d_Release(Cpu *c) { DIDevice *d = dev(ARG(0)); RET(1, d ? (uint32_t)(--d->refs < 0 ? 0 : d->refs) : 0); }

static void d_GetCapabilities(Cpu *c) {
    DIDevice *d = dev(ARG(0));
    uint32_t p = ARG(1);
    uint32_t size = R32(p) ? R32(p) : 44;
    memset(HP(p + 4), 0, size - 4);
    W32(p + 4, 0x1 | 0x4);                          /* ATTACHED | POLLEDDEVICE-free */
    W32(p + 8, d && d->kind == DEV_MOUSE ? 0x12u : 0x13u);   /* DIDEVTYPE_MOUSE / KEYBOARD */
    W32(p + 12, d && d->kind == DEV_MOUSE ? 3 : 0);  /* axes */
    W32(p + 16, d && d->kind == DEV_MOUSE ? 3 : 128);/* buttons */
    RET(2, DI_OK);
}

static void d_EnumObjects(Cpu *c) { RET(4, DI_OK); }

static void d_GetProperty(Cpu *c) {
    DIDevice *d = dev(ARG(0));
    if (ARG(1) == 1 && d) { W32(ARG(2) + 16, d->buffer_size); RET(3, DI_OK); }   /* DIPROP_BUFFERSIZE */
    RET(3, DIERR_INVALIDPARAM);
}

static void d_SetProperty(Cpu *c) {
    DIDevice *d = dev(ARG(0));
    if (ARG(1) == 1 && d) d->buffer_size = R32(ARG(2) + 16);
    RET(3, DI_OK);
}

static void d_Acquire(Cpu *c) {
    DIDevice *d = dev(ARG(0));
    if (d) {
        d->acquired = 1;
        d->last_x = g_input.mouse_x;
        d->last_y = g_input.mouse_y;
    }
    RET(1, DI_OK);
}

static void d_Unacquire(Cpu *c) { DIDevice *d = dev(ARG(0)); if (d) d->acquired = 0; RET(1, DI_OK); }

static void d_GetDeviceState(Cpu *c) {
    DIDevice *d = dev(ARG(0));
    uint32_t size = ARG(1), p = ARG(2);
    if (!d) RET(3, DIERR_INVALIDPARAM);
    if (!d->acquired) RET(3, DIERR_NOTACQUIRED);
    host_poll_input();
    memset(HP(p), 0, size);
    if (d->kind == DEV_KEYBOARD) {
        for (int vk = 1; vk < 256; vk++)
            if (g_input.keys[vk]) {
                uint32_t k = dik_of_vk((uint32_t)vk);
                if (k && k < size) W8(p + k, 0x80);
            }
    } else {
        int32_t dx = g_input.mouse_x - d->last_x, dy = g_input.mouse_y - d->last_y;
        d->last_x = g_input.mouse_x;
        d->last_y = g_input.mouse_y;
        W32(p, (uint32_t)dx);
        W32(p + 4, (uint32_t)dy);
        W32(p + 8, (uint32_t)g_input.wheel);
        g_input.wheel = 0;
        for (int b = 0; b < 3 && 12u + (uint32_t)b < size; b++) W8(p + 12 + (uint32_t)b, (g_input.buttons >> b) & 1 ? 0x80 : 0);
    }
    RET(3, DI_OK);
}

static void d_GetDeviceData(Cpu *c) {
    DIDevice *d = dev(ARG(0));
    uint32_t objsize = ARG(1), out = ARG(2), countp = ARG(3), flags = ARG(4);
    if (!d) RET(5, DIERR_INVALIDPARAM);
    if (!d->acquired) { W32(countp, 0); RET(5, DIERR_NOTACQUIRED); }
    sample(d);
    if (d->kind == DEV_MOUSE) { d->last_x = g_input.mouse_x; d->last_y = g_input.mouse_y; d->last_buttons = g_input.buttons; }
    uint32_t want = R32(countp), n = 0;
    int peek = (flags & 1) != 0;   /* DIGDD_PEEK */
    int h = d->qhead;
    while (h != d->qtail && n < want) {
        if (out) {
            uint32_t p = out + n * objsize;
            W32(p, d->queue[h].ofs);
            W32(p + 4, d->queue[h].data);
            W32(p + 8, d->queue[h].time);
            W32(p + 12, d->queue[h].seq);
            if (objsize >= 20) W32(p + 16, 0);
        }
        n++;
        h = (h + 1) % 256;
    }
    if (!peek && out) d->qhead = h;
    if (!out && !peek) d->qhead = d->qtail;   /* flush */
    W32(countp, n);
    RET(5, DI_OK);
}

static void d_SetDataFormat(Cpu *c) {
    DIDevice *d = dev(ARG(0));
    if (d) d->data_size = R32(ARG(1) + 12);
    RET(2, DI_OK);
}

static void d_SetEventNotification(Cpu *c) { DIDevice *d = dev(ARG(0)); if (d) d->event_handle = ARG(1); RET(2, DI_OK); }
static void d_SetCooperativeLevel(Cpu *c) { RET(3, DI_OK); }
static void d_GetObjectInfo(Cpu *c) { RET(4, DIERR_INVALIDPARAM); }

static void write_instance(uint32_t p, int kind, int wide_size) {
    uint32_t size = R32(p) ? R32(p) : (uint32_t)wide_size;
    memset(HP(p + 4), 0, size - 4);
    guid_parse(kind == DEV_MOUSE ? GUID_SysMouse : GUID_SysKeyboard, HP(p + 4));
    guid_parse(kind == DEV_MOUSE ? GUID_SysMouse : GUID_SysKeyboard, HP(p + 20));
    W32(p + 36, kind == DEV_MOUSE ? 0x12u : 0x13u);
    snprintf((char *)HP(p + 40), 260, "%s", kind == DEV_MOUSE ? "Mouse" : "Keyboard");
    snprintf((char *)HP(p + 300), 260, "%s", kind == DEV_MOUSE ? "Mouse" : "Keyboard");
}

static void d_GetDeviceInfo(Cpu *c) {
    DIDevice *d = dev(ARG(0));
    write_instance(ARG(1), d ? d->kind : DEV_KEYBOARD, 580);
    RET(2, DI_OK);
}

static void d_RunControlPanel(Cpu *c) { RET(3, DI_OK); }
static void d_Initialize(Cpu *c) { RET(4, DI_OK); }
static void d_CreateEffect(Cpu *c) { W32(ARG(3), 0); RET(5, DIERR_DEVICENOTREG); }
static void d_EnumEffects(Cpu *c) { RET(4, DI_OK); }
static void d_GetEffectInfo(Cpu *c) { RET(3, DIERR_DEVICENOTREG); }
static void d_GetForceFeedbackState(Cpu *c) { RET(2, DIERR_DEVICENOTREG); }
static void d_SendForceFeedbackCommand(Cpu *c) { RET(2, DIERR_DEVICENOTREG); }
static void d_EnumCreatedEffectObjects(Cpu *c) { RET(4, DI_OK); }
static void d_Escape(Cpu *c) { RET(2, DIERR_DEVICENOTREG); }
static void d_Poll(Cpu *c) { RET(1, DI_OK); }
static void d_SendDeviceData(Cpu *c) { RET(5, DI_OK); }
static void d_EnumEffectsInFile(Cpu *c) { RET(5, DI_OK); }
static void d_WriteEffectToFile(Cpu *c) { RET(5, DI_OK); }
static void d_BuildActionMap(Cpu *c) { RET(4, DIERR_INVALIDPARAM); }
static void d_SetActionMap(Cpu *c) { RET(4, DIERR_INVALIDPARAM); }
static void d_GetImageInfo(Cpu *c) { RET(2, DIERR_INVALIDPARAM); }

/* ------------------------------------------------------------------ the DirectInput object */

static void di_QueryInterface(Cpu *c) {
    DInput *d = com_host(ARG(0));
    if (d) d->refs++;
    W32(ARG(2), ARG(0));
    RET(3, S_OK);
}

static void di_AddRef(Cpu *c) { DInput *d = com_host(ARG(0)); RET(1, d ? (uint32_t)++d->refs : 0); }
static void di_Release(Cpu *c) { DInput *d = com_host(ARG(0)); RET(1, d ? (uint32_t)(--d->refs < 0 ? 0 : d->refs) : 0); }

static uint32_t create_device(uint32_t guid, uint32_t out, int v8) {
    int kind;
    if (guid_eq(guid, GUID_SysKeyboard)) kind = DEV_KEYBOARD;
    else if (guid_eq(guid, GUID_SysMouse)) kind = DEV_MOUSE;
    else {
        log_event("dinput", "{\"create_device\":\"%08x\",\"supported\":false}", R32(guid));
        W32(out, 0);
        return DIERR_DEVICENOTREG;
    }
    DIDevice *d = calloc(1, sizeof *d);
    d->refs = 1;
    d->kind = kind;
    d->v8 = v8;
    d->last_x = g_input.mouse_x;
    d->last_y = g_input.mouse_y;
    d->obj = com_object(g_vt_dev, d);
    d->next = g_devices;
    g_devices = d;
    W32(out, d->obj);
    log_event("dinput", "{\"create_device\":\"%s\"}", kind == DEV_MOUSE ? "mouse" : "keyboard");
    return DI_OK;
}

static void di_CreateDevice(Cpu *c) {
    DInput *d = com_host(ARG(0));
    RET(4, create_device(ARG(1), ARG(2), d ? d->v8 : 0));
}

static void di_EnumDevices(Cpu *c) {
    uint32_t type = ARG(1), cb = ARG(2), ref = ARG(3);
    DInput *d = com_host(ARG(0));
    uint32_t inst = heap_alloc(600, 1);
    /* The mouse comes before the keyboard, as Windows lists them: games that number their
     * controllers from this list depend on the order. */
    static const int order[2] = { DEV_MOUSE, DEV_KEYBOARD };
    for (int k = 0; k < 2; k++) {
        int kind = order[k];
        uint32_t t = kind == DEV_MOUSE ? (d && d->v8 ? 2u : 2u) : (d && d->v8 ? 3u : 3u);
        uint32_t want = d && d->v8 ? type : (type & 0xff);
        if (want && want != 1 && want != t && !(d && !d->v8 && want == (kind == DEV_MOUSE ? 2u : 3u))) continue;
        W32(inst, 580);
        write_instance(inst, kind, 580);
        uint32_t args[2] = { inst, ref };
        if (guest_call(c, cb, 2, args) == 0) break;
    }
    heap_free(inst);
    RET(5, DI_OK);
}

static void di_GetDeviceStatus(Cpu *c) {
    RET(2, guid_eq(ARG(1), GUID_SysKeyboard) || guid_eq(ARG(1), GUID_SysMouse) ? DI_OK : DIERR_DEVICENOTREG);
}

static void di_RunControlPanel(Cpu *c) { RET(3, DI_OK); }
static void di_Initialize(Cpu *c) { RET(3, DI_OK); }
static void di_FindDevice(Cpu *c) { RET(4, DIERR_DEVICENOTREG); }
static void di_CreateDeviceEx(Cpu *c) { RET(5, create_device(ARG(1), ARG(3), 0)); }
static void di_EnumDevicesBySemantics(Cpu *c) { RET(6, DI_OK); }
static void di_ConfigureDevices(Cpu *c) { RET(5, DI_OK); }

#define M(f) { #f, f }

static void init_vtables(void) {
    if (g_vt_di) return;
    static const ComMethod di[] = {
        M(di_QueryInterface), M(di_AddRef), M(di_Release), M(di_CreateDevice), M(di_EnumDevices),
        M(di_GetDeviceStatus), M(di_RunControlPanel), M(di_Initialize), M(di_FindDevice), M(di_CreateDeviceEx),
    };
    g_vt_di = com_vtable("IDirectInput", di, (int)(sizeof di / sizeof di[0]));
    static const ComMethod di8[] = {
        M(di_QueryInterface), M(di_AddRef), M(di_Release), M(di_CreateDevice), M(di_EnumDevices),
        M(di_GetDeviceStatus), M(di_RunControlPanel), M(di_Initialize), M(di_FindDevice),
        M(di_EnumDevicesBySemantics), M(di_ConfigureDevices),
    };
    g_vt_di8 = com_vtable("IDirectInput8", di8, (int)(sizeof di8 / sizeof di8[0]));
    static const ComMethod dv[] = {
        M(d_QueryInterface), M(d_AddRef), M(d_Release), M(d_GetCapabilities), M(d_EnumObjects), M(d_GetProperty),
        M(d_SetProperty), M(d_Acquire), M(d_Unacquire), M(d_GetDeviceState), M(d_GetDeviceData), M(d_SetDataFormat),
        M(d_SetEventNotification), M(d_SetCooperativeLevel), M(d_GetObjectInfo), M(d_GetDeviceInfo),
        M(d_RunControlPanel), M(d_Initialize), M(d_CreateEffect), M(d_EnumEffects), M(d_GetEffectInfo),
        M(d_GetForceFeedbackState), M(d_SendForceFeedbackCommand), M(d_EnumCreatedEffectObjects), M(d_Escape),
        M(d_Poll), M(d_SendDeviceData), M(d_EnumEffectsInFile), M(d_WriteEffectToFile), M(d_BuildActionMap),
        M(d_SetActionMap), M(d_GetImageInfo),
    };
    g_vt_dev = com_vtable("IDirectInputDevice", dv, (int)(sizeof dv / sizeof dv[0]));
}

static uint32_t dinput_new(int v8) {
    init_vtables();
    DInput *d = calloc(1, sizeof *d);
    d->refs = 1;
    d->v8 = v8;
    d->obj = com_object(v8 ? g_vt_di8 : g_vt_di, d);
    return d->obj;
}

WINAPI_FN(DirectInputCreateA) { W32(ARG(2), dinput_new(0)); log_event("dinput", "{\"create\":%u}", ARG(1)); RET(4, DI_OK); }
WINAPI_FN(DirectInputCreateEx) { W32(ARG(3), dinput_new(0)); log_event("dinput", "{\"create\":%u}", ARG(1)); RET(5, DI_OK); }
WINAPI_FN(DirectInput8Create) { W32(ARG(3), dinput_new(1)); log_event("dinput", "{\"create\":8}"); RET(5, DI_OK); }

static uint32_t di_factory(Cpu *c, const uint8_t *clsid, const uint8_t *iid, uint32_t *out) {
    (void)c; (void)iid;
    uint8_t g8[16];
    guid_parse("25E609E4-B259-11CF-BFC7-444553540000", g8);
    *out = dinput_new(memcmp(clsid, g8, 16) == 0);
    return S_OK;
}

void dinput_register(void) {
    uint8_t clsid[16];
    guid_parse("25E609E0-B259-11CF-BFC7-444553540000", clsid);
    com_register_class(clsid, di_factory, "DirectInput");
    guid_parse("25E609E4-B259-11CF-BFC7-444553540000", clsid);
    com_register_class(clsid, di_factory, "DirectInput8");
}

TABLE(dinput_imports,
    IMPORT(DI, DirectInputCreateA), IMPORT(DI, DirectInputCreateEx), IMPORT(DI8, DirectInput8Create),
)
