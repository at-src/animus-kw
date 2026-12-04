/* DirectSound: the DirectSound object, sound buffers in guest memory, a mixer thread, and
 * position notifications. Formats: 8- and 16-bit PCM, mono or stereo, any rate. */
#include <math.h>
#include <pthread.h>
#include <time.h>

#include "audio.h"
#include "com.h"

#define DS "dsound.dll"

#define DS_OK 0u
#define DSERR_INVALIDPARAM 0x80070057u
#define DSERR_BUFFERLOST 0x88780096u
#define DSERR_NODRIVER 0x88780078u

#define DSBCAPS_PRIMARYBUFFER 0x1u
#define DSBCAPS_CTRLPOSITIONNOTIFY 0x100u
#define DSBPLAY_LOOPING 0x1u
#define DSBSTATUS_PLAYING 0x1u
#define DSBSTATUS_LOOPING 0x4u
#define DSBLOCK_FROMWRITECURSOR 0x1u
#define DSBLOCK_ENTIREBUFFER 0x2u

typedef struct Notify { uint32_t offset, event; } Notify;

typedef struct DSBuffer {
    int refs;
    uint32_t obj, notify_obj;
    uint32_t caps;
    uint32_t mem, size;          /* guest memory */
    int channels, bits, rate;
    int freq;                    /* playback frequency (SetFrequency), 0 = rate */
    int32_t volume, pan;         /* hundredths of a decibel */
    double pos;                  /* play cursor in bytes, fractional for resampling */
    int playing, looping;
    Notify notes[64];
    int note_count;
    int *mem_refs;               /* shared by duplicates of one buffer; NULL: this buffer's own */
    struct DSBuffer *next;
} DSBuffer;

typedef struct DSound {
    int refs;
    uint32_t obj;
    DSBuffer *primary;
} DSound;

static uint32_t g_vt_ds, g_vt_buf, g_vt_notify;
static DSBuffer *g_buffers;
static pthread_mutex_t g_mix = PTHREAD_MUTEX_INITIALIZER;
static int g_mixer_started;
static uint64_t g_frames_mixed;

void event_signal(uint32_t handle);   /* kernel32 */

/* ------------------------------------------------------------------ the mixer */

static float gain_of(int32_t volume_cb) {
    if (volume_cb <= -10000) return 0.0f;
    return powf(10.0f, (float)volume_cb / 2000.0f);
}

static float sample_at(DSBuffer *b, uint32_t frame, int ch) {
    uint32_t bytes = (uint32_t)(b->channels * b->bits / 8);
    uint32_t off = (frame * bytes) % b->size;
    if (b->channels == 1) ch = 0;
    if (b->bits == 8) return ((float)R8(b->mem + off + (uint32_t)ch) - 128.0f) / 128.0f;
    return (float)(int16_t)R16(b->mem + off + 2u * (uint32_t)ch) / 32768.0f;
}

static void fire_notes(DSBuffer *b, double from, double to) {
    for (int i = 0; i < b->note_count; i++) {
        double o = b->notes[i].offset;
        if (b->notes[i].offset == 0xffffffffu) continue;   /* DSBPN_OFFSETSTOP */
        if ((from <= o && o < to) || (to > b->size && o < to - b->size)) event_signal(b->notes[i].event);
    }
}

static void mix(float *out, int frames) {
    memset(out, 0, sizeof(float) * 2 * (size_t)frames);
    pthread_mutex_lock(&g_mix);
    for (DSBuffer *b = g_buffers; b; b = b->next) {
        if (!b->playing || (b->caps & DSBCAPS_PRIMARYBUFFER) || !b->size) continue;
        int frame_bytes = b->channels * b->bits / 8;
        if (frame_bytes <= 0) continue;
        double step = (double)(b->freq ? b->freq : b->rate) / AUDIO_RATE;
        float g = gain_of(b->volume);
        float gl = g * (b->pan > 0 ? gain_of(-b->pan) : 1.0f), gr = g * (b->pan < 0 ? gain_of(b->pan) : 1.0f);
        double start = b->pos;
        double frame = b->pos / frame_bytes;
        double total_frames = (double)b->size / frame_bytes;
        for (int i = 0; i < frames; i++) {
            if (frame >= total_frames) {
                if (!b->looping) { b->playing = 0; break; }
                frame -= total_frames;
            }
            uint32_t f = (uint32_t)frame;
            out[2 * i] += sample_at(b, f, 0) * gl;
            out[2 * i + 1] += sample_at(b, f, 1) * gr;
            frame += step;
        }
        if (frame >= total_frames && !b->looping) frame = total_frames, b->playing = 0;
        b->pos = fmod(frame * frame_bytes, (double)b->size + (b->looping ? 0 : 1));
        if (b->note_count) {
            double end = b->pos < start ? b->pos + b->size : b->pos;
            fire_notes(b, start, end);
            if (!b->playing) for (int k = 0; k < b->note_count; k++)
                if (b->notes[k].offset == 0xffffffffu) event_signal(b->notes[k].event);
        }
    }
    pthread_mutex_unlock(&g_mix);
    for (int i = 0; i < 2 * frames; i++) {
        if (out[i] > 1.0f) out[i] = 1.0f;
        if (out[i] < -1.0f) out[i] = -1.0f;
    }
}

static void *mixer_thread(void *arg) {
    (void)arg;
    float block[2 * 441];
    for (;;) {
        int room = host_audio_room();
        while (room >= 441) {
            mix(block, 441);
            host_audio_write(block, 441);
            g_frames_mixed += 441;
            room -= 441;
        }
        struct timespec ts = { 0, 5000000L };
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static void start_mixer(void) {
    if (g_mixer_started) return;
    g_mixer_started = 1;
    pthread_t t;
    pthread_create(&t, NULL, mixer_thread, NULL);
    pthread_detach(t);
}

/* ------------------------------------------------------------------ buffers */

static void read_format(DSBuffer *b, uint32_t wfx) {
    if (!wfx) { b->channels = 2; b->bits = 16; b->rate = 22050; return; }
    b->channels = R16(wfx + 2) ? R16(wfx + 2) : 1;
    b->rate = (int)R32(wfx + 4);
    b->bits = R16(wfx + 14) ? R16(wfx + 14) : 16;
}

static void write_format(DSBuffer *b, uint32_t wfx, uint32_t size) {
    if (!wfx || size < 16) return;
    W16(wfx, 1);
    W16(wfx + 2, (uint16_t)b->channels);
    W32(wfx + 4, (uint32_t)b->rate);
    W32(wfx + 8, (uint32_t)(b->rate * b->channels * b->bits / 8));
    W16(wfx + 12, (uint16_t)(b->channels * b->bits / 8));
    W16(wfx + 14, (uint16_t)b->bits);
    if (size >= 18) W16(wfx + 16, 0);
}

static DSBuffer *buf_of(uint32_t obj) { return com_host(obj); }

static void b_QueryInterface(Cpu *c) {
    DSBuffer *b = buf_of(ARG(0));
    if (b && guid_eq(ARG(1), "B0210783-89CD-11D0-AF08-00A0C925CD16")) {   /* IDirectSoundNotify */
        if (!b->notify_obj) b->notify_obj = com_object(g_vt_notify, b);
        b->refs++;
        W32(ARG(2), b->notify_obj);
        RET(3, S_OK);
    }
    if (guid_eq(ARG(1), "279AFA85-4981-11CE-A521-0020AF0BE560") ||      /* IDirectSoundBuffer */
        guid_eq(ARG(1), "6825A449-7524-4D82-920F-50E36AB3AB1E")) {      /* IDirectSoundBuffer8 */
        b->refs++;
        W32(ARG(2), ARG(0));
        RET(3, S_OK);
    }
    log_event("dsound", "{\"buffer_query_interface\":\"%08x\",\"supported\":false}", R32(ARG(1)));
    W32(ARG(2), 0);
    RET(3, E_NOINTERFACE);
}

static void b_AddRef(Cpu *c) { DSBuffer *b = buf_of(ARG(0)); RET(1, b ? (uint32_t)++b->refs : 0); }

static void b_Release(Cpu *c) {
    DSBuffer *b = buf_of(ARG(0));
    if (!b) RET(1, 0);
    if (--b->refs > 0) RET(1, (uint32_t)b->refs);
    pthread_mutex_lock(&g_mix);
    for (DSBuffer **p = &g_buffers; *p; p = &(*p)->next)
        if (*p == b) { *p = b->next; break; }
    pthread_mutex_unlock(&g_mix);
    if (b->mem_refs) {
        if (--*b->mem_refs == 0) { if (b->mem) heap_free(b->mem); free(b->mem_refs); }
    } else if (b->mem) heap_free(b->mem);
    com_object_free(b->obj);
    if (b->notify_obj) com_object_free(b->notify_obj);
    free(b);
    RET(1, 0);
}

static void b_GetCaps(Cpu *c) {
    DSBuffer *b = buf_of(ARG(0));
    uint32_t p = ARG(1);
    W32(p + 4, b ? b->caps : 0);
    W32(p + 8, b ? b->size : 0);
    W32(p + 12, 0);
    W32(p + 16, 0);
    RET(2, DS_OK);
}

static void b_GetCurrentPosition(Cpu *c) {
    DSBuffer *b = buf_of(ARG(0));
    if (!b) RET(3, DSERR_INVALIDPARAM);
    uint32_t play = b->size ? (uint32_t)b->pos % b->size : 0;
    uint32_t frame = (uint32_t)(b->channels * b->bits / 8);
    uint32_t ahead = (uint32_t)(b->rate / 100) * frame;    /* write cursor 10 ms ahead */
    if (ARG(1)) W32(ARG(1), play);
    if (ARG(2)) W32(ARG(2), b->size ? (play + ahead) % b->size : 0);
    RET(3, DS_OK);
}

static void b_GetFormat(Cpu *c) {
    DSBuffer *b = buf_of(ARG(0));
    if (b) write_format(b, ARG(1), ARG(2));
    if (ARG(3)) W32(ARG(3), 18);
    RET(4, DS_OK);
}

static void b_GetVolume(Cpu *c) { DSBuffer *b = buf_of(ARG(0)); W32(ARG(1), b ? (uint32_t)b->volume : 0); RET(2, DS_OK); }
static void b_GetPan(Cpu *c) { DSBuffer *b = buf_of(ARG(0)); W32(ARG(1), b ? (uint32_t)b->pan : 0); RET(2, DS_OK); }
static void b_GetFrequency(Cpu *c) { DSBuffer *b = buf_of(ARG(0)); W32(ARG(1), b ? (uint32_t)(b->freq ? b->freq : b->rate) : 0); RET(2, DS_OK); }

static void b_GetStatus(Cpu *c) {
    DSBuffer *b = buf_of(ARG(0));
    W32(ARG(1), b && b->playing ? DSBSTATUS_PLAYING | (b->looping ? DSBSTATUS_LOOPING : 0) : 0);
    RET(2, DS_OK);
}

static void b_Initialize(Cpu *c) { RET(3, DS_OK); }

static void b_Lock(Cpu *c) {
    DSBuffer *b = buf_of(ARG(0));
    if (!b || !b->size) {
        /* the primary buffer has no memory of its own */
        if (ARG(3)) W32(ARG(3), 0);
        if (ARG(4)) W32(ARG(4), 0);
        if (ARG(5)) W32(ARG(5), 0);
        if (ARG(6)) W32(ARG(6), 0);
        RET(8, b ? DS_OK : DSERR_INVALIDPARAM);
    }
    uint32_t off = ARG(1), bytes = ARG(2), flags = ARG(7);
    if (flags & DSBLOCK_FROMWRITECURSOR) off = (uint32_t)b->pos % b->size;
    if (flags & DSBLOCK_ENTIREBUFFER) { off = 0; bytes = b->size; }
    off %= b->size;
    if (bytes > b->size) bytes = b->size;
    uint32_t first = bytes <= b->size - off ? bytes : b->size - off;
    W32(ARG(3), b->mem + off);
    W32(ARG(4), first);
    if (ARG(5)) W32(ARG(5), bytes > first ? b->mem : 0);
    if (ARG(6)) W32(ARG(6), bytes > first ? bytes - first : 0);
    RET(8, DS_OK);
}

static void b_Play(Cpu *c) {
    DSBuffer *b = buf_of(ARG(0));
    if (!b) RET(4, DSERR_INVALIDPARAM);
    pthread_mutex_lock(&g_mix);
    b->playing = 1;
    b->looping = (ARG(3) & DSBPLAY_LOOPING) != 0;
    pthread_mutex_unlock(&g_mix);
    start_mixer();
    RET(4, DS_OK);
}

static void b_SetCurrentPosition(Cpu *c) {
    DSBuffer *b = buf_of(ARG(0));
    if (b && b->size) { pthread_mutex_lock(&g_mix); b->pos = ARG(1) % b->size; pthread_mutex_unlock(&g_mix); }
    RET(2, DS_OK);
}

static void b_SetFormat(Cpu *c) {
    DSBuffer *b = buf_of(ARG(0));
    if (b) read_format(b, ARG(1));
    RET(2, DS_OK);
}

static void b_SetVolume(Cpu *c) { DSBuffer *b = buf_of(ARG(0)); if (b) b->volume = (int32_t)ARG(1); RET(2, DS_OK); }
static void b_SetPan(Cpu *c) { DSBuffer *b = buf_of(ARG(0)); if (b) b->pan = (int32_t)ARG(1); RET(2, DS_OK); }
static void b_SetFrequency(Cpu *c) { DSBuffer *b = buf_of(ARG(0)); if (b) b->freq = (int)ARG(1); RET(2, DS_OK); }

static void b_Stop(Cpu *c) {
    DSBuffer *b = buf_of(ARG(0));
    if (b) {
        pthread_mutex_lock(&g_mix);
        b->playing = 0;
        pthread_mutex_unlock(&g_mix);
        for (int i = 0; i < b->note_count; i++)
            if (b->notes[i].offset == 0xffffffffu) event_signal(b->notes[i].event);
    }
    RET(1, DS_OK);
}

static void b_Unlock(Cpu *c) { RET(5, DS_OK); }
static void b_Restore(Cpu *c) { RET(1, DS_OK); }
static void b_SetFX(Cpu *c) { RET(4, E_NOTIMPL); }
static void b_AcquireResources(Cpu *c) { RET(4, DS_OK); }
static void b_GetObjectInPath(Cpu *c) { RET(5, E_NOTIMPL); }

static void n_QueryInterface(Cpu *c) { W32(ARG(2), 0); RET(3, E_NOINTERFACE); }
static void n_AddRef(Cpu *c) { DSBuffer *b = buf_of(ARG(0)); RET(1, b ? (uint32_t)++b->refs : 0); }
static void n_Release(Cpu *c) { DSBuffer *b = buf_of(ARG(0)); RET(1, b ? (uint32_t)--b->refs : 0); }

static void n_SetNotificationPositions(Cpu *c) {
    DSBuffer *b = buf_of(ARG(0));
    if (!b) RET(3, DSERR_INVALIDPARAM);
    uint32_t n = ARG(1), p = ARG(2);
    b->note_count = 0;
    for (uint32_t i = 0; i < n && i < 64; i++) {
        b->notes[i].offset = R32(p + 8 * i);
        b->notes[i].event = R32(p + 8 * i + 4);
        b->note_count++;
    }
    RET(3, DS_OK);
}

/* ------------------------------------------------------------------ the DirectSound object */

static void ds_QueryInterface(Cpu *c) {
    if (guid_eq(ARG(1), "279AFA83-4981-11CE-A521-0020AF0BE560") ||      /* IDirectSound */
        guid_eq(ARG(1), "C50A7E93-F395-4834-9EF6-7FA99DE50966") ||      /* IDirectSound8 */
        guid_eq(ARG(1), "00000000-0000-0000-C000-000000000046")) {
        DSound *d = com_host(ARG(0));
        if (d) d->refs++;
        W32(ARG(2), ARG(0));
        RET(3, S_OK);
    }
    W32(ARG(2), 0);
    RET(3, E_NOINTERFACE);
}

static void ds_AddRef(Cpu *c) { DSound *d = com_host(ARG(0)); RET(1, d ? (uint32_t)++d->refs : 0); }
static void ds_Release(Cpu *c) { DSound *d = com_host(ARG(0)); RET(1, d ? (uint32_t)(--d->refs < 0 ? 0 : d->refs) : 0); }

static DSBuffer *buffer_new(uint32_t caps, uint32_t size, uint32_t wfx) {
    DSBuffer *b = calloc(1, sizeof *b);
    b->refs = 1;
    b->caps = caps;
    read_format(b, wfx);
    if (!(caps & DSBCAPS_PRIMARYBUFFER)) {
        b->size = size;
        b->mem = heap_alloc(size ? size : 4, 1);
        if (b->bits == 8) memset(HP(b->mem), 0x80, size);
    }
    b->obj = com_object(g_vt_buf, b);
    pthread_mutex_lock(&g_mix);
    b->next = g_buffers;
    g_buffers = b;
    pthread_mutex_unlock(&g_mix);
    return b;
}

static void ds_CreateSoundBuffer(Cpu *c) {
    uint32_t desc = ARG(1), out = ARG(2);
    uint32_t caps = R32(desc + 4), size = R32(desc + 8), wfx = R32(desc + 16);
    DSBuffer *b = buffer_new(caps, size, wfx);
    log_event("dsound", "{\"create_buffer\":%u,\"caps\":%u,\"format\":[%d,%d,%d]}", size, caps, b->channels, b->bits,
              b->rate);
    W32(out, b->obj);
    RET(4, DS_OK);
}

static void ds_GetCaps(Cpu *c) {
    uint32_t p = ARG(1), size = R32(p) ? R32(p) : 96;
    memset(HP(p + 4), 0, size - 4);
    W32(p + 4, 0x0f00u | 0x1u | 0x400u);    /* continuous rate, primary/secondary 8/16/mono/stereo, certified */
    W32(p + 8, 100);
    W32(p + 12, 100000);
    W32(p + 16, 1);
    W32(p + 20, 64);                         /* dwMaxHwMixingAllBuffers */
    RET(2, DS_OK);
}

static void ds_DuplicateSoundBuffer(Cpu *c) {
    DSBuffer *src = buf_of(ARG(1));
    if (!src) RET(3, DSERR_INVALIDPARAM);
    DSBuffer *b = calloc(1, sizeof *b);
    *b = *src;
    b->refs = 1;
    b->pos = 0;
    b->playing = 0;
    b->note_count = 0;
    b->notify_obj = 0;
    /* A duplicate plays the same sound data, so writes to either buffer reach both. */
    if (!src->mem_refs) { src->mem_refs = malloc(sizeof *src->mem_refs); *src->mem_refs = 1; }
    ++*src->mem_refs;
    b->mem_refs = src->mem_refs;
    b->obj = com_object(g_vt_buf, b);
    pthread_mutex_lock(&g_mix);
    b->next = g_buffers;
    g_buffers = b;
    pthread_mutex_unlock(&g_mix);
    W32(ARG(2), b->obj);
    RET(3, DS_OK);
}

static void ds_SetCooperativeLevel(Cpu *c) { RET(3, DS_OK); }
static void ds_Compact(Cpu *c) { RET(1, DS_OK); }
static void ds_GetSpeakerConfig(Cpu *c) { W32(ARG(1), 4); RET(2, DS_OK); }   /* DSSPEAKER_STEREO */
static void ds_SetSpeakerConfig(Cpu *c) { RET(2, DS_OK); }
static void ds_Initialize(Cpu *c) { RET(2, DS_OK); }
static void ds_VerifyCertification(Cpu *c) { W32(ARG(1), 0); RET(2, DS_OK); }

#define M(f) { #f, f }

static void init_vtables(void) {
    if (g_vt_ds) return;
    static const ComMethod ds[] = {
        M(ds_QueryInterface), M(ds_AddRef), M(ds_Release), M(ds_CreateSoundBuffer), M(ds_GetCaps),
        M(ds_DuplicateSoundBuffer), M(ds_SetCooperativeLevel), M(ds_Compact), M(ds_GetSpeakerConfig),
        M(ds_SetSpeakerConfig), M(ds_Initialize), M(ds_VerifyCertification),
    };
    g_vt_ds = com_vtable("IDirectSound", ds, (int)(sizeof ds / sizeof ds[0]));
    static const ComMethod bf[] = {
        M(b_QueryInterface), M(b_AddRef), M(b_Release), M(b_GetCaps), M(b_GetCurrentPosition), M(b_GetFormat),
        M(b_GetVolume), M(b_GetPan), M(b_GetFrequency), M(b_GetStatus), M(b_Initialize), M(b_Lock), M(b_Play),
        M(b_SetCurrentPosition), M(b_SetFormat), M(b_SetVolume), M(b_SetPan), M(b_SetFrequency), M(b_Stop),
        M(b_Unlock), M(b_Restore), M(b_SetFX), M(b_AcquireResources), M(b_GetObjectInPath),
    };
    g_vt_buf = com_vtable("IDirectSoundBuffer", bf, (int)(sizeof bf / sizeof bf[0]));
    static const ComMethod nt[] = { M(n_QueryInterface), M(n_AddRef), M(n_Release), M(n_SetNotificationPositions) };
    g_vt_notify = com_vtable("IDirectSoundNotify", nt, 4);
}

static uint32_t dsound_new(void) {
    init_vtables();
    DSound *d = calloc(1, sizeof *d);
    d->refs = 1;
    d->obj = com_object(g_vt_ds, d);
    return d->obj;
}

WINAPI_FN(DirectSoundCreate) {
    W32(ARG(1), dsound_new());
    log_event("dsound", "{\"create\":1}");
    RET(3, DS_OK);
}

WINAPI_FN(DirectSoundCreate8) {
    W32(ARG(1), dsound_new());
    RET(3, DS_OK);
}

WINAPI_FN(DirectSoundEnumerateA) {
    static uint32_t desc, mod;
    if (!desc) { desc = guest_strdup("Primary Sound Driver"); mod = guest_strdup(""); }
    uint32_t args[4] = { 0, desc, mod, ARG(1) };
    guest_call(c, ARG(0), 4, args);
    RET(2, DS_OK);
}

WINAPI_FN(DirectSoundCaptureCreate) { W32(ARG(1), 0); RET(3, DSERR_NODRIVER); }

static uint32_t dsound_factory(Cpu *c, const uint8_t *clsid, const uint8_t *iid, uint32_t *out) {
    (void)c; (void)clsid; (void)iid;
    *out = dsound_new();
    return S_OK;
}

void dsound_register(void) {
    uint8_t clsid[16];
    guid_parse("47D4D946-62E8-11CF-93BC-444553540000", clsid);
    com_register_class(clsid, dsound_factory, "DirectSound");
    guid_parse("3901CC3F-84B5-4FA4-BA35-AA8172B8A09B", clsid);
    com_register_class(clsid, dsound_factory, "DirectSound8");
}

uint64_t dsound_frames_mixed(void) { return g_frames_mixed; }

TABLE(dsound_imports,
    IMPORT(DS, DirectSoundCreate), IMPORT(DS, DirectSoundCreate8), IMPORT(DS, DirectSoundEnumerateA),
    IMPORT(DS, DirectSoundCaptureCreate),
)
