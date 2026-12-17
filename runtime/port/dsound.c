/* DirectSound for the portable runtime: the game's sound buffers live in guest memory (it
 * writes them after Lock), and a small mixer on SDL's audio device plays them with their
 * volume, pan, frequency and looping. The Steam wrapper looks DirectSoundCreate8 up by name. */
#include "port.h"
#include <math.h>

#define METHOD(name, n) static u32 name##_(CPU *c); static void LIFTED name(CPU *c) { u32 r_ = name##_(c); HLE_RET(r_, n); } static u32 name##_(CPU *c)
#define RET(v, n) do { HLE_RET((v), (n)); return; } while (0)

enum { DS_OK = 0, E_NOINTERFACE = 0x80004002u, DSERR_INVALIDPARAM = 0x80070057u, DSERR_BADFORMAT = 0x88780064u,
       DSERR_OUTOFMEMORY = 0x8007000Eu, DSERR_NODRIVER = 0x88780078u, E_NOTIMPL = 0x80004001u };
enum { G_IDS = 0x279AFA83, G_IDS8 = 0xC50A7E93, G_IDSB = 0x279AFA85, G_IDSB8 = 0x6825A449, G_UNK = 0 };
#define MIX_RATE 44100

typedef struct {
    u32 g, ref;
    int primary, alive;
    u32 data, bytes;              /* guest memory */
    int chans, bits, rate, align;
    u32 flags;
    s32 volume, pan;
    u32 freq;
    double pos;                   /* in frames */
    int playing, looping;
    float gl, gr;                 /* gains from volume and pan */
} Buf;
#define MAXBUF 512
static Buf *g_buf[MAXBUF];
static int g_nbuf;
static SDL_Mutex *g_mix_lock;
static SDL_AudioStream *g_out;
static u32 vt_ds, vt_dsb, g_ds;

static void gains(Buf *b) {
    double v = b->volume <= -10000 ? 0 : pow(10.0, b->volume / 2000.0);
    double l = b->pan > 0 ? pow(10.0, -b->pan / 2000.0) : 1, r = b->pan < 0 ? pow(10.0, b->pan / 2000.0) : 1;
    b->gl = (float)(v * l); b->gr = (float)(v * r);
}
static inline float sample(Buf *b, u32 frame, int ch) {
    u32 off = frame * (u32)b->align + (u32)(b->chans > 1 ? ch : 0) * (u32)(b->bits / 8);
    if (b->bits == 16) return (s16)RD16(b->data + off) / 32768.0f;
    return ((int)RD8(b->data + off) - 128) / 128.0f;
}
static void SDLCALL mix(void *ud, SDL_AudioStream *s, int need, int total) {
    (void)ud; (void)total;
    int frames = need / 8;
    if (frames <= 0) return;
    static float *out; static int cap;
    if (frames > cap) { free(out); out = malloc(sizeof(float) * 2 * frames); cap = frames; }
    memset(out, 0, sizeof(float) * 2 * frames);
    SDL_LockMutex(g_mix_lock);
    for (int k = 0; k < g_nbuf; k++) {
        Buf *b = g_buf[k];
        if (!b || !b->alive || !b->playing || b->primary || !b->bytes) continue;
        u32 nfr = b->bytes / (u32)b->align;
        if (!nfr) continue;
        double step = (double)b->freq / MIX_RATE;
        for (int i = 0; i < frames; i++) {
            if (b->pos >= nfr) {
                if (b->looping) b->pos = fmod(b->pos, nfr);
                else { b->playing = 0; b->pos = 0; break; }
            }
            u32 f0 = (u32)b->pos, f1 = f0 + 1 < nfr ? f0 + 1 : (b->looping ? 0 : f0);
            float t = (float)(b->pos - f0);
            float l = sample(b, f0, 0) * (1 - t) + sample(b, f1, 0) * t;
            float r = b->chans > 1 ? sample(b, f0, 1) * (1 - t) + sample(b, f1, 1) * t : l;
            out[2 * i] += l * b->gl;
            out[2 * i + 1] += r * b->gr;
            b->pos += step;
        }
    }
    SDL_UnlockMutex(g_mix_lock);
    for (int i = 0; i < 2 * frames; i++) out[i] = out[i] > 1 ? 1 : out[i] < -1 ? -1 : out[i];
    SDL_PutAudioStreamData(s, out, frames * 8);
}

static Buf *B(u32 i) {
    if (!i || RD32(i) != vt_dsb) return NULL;
    u32 k = RD32(i + 4);
    return k < (u32)g_nbuf && g_buf[k] && g_buf[k]->alive ? g_buf[k] : NULL;
}
static Buf *buf_new(void) {
    int k = -1;
    for (int j = 0; j < g_nbuf; j++) if (!g_buf[j]) { k = j; break; }
    if (k < 0) { if (g_nbuf >= MAXBUF) return NULL; k = g_nbuf++; }
    Buf *b = calloc(1, sizeof *b);
    b->ref = 1; b->alive = 1;
    b->g = gheap_alloc(8, 1);
    WR32(b->g, vt_dsb); WR32(b->g + 4, (u32)k);
    g_buf[k] = b;
    return b;
}

/* ============================================================ IDirectSoundBuffer */
METHOD(b_QueryInterface, 3) {
    Buf *b = B(ARG(0));
    u32 g = RD32(ARG(1));
    if (b && (g == G_IDSB || g == G_IDSB8 || g == G_UNK)) { b->ref++; WR32(ARG(2), ARG(0)); return DS_OK; }
    WR32(ARG(2), 0);
    return E_NOINTERFACE;
}
METHOD(b_AddRef, 1) { Buf *b = B(ARG(0)); return b ? ++b->ref : 0; }
METHOD(b_Release, 1) {
    Buf *b = B(ARG(0));
    if (!b) return 0;
    if (b->ref > 1) return --b->ref;
    SDL_LockMutex(g_mix_lock);
    b->alive = 0; b->playing = 0;
    g_buf[RD32(b->g + 4)] = NULL;
    SDL_UnlockMutex(g_mix_lock);
    WR32(b->g, 0);
    free(b);   /* the data may be shared with duplicates: it stays */
    return 0;
}
METHOD(b_GetCaps, 2) {
    Buf *b = B(ARG(0));
    u32 p = ARG(1);
    WR32(p + 4, b->flags | 8); WR32(p + 8, b->bytes); WR32(p + 12, 0); WR32(p + 16, 0);
    return DS_OK;
}
METHOD(b_GetCurrentPosition, 3) {
    Buf *b = B(ARG(0));
    SDL_LockMutex(g_mix_lock);
    u32 play = b->primary ? 0 : (u32)b->pos * (u32)b->align;
    SDL_UnlockMutex(g_mix_lock);
    u32 lead = (u32)b->align * (b->freq / 50);   /* the write cursor: ~20 ms ahead */
    if (ARG(1)) WR32(ARG(1), play);
    if (ARG(2)) WR32(ARG(2), b->bytes ? (play + lead) % b->bytes : 0);
    return DS_OK;
}
METHOD(b_GetFormat, 4) {
    Buf *b = B(ARG(0));
    u32 w = ARG(1), n = ARG(2);
    if (ARG(3)) WR32(ARG(3), 18);
    if (w && n >= 16) {
        WR16(w, 1); WR16(w + 2, (u16)b->chans); WR32(w + 4, (u32)b->rate); WR32(w + 8, (u32)(b->rate * b->align));
        WR16(w + 12, (u16)b->align); WR16(w + 14, (u16)b->bits);
        if (n >= 18) WR16(w + 16, 0);
    }
    return DS_OK;
}
METHOD(b_GetVolume, 2) { WR32(ARG(1), (u32)B(ARG(0))->volume); return DS_OK; }
METHOD(b_GetPan, 2) { WR32(ARG(1), (u32)B(ARG(0))->pan); return DS_OK; }
METHOD(b_GetFrequency, 2) { WR32(ARG(1), B(ARG(0))->freq); return DS_OK; }
METHOD(b_GetStatus, 2) { Buf *b = B(ARG(0)); WR32(ARG(1), b && b->playing ? (b->looping ? 5u : 1u) : 0u); return DS_OK; }
METHOD(b_Initialize, 3) { return DS_OK; }
METHOD(b_Lock, 8) {
    Buf *b = B(ARG(0));
    u32 off = ARG(1), n = ARG(2), p1 = ARG(3), n1 = ARG(4), p2 = ARG(5), n2 = ARG(6), fl = ARG(7);
    if (!b || !b->bytes) return DSERR_INVALIDPARAM;
    if (fl & 2) { off = 0; n = b->bytes; }
    if (fl & 1) off = ((u32)b->pos * (u32)b->align) % b->bytes;
    off %= b->bytes;
    if (n > b->bytes) n = b->bytes;
    u32 first = off + n > b->bytes ? b->bytes - off : n;
    WR32(p1, b->data + off); WR32(n1, first);
    if (p2) WR32(p2, n > first ? b->data : 0);
    if (n2) WR32(n2, n - first);
    return DS_OK;
}
METHOD(b_Play, 4) {
    Buf *b = B(ARG(0));
    if (!b) return DSERR_INVALIDPARAM;
    SDL_LockMutex(g_mix_lock);
    b->playing = 1; b->looping = ARG(3) & 1;
    SDL_UnlockMutex(g_mix_lock);
    static int n;
    if (n++ < 20) rt_log("dsound: play buffer %u (%u bytes, %d Hz %d-bit %d ch, volume %d)%s", RD32(b->g + 4), b->bytes, b->rate, b->bits, b->chans, b->volume, b->looping ? " looping" : "");
    return DS_OK;
}
METHOD(b_SetCurrentPosition, 2) {
    Buf *b = B(ARG(0));
    SDL_LockMutex(g_mix_lock);
    if (b && b->align) b->pos = (double)(ARG(1) / (u32)b->align);
    SDL_UnlockMutex(g_mix_lock);
    return DS_OK;
}
METHOD(b_SetFormat, 2) {
    Buf *b = B(ARG(0));
    u32 w = ARG(1);
    if (b && w) { b->chans = RD16(w + 2); b->rate = (int)RD32(w + 4); b->bits = RD16(w + 14); b->align = RD16(w + 12); b->freq = (u32)b->rate; }
    return DS_OK;
}
METHOD(b_SetVolume, 2) { Buf *b = B(ARG(0)); SDL_LockMutex(g_mix_lock); b->volume = (s32)ARG(1); gains(b); SDL_UnlockMutex(g_mix_lock); return DS_OK; }
METHOD(b_SetPan, 2) { Buf *b = B(ARG(0)); SDL_LockMutex(g_mix_lock); b->pan = (s32)ARG(1); gains(b); SDL_UnlockMutex(g_mix_lock); return DS_OK; }
METHOD(b_SetFrequency, 2) { Buf *b = B(ARG(0)); b->freq = ARG(1) ? ARG(1) : (u32)b->rate; return DS_OK; }
METHOD(b_Stop, 1) { Buf *b = B(ARG(0)); SDL_LockMutex(g_mix_lock); if (b) b->playing = 0; SDL_UnlockMutex(g_mix_lock); return DS_OK; }
METHOD(b_Unlock, 5) { return DS_OK; }
METHOD(b_Restore, 1) { return DS_OK; }
METHOD(b_SetFX, 4) { return E_NOTIMPL; }
METHOD(b_AcquireResources, 4) { return DS_OK; }
METHOD(b_GetObjectInPath, 5) { return E_NOINTERFACE; }

/* ============================================================ IDirectSound8 */
METHOD(ds_QueryInterface, 3) {
    u32 g = RD32(ARG(1));
    if (g == G_IDS || g == G_IDS8 || g == G_UNK) { WR32(ARG(2), ARG(0)); return DS_OK; }
    WR32(ARG(2), 0);
    return E_NOINTERFACE;
}
METHOD(ds_AddRef, 1) { return 2; }
METHOD(ds_Release, 1) { return 1; }   /* one device for the whole run */
METHOD(ds_CreateSoundBuffer, 4) {
    u32 d = ARG(1), out = ARG(2);
    if (!d || !out) return DSERR_INVALIDPARAM;
    u32 fl = RD32(d + 4), bytes = RD32(d + 8), w = RD32(d + 16);
    SDL_LockMutex(g_mix_lock);
    Buf *b = buf_new();
    SDL_UnlockMutex(g_mix_lock);
    if (!b) return DSERR_OUTOFMEMORY;
    b->flags = fl;
    b->primary = fl & 1;
    b->chans = 2; b->bits = 16; b->rate = 22050;
    if (w) { b->chans = RD16(w + 2); b->rate = (int)RD32(w + 4); b->bits = RD16(w + 14); }
    if (b->chans < 1) b->chans = 1;
    if (b->bits != 8 && b->bits != 16) { rt_log("dsound: %d-bit buffers are not supported", b->bits); b->bits = 16; }
    b->align = b->chans * b->bits / 8;
    b->freq = (u32)b->rate;
    if (!b->primary) {
        b->bytes = bytes;
        b->data = gheap_alloc(bytes ? bytes : 1, 1);
        if (b->bits == 8) memset(G2H(b->data), 0x80, bytes);
    }
    gains(b);
    static int n;
    if (n++ < 10) rt_log("dsound: buffer %u: %u bytes, %d Hz %d-bit %d ch, flags %X", RD32(b->g + 4), b->bytes, b->rate, b->bits, b->chans, fl);
    WR32(out, b->g);
    return DS_OK;
}
METHOD(ds_GetCaps, 2) {
    u32 p = ARG(1);
    u32 n = RD32(p);
    if (n > 4 && n <= 0x60) memset(G2H(p + 4), 0, n - 4);
    WR32(p + 4, 0xF00 | 0x4 | 0x400);   /* CONTINUOUSRATE, 8/16-bit mono/stereo secondaries */
    WR32(p + 8, 100); WR32(p + 12, 100000);
    return DS_OK;
}
METHOD(ds_DuplicateSoundBuffer, 3) {
    Buf *s = B(ARG(1));
    if (!s || !ARG(2)) return DSERR_INVALIDPARAM;
    SDL_LockMutex(g_mix_lock);
    Buf *b = buf_new();
    if (b) {
        u32 g = b->g;
        *b = *s;
        b->g = g; b->ref = 1; b->playing = 0; b->pos = 0;
    }
    SDL_UnlockMutex(g_mix_lock);
    if (!b) return DSERR_OUTOFMEMORY;
    WR32(ARG(2), b->g);
    return DS_OK;
}
METHOD(ds_SetCooperativeLevel, 3) { return DS_OK; }
METHOD(ds_Compact, 1) { return DS_OK; }
METHOD(ds_GetSpeakerConfig, 2) { WR32(ARG(1), 4); return DS_OK; }
METHOD(ds_SetSpeakerConfig, 2) { return DS_OK; }
METHOD(ds_Initialize, 2) { return DS_OK; }
METHOD(ds_VerifyCertification, 2) { WR32(ARG(1), 0); return DS_OK; }

static u32 make_vt(GuestFn *f, int n) {
    u32 v = gstatic(4 * (u32)n);
    for (int k = 0; k < n; k++) WR32(v + 4 * k, rt_native_marker(f[k]));
    return v;
}
static int ds_init(void) {
    if (g_ds) return 1;
    g_mix_lock = SDL_CreateMutex();
    if (!SDL_InitSubSystem(SDL_INIT_AUDIO)) { rt_log("dsound: no audio: %s", SDL_GetError()); return 0; }
    SDL_AudioSpec spec = {SDL_AUDIO_F32, 2, MIX_RATE};
    g_out = SDL_OpenAudioDeviceStream(SDL_AUDIO_DEVICE_DEFAULT_PLAYBACK, &spec, mix, NULL);
    if (!g_out) { rt_log("dsound: no audio device: %s", SDL_GetError()); return 0; }
    SDL_ResumeAudioStreamDevice(g_out);
    GuestFn ds[12] = {ds_QueryInterface, ds_AddRef, ds_Release, ds_CreateSoundBuffer, ds_GetCaps, ds_DuplicateSoundBuffer,
                      ds_SetCooperativeLevel, ds_Compact, ds_GetSpeakerConfig, ds_SetSpeakerConfig, ds_Initialize,
                      ds_VerifyCertification};
    GuestFn b[24] = {b_QueryInterface, b_AddRef, b_Release, b_GetCaps, b_GetCurrentPosition, b_GetFormat, b_GetVolume,
                     b_GetPan, b_GetFrequency, b_GetStatus, b_Initialize, b_Lock, b_Play, b_SetCurrentPosition, b_SetFormat,
                     b_SetVolume, b_SetPan, b_SetFrequency, b_Stop, b_Unlock, b_Restore, b_SetFX, b_AcquireResources,
                     b_GetObjectInPath};
    vt_ds = make_vt(ds, 12);
    vt_dsb = make_vt(b, 24);
    g_ds = gstatic(8);
    WR32(g_ds, vt_ds);
    rt_log("dsound: mixing at %d Hz on the default output", MIX_RATE);
    return 1;
}

/* DirectSoundCreate8(GUID *, IDirectSound8 **, IUnknown *) and DirectSoundCreate */
PAPI(DirectSoundCreate8) {
    if (!ds_init()) { if (ARG(1)) WR32(ARG(1), 0); RET(DSERR_NODRIVER, 3); }
    WR32(ARG(1), g_ds);
    RET(DS_OK, 3);
}
PAPI(DirectSoundCreate) {
    if (!ds_init()) { if (ARG(1)) WR32(ARG(1), 0); RET(DSERR_NODRIVER, 3); }
    WR32(ARG(1), g_ds);
    RET(DS_OK, 3);
}
/* DirectInput: imported, never used by the game (the mouse and keys come as window messages) */
PAPI(DirectInputCreateA) { if (ARG(2)) WR32(ARG(2), 0); RET(0x80004005u, 4); }
const PortApi port_dsound[] = {PENT(DirectSoundCreate8), PENT(DirectSoundCreate), PENT(DirectInputCreateA), {NULL, NULL}};
