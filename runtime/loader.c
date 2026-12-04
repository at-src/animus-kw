/* Loads PE images into guest memory and binds their imports to host functions. */
#include "win32.h"

#include <ctype.h>

#define MAX_IMAGES 32
#define MAX_TABLES 64

static LoadedImage g_images[MAX_IMAGES];
static int g_image_count;
static const ImportTable *g_tables[MAX_TABLES];
static int g_table_count;

/* Names of imports with no host implementation, one per stub thunk. */
#define MAX_STUBS 4096
static char g_stub_names[MAX_STUBS][96];
static uint32_t g_stub_thunks[MAX_STUBS];
static int g_stub_count;

void import_register_table(const ImportTable *t) {
    if (g_table_count < MAX_TABLES) g_tables[g_table_count++] = t;
}

static int name_eq(const char *a, const char *b) {
    for (; *a && *b; a++, b++)
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return 0;
    return *a == *b;
}

HostFn import_lookup(const char *dll, const char *name) {
    for (int t = 0; t < g_table_count; t++)
        for (uint32_t i = 0; i < g_tables[t]->count; i++) {
            const ImportDef *d = &g_tables[t]->defs[i];
            if (name_eq(d->dll, dll) && strcmp(d->name, name) == 0) return d->fn;
        }
    return NULL;
}

/* Every unimplemented import goes to this one host function; it finds its own name from the
 * thunk the call went through. */
extern uint32_t g_current_thunk;

static void stub_import(Cpu *c) {
    const char *name = thunk_name(g_current_thunk);
    runtime_fatal(c, "unimplemented-import", g_current_thunk, name ? name : "?");
}

/* Wraps a host function so its first call is logged. */
typedef struct { HostFn fn; const char *dll; const char *name; int called; } Traced;

static void bind_slot(uint32_t slot, const char *dll, const char *name, LoadedImage *img) {
    HostFn fn = import_lookup(dll, name);
    char full[96];
    snprintf(full, sizeof full, "%s!%s", dll, name);
    if (!fn) {
        img->imports_missing++;
        if (g_stub_count < MAX_STUBS) {
            snprintf(g_stub_names[g_stub_count], sizeof g_stub_names[0], "%s", full);
            g_stub_thunks[g_stub_count] = thunk_register(stub_import, g_stub_names[g_stub_count]);
            W32(slot, g_stub_thunks[g_stub_count]);
            g_stub_count++;
        }
        log_event("import", "{\"dll\":\"%s\",\"name\":\"%s\",\"implemented\":false}", jesc(dll), jesc(name));
        return;
    }
    char *kept = malloc(strlen(full) + 1);
    strcpy(kept, full);
    W32(slot, thunk_register(fn, kept));
}

/* Imports by ordinal from DLLs whose exports are known by number. */
static const char *ordinal_name(const char *dll, uint32_t ord) {
    static const struct { const char *dll; uint32_t ord; const char *name; } known[] = {
        {"dsound.dll", 1, "DirectSoundCreate"}, {"dsound.dll", 2, "DirectSoundEnumerateA"},
        {"dsound.dll", 3, "DirectSoundEnumerateW"}, {"dsound.dll", 6, "DllCanUnloadNow"},
        {"dsound.dll", 7, "DllGetClassObject"}, {"dsound.dll", 8, "DirectSoundCaptureCreate"},
        {"dsound.dll", 9, "DirectSoundCaptureEnumerateA"}, {"dsound.dll", 11, "GetDeviceID"},
        {"dsound.dll", 12, "DirectSoundFullDuplexCreate"}, {"dsound.dll", 13, "DirectSoundCreate8"},
        {"dplayx.dll", 1, "DirectPlayCreate"}, {"dplayx.dll", 2, "DirectPlayEnumerateA"},
        {"dplayx.dll", 3, "DirectPlayEnumerateW"}, {"dplayx.dll", 4, "DirectPlayLobbyCreateA"},
        {"dplayx.dll", 5, "DirectPlayLobbyCreateW"}, {"dplayx.dll", 9, "DirectPlayEnumerate"},
        {"wsock32.dll", 1, "accept"}, {"wsock32.dll", 2, "bind"}, {"wsock32.dll", 3, "closesocket"},
        {"wsock32.dll", 4, "connect"}, {"wsock32.dll", 9, "htons"}, {"wsock32.dll", 11, "inet_addr"},
        {"wsock32.dll", 13, "listen"}, {"wsock32.dll", 16, "recv"}, {"wsock32.dll", 19, "send"},
        {"wsock32.dll", 23, "socket"}, {"wsock32.dll", 51, "gethostbyaddr"}, {"wsock32.dll", 52, "gethostbyname"}, {"wsock32.dll", 57, "gethostname"},
        {"wsock32.dll", 111, "WSAGetLastError"}, {"wsock32.dll", 115, "WSAStartup"}, {"wsock32.dll", 116, "WSACleanup"},
    };
    for (size_t i = 0; i < sizeof known / sizeof known[0]; i++)
        if (known[i].ord == ord && strcmp(known[i].dll, dll) == 0) return known[i].name;
    return NULL;
}

static uint32_t rd32(const uint8_t *p) { return (uint32_t)p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
static uint16_t rd16(const uint8_t *p) { return (uint16_t)(p[0] | p[1] << 8); }

static void lower_copy(char *dst, const char *src, size_t n) {
    size_t i = 0;
    for (; src[i] && i + 1 < n; i++) dst[i] = (char)tolower((unsigned char)src[i]);
    dst[i] = 0;
}

static int range_free(uint32_t lo, uint32_t size) {
    if (lo + size > GUEST_IMAGES_HI || lo + size < lo) return 0;
    for (int i = 0; i < g_image_count; i++) {
        uint32_t a = g_images[i].base, b = a + ((g_images[i].size + 0xffffu) & ~0xffffu);
        if (lo < b && lo + size > a) return 0;
    }
    return 1;
}

/* Where a DLL goes: the base it was translated at, else its preferred base if free, else
 * the first free 64 KB-aligned range above GUEST_DLLS_LO. */
#define GUEST_DLLS_LO 0x10000000u
static uint32_t dll_base(const char *name, uint32_t preferred, uint32_t size) {
    for (const GuestImageBase *g = g_guest_image_bases; g->name; g++)
        if (strcmp(g->name, name) == 0) return g->base;
    if (range_free(preferred, size)) return preferred;
    for (uint32_t b = GUEST_DLLS_LO; b < GUEST_IMAGES_HI; b += 0x10000u)
        if (range_free(b, size)) return b;
    return preferred;
}

int image_load(const char *host_path, LoadedImage *out) {
    FILE *f = fopen(host_path, "rb");
    if (!f) {
        log_event("loader", "{\"error\":\"cannot open\",\"path\":\"%s\"}", jesc(host_path));
        return -1;
    }
    fseek(f, 0, SEEK_END);
    long len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *file = malloc((size_t)len);
    if (!file || fread(file, 1, (size_t)len, f) != (size_t)len) {
        fclose(f);
        free(file);
        return -1;
    }
    fclose(f);
    if (len < 0x40 || file[0] != 'M' || file[1] != 'Z') { free(file); return -1; }
    uint32_t nt = rd32(file + 0x3c);
    if (nt + 0xf8 > (uint32_t)len || memcmp(file + nt, "PE\0\0", 4) != 0) { free(file); return -1; }
    const uint8_t *coff = file + nt + 4;
    uint16_t nsec = rd16(coff + 2);
    uint16_t optsz = rd16(coff + 16);
    uint16_t chars = rd16(coff + 18);
    const uint8_t *opt = coff + 20;
    if (rd16(opt) != 0x10b) { free(file); return -1; }

    LoadedImage img;
    memset(&img, 0, sizeof img);
    const char *slash = strrchr(host_path, '/');
    const char *bslash = strrchr(host_path, '\\');
    const char *base_name = slash > bslash ? slash + 1 : bslash ? bslash + 1 : host_path;
    lower_copy(img.name, base_name, sizeof img.name);
    uint32_t preferred = rd32(opt + 28);
    img.size = rd32(opt + 56);
    img.is_dll = (chars & 0x2000) != 0;
    img.base = img.is_dll ? dll_base(img.name, preferred, img.size) : preferred;
    img.entry = rd32(opt + 16) ? img.base + rd32(opt + 16) : 0;
    uint32_t headers = rd32(opt + 60);
    uint32_t imp = rd32(opt + 96 + 8);   /* read now: `opt` points into `file`, freed below */
    uint32_t rel_rva = rd32(opt + 96 + 5 * 8), rel_size = rd32(opt + 96 + 5 * 8 + 4);
    uint32_t opt_off = (uint32_t)(opt - file);
    if (img.base + img.size > GUEST_IMAGES_HI) {
        log_event("loader", "{\"error\":\"image above the image area\",\"base\":%u}", img.base);
        free(file);
        return -1;
    }
    memset(HP(img.base), 0, img.size);
    memcpy(HP(img.base), file, headers < (uint32_t)len ? headers : (uint32_t)len);
    const uint8_t *sec = opt + optsz;
    for (int i = 0; i < nsec; i++, sec += 40) {
        uint32_t va = rd32(sec + 12), raw = rd32(sec + 16), ptr = rd32(sec + 20);
        if (ptr + raw > (uint32_t)len) raw = ptr < (uint32_t)len ? (uint32_t)len - ptr : 0;
        if (raw) memcpy(HP(img.base + va), file + ptr, raw);
    }
    free(file);

    if (img.base != preferred) {
        /* Moved: add the difference to every 32-bit absolute address, and record the base. */
        uint32_t delta = img.base - preferred;
        W32(img.base + opt_off + 28, img.base);
        for (uint32_t blk = img.base + rel_rva, end = blk + rel_size; rel_rva && blk + 8 <= end;) {
            uint32_t page = R32(blk), bsize = R32(blk + 4);
            if (bsize < 8) break;
            for (uint32_t k = 8; k + 2 <= bsize; k += 2) {
                uint16_t e = R16(blk + k);
                if ((e >> 12) == 3) {
                    uint32_t at = img.base + page + (e & 0xfffu);
                    W32(at, R32(at) + delta);
                }
            }
            blk += bsize;
        }
        log_event("loader", "{\"image\":\"%s\",\"moved_from\":%u,\"to\":%u}", jesc(img.name), preferred, img.base);
    }

    /* Imports: descriptors of 20 bytes, each with a lookup table and the IAT. */
    if (imp) {
        for (uint32_t d = img.base + imp; R32(d + 12); d += 20) {
            char dll[64];
            lower_copy(dll, GSTR(img.base + R32(d + 12)), sizeof dll);
            uint32_t lookup = R32(d) ? R32(d) : R32(d + 16);
            uint32_t iat = R32(d + 16);
            for (uint32_t k = 0;; k++) {
                uint32_t v = R32(img.base + lookup + 4 * k);
                if (!v) break;
                char name[64];
                if (v & 0x80000000u) {
                    const char *known = ordinal_name(dll, v & 0xffff);
                    if (known) snprintf(name, sizeof name, "%s", known);
                    else snprintf(name, sizeof name, "#%u", v & 0xffff);
                }
                else snprintf(name, sizeof name, "%s", GSTR(img.base + v + 2));
                img.imports_total++;
                bind_slot(img.base + iat + 4 * k, dll, name, &img);
            }
        }
    }
    if (g_image_count < MAX_IMAGES) g_images[g_image_count++] = img;
    else log_event("loader", "{\"image_table_full\":\"%s\",\"max\":%d}", jesc(img.name), MAX_IMAGES);
    if (out) *out = img;
    log_event("loader", "{\"image\":\"%s\",\"base\":%u,\"imports\":%u,\"missing\":%u}",
              jesc(img.name), img.base, img.imports_total, img.imports_missing);
    return 0;
}

const LoadedImage *image_main(void) {
    for (int i = 0; i < g_image_count; i++)
        if (!g_images[i].is_dll) return &g_images[i];
    return g_image_count ? &g_images[0] : NULL;
}

const LoadedImage *image_find(const char *name) {
    char want[260];
    const char *slash = strrchr(name, '\\');
    lower_copy(want, slash ? slash + 1 : name, sizeof want);
    if (!strchr(want, '.')) strncat(want, ".dll", sizeof want - strlen(want) - 1);
    for (int i = 0; i < g_image_count; i++)
        if (strcmp(g_images[i].name, want) == 0) return &g_images[i];
    return NULL;
}

const LoadedImage *image_by_base(uint32_t base) {
    for (int i = 0; i < g_image_count; i++)
        if (g_images[i].base == base) return &g_images[i];
    return NULL;
}

uint32_t image_proc_address(const LoadedImage *img, const char *name) {
    uint32_t nt = img->base + R32(img->base + 0x3c);
    uint32_t exp_rva = R32(nt + 24 + 96);
    if (!exp_rva) return 0;
    uint32_t e = img->base + exp_rva;
    uint32_t nnames = R32(e + 24), funcs = img->base + R32(e + 28);
    uint32_t names = img->base + R32(e + 32), ords = img->base + R32(e + 36);
    if ((uintptr_t)name < 0x10000) {
        uint32_t idx = (uint32_t)(uintptr_t)name - R32(e + 16);
        return idx < R32(e + 20) ? img->base + R32(funcs + 4 * idx) : 0;
    }
    for (uint32_t i = 0; i < nnames; i++)
        if (strcmp(GSTR(img->base + R32(names + 4 * i)), name) == 0)
            return img->base + R32(funcs + 4 * R16(ords + 2 * i));
    return 0;
}
