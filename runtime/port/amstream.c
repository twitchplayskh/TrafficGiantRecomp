/* DirectShow multimedia streaming (amstream) for the portable runtime: runtime/amstream.c's
 * design with guest-memory COM objects. The game creates CLSID_AMMultiMediaStream, adds a
 * DirectDraw video stream and a default-rendered audio stream, opens the AVI, makes a sample
 * on one of its surfaces and calls IStreamSample::Update once per frame. Frames come from
 * vdec (FFmpeg) and are converted into the game's 16-bit surface when each one is due. */
#include "port.h"
#include "vdec.h"

#define METHOD(name, n) static u32 name##_(CPU *c); static void LIFTED name(CPU *c) { u32 r_ = name##_(c); HLE_RET(r_, n); } static u32 name##_(CPU *c)
#define ONCE(what) do { static int once_; if (!once_) { once_ = 1; rt_log("amstream: %s", what); } } while (0)

enum { S_OK = 0, S_FALSE = 1, E_NOTIMPL = 0x80004001u, E_NOINTERFACE = 0x80004002u, E_POINTER = 0x80004003u, E_FAIL = 0x80004005u,
       MS_S_ENDOFSTREAM = 0x00040003, MS_E_NOSTREAM = 0x80040403u, MS_E_NOTRUNNING = 0x8004040Au,
       REGDB_E_CLASSNOTREG = 0x80040154u, FILE_NOT_FOUND = 0x80070002u };
/* GUIDs by first dword */
enum { G_UNK = 0, G_CLSID_MMS = 0x49c47ce5, G_IAMMMS = 0xbebe595c, G_IMMS = 0xb502d1bc, G_IMS = 0xb502d1bd, G_ISS = 0xb502d1be,
       G_IDDMS = 0xf4104fce, G_IDDSS = 0xf4104fcf, G_VIDEO = 0xa35ff56a, G_AUDIO = 0xa35ff56b };
static const u8 k_mspid_video[16] = {0x6a, 0xf5, 0x5f, 0xa3, 0xda, 0x9f, 0xd0, 0x11, 0x8f, 0xdf, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d};
static const u8 k_mspid_audio[16] = {0x6b, 0xf5, 0x5f, 0xa3, 0xda, 0x9f, 0xd0, 0x11, 0x8f, 0xdf, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d};

int ddraw_surface_info(u32 iface, u8 **bits, int *pitch, int *w, int *h, int *bpp);
u32 k32_event_new(int manual);
void k32_event_set(u32 h, int on);

typedef struct MMS MMS;
typedef struct { u32 g, ref; MMS *m; int video; u32 dd; } Stream;
typedef struct { u32 g, ref; Stream *st; u32 surf; RECT rc; } Sample;
struct MMS {
    u32 g, ref;
    Stream *video, *audio;
    int want_audio, has_audio, audio_on;
    Vdec *dec;
    int w, h;
    int64_t frame_dur, duration, cur;
    int state, eos;
    u32 eos_event;
    u64 t0;
};
static u32 vt_mms, vt_st, vt_smp;
static void *g_obj[1024];   /* guest object index -> host object */
static int g_nobj;
static u32 new_obj(u32 vt, void *host) {
    u32 g = gheap_alloc(8, 1);
    WR32(g, vt); WR32(g + 4, (u32)g_nobj);
    if (g_nobj < 1024) g_obj[g_nobj++] = host;
    return g;
}
static void *obj(u32 g, u32 vt) {
    if (!g || RD32(g) != vt) return NULL;
    u32 k = RD32(g + 4);
    return k < (u32)g_nobj ? g_obj[k] : NULL;
}
#define M_(g) ((MMS *)obj((g), vt_mms))
#define ST_(g) ((Stream *)obj((g), vt_st))
#define SM_(g) ((Sample *)obj((g), vt_smp))

static int64_t now_100ns(MMS *m) { return (int64_t)((SDL_GetTicksNS() - m->t0) / 100); }
static void addref_guest(u32 iface) {
    if (!iface) return;
    u32 a[1] = {iface};
    rt_guest_call(rt_cpu(), RD32(RD32(iface) + 4), a, 1);
}

/* ------------------------------------------------------------ frames */
static inline u16 rgb565(u32 p) { return (u16)(((p >> 8) & 0xF800) | ((p >> 5) & 0x07E0) | ((p >> 3) & 0x001F)); }
static void blit_frame(Sample *smp, const u8 *src, int spitch, int sw, int sh) {
    u8 *bits; int pitch, w, h, bpp;
    if (!ddraw_surface_info(smp->surf, &bits, &pitch, &w, &h, &bpp)) { ONCE("sample surface is not ours"); return; }
    RECT r = smp->rc;
    if (r.right <= r.left || r.bottom <= r.top) SetRect(&r, 0, 0, w, h);
    if (r.right > w) r.right = w;
    if (r.bottom > h) r.bottom = h;
    int dw = r.right - r.left, dh = r.bottom - r.top;
    for (int y = 0; y < dh; y++) {
        const u32 *sp = (const u32 *)(src + (size_t)((long long)y * sh / dh) * spitch);
        u8 *dp = bits + (size_t)(r.top + y) * pitch;
        if (bpp == 16) {
            u16 *q = (u16 *)dp + r.left;
            if (dw == sw) for (int x = 0; x < dw; x++) q[x] = rgb565(sp[x]);
            else for (int x = 0; x < dw; x++) q[x] = rgb565(sp[(long long)x * sw / dw]);
        } else if (bpp == 32) {
            u32 *q = (u32 *)dp + r.left;
            for (int x = 0; x < dw; x++) q[x] = sp[(long long)x * sw / dw] & 0xFFFFFF;
        }
    }
}
static u32 next_frame(Sample *smp) {
    MMS *m = smp->st->m;
    if (m->state != 1) return MS_E_NOTRUNNING;
    if (m->eos || !m->dec) return MS_S_ENDOFSTREAM;
    int dropped = 0;
    for (;;) {
        int64_t ts = 0;
        const u8 *rgb; int pitch;
        if (!vdec_frame(m->dec, &ts, &rgb, &pitch)) { m->eos = 1; k32_event_set(m->eos_event, 1); return MS_S_ENDOFSTREAM; }
        int64_t t = now_100ns(m);
        if (ts + 2 * m->frame_dur < t && dropped < 8) { dropped++; continue; }   /* late: catch up */
        while (ts > t) {
            int64_t ms = (ts - t) / 10000;
            SDL_Delay(ms > 2 ? (Uint32)(ms - 1) : 0);
            t = now_100ns(m);
        }
        m->cur = ts;
        blit_frame(smp, rgb, pitch, m->w, m->h);
        return S_OK;
    }
}

/* ======================================================= stream sample */
METHOD(smp_QueryInterface, 3) {
    u32 g = RD32(ARG(1));
    if (g == G_UNK || g == G_ISS || g == G_IDDSS) { SM_(ARG(0))->ref++; WR32(ARG(2), ARG(0)); return S_OK; }
    WR32(ARG(2), 0);
    return E_NOINTERFACE;
}
METHOD(smp_AddRef, 1) { return ++SM_(ARG(0))->ref; }
METHOD(smp_Release, 1) { Sample *s = SM_(ARG(0)); return s && s->ref > 1 ? --s->ref : 0; }
METHOD(smp_GetMediaStream, 2) { Sample *s = SM_(ARG(0)); s->st->ref++; WR32(ARG(1), s->st->g); return S_OK; }
METHOD(smp_GetSampleTimes, 4) {
    MMS *m = SM_(ARG(0))->st->m;
    int64_t v[3] = {m->cur, m->cur + m->frame_dur, m->state == 1 ? now_100ns(m) : 0};
    for (int k = 0; k < 3; k++) if (ARG(1 + k)) { WR32(ARG(1 + k), (u32)v[k]); WR32(ARG(1 + k) + 4, (u32)((u64)v[k] >> 32)); }
    return S_OK;
}
METHOD(smp_SetSampleTimes, 3) { return E_NOTIMPL; }
METHOD(smp_Update, 5) {
    u32 r = next_frame(SM_(ARG(0)));
    if (ARG(2) && (ARG(1) & 1)) k32_event_set(ARG(2), 1);
    return r;
}
METHOD(smp_CompletionStatus, 3) { return SM_(ARG(0))->st->m->eos ? MS_S_ENDOFSTREAM : S_OK; }
METHOD(smp_GetSurface, 3) {
    Sample *s = SM_(ARG(0));
    if (ARG(1)) { WR32(ARG(1), s->surf); addref_guest(s->surf); }
    if (ARG(2)) { WR32(ARG(2), (u32)s->rc.left); WR32(ARG(2) + 4, (u32)s->rc.top); WR32(ARG(2) + 8, (u32)s->rc.right); WR32(ARG(2) + 12, (u32)s->rc.bottom); }
    return S_OK;
}
METHOD(smp_SetRect, 2) {
    Sample *s = SM_(ARG(0));
    u32 r = ARG(1);
    if (r) SetRect(&s->rc, (LONG)RD32(r), (LONG)RD32(r + 4), (LONG)RD32(r + 8), (LONG)RD32(r + 12));
    return S_OK;
}

/* =============================================== media stream (video/audio) */
METHOD(st_QueryInterface, 3) {
    Stream *s = ST_(ARG(0));
    u32 g = RD32(ARG(1));
    if (g == G_UNK || g == G_IMS || (s->video && g == G_IDDMS)) { s->ref++; WR32(ARG(2), ARG(0)); return S_OK; }
    rt_log("amstream: stream QueryInterface unsupported {%08X}", g);
    WR32(ARG(2), 0);
    return E_NOINTERFACE;
}
METHOD(st_AddRef, 1) { return ++ST_(ARG(0))->ref; }
METHOD(st_Release, 1) { Stream *s = ST_(ARG(0)); return s && s->ref > 1 ? --s->ref : 0; }
METHOD(st_GetMultiMediaStream, 2) { MMS *m = ST_(ARG(0))->m; m->ref++; WR32(ARG(1), m->g); return S_OK; }
METHOD(st_GetInformation, 3) {
    Stream *s = ST_(ARG(0));
    if (ARG(1)) memcpy(G2H(ARG(1)), s->video ? k_mspid_video : k_mspid_audio, 16);
    if (ARG(2)) WR32(ARG(2), 0);
    return S_OK;
}
METHOD(st_SetSameFormat, 3) { return E_NOTIMPL; }
METHOD(st_AllocateSample, 3) { ONCE("AllocateSample unsupported"); return E_NOTIMPL; }
METHOD(st_CreateSharedSample, 4) { return E_NOTIMPL; }
METHOD(st_SendEndOfStream, 2) { return S_OK; }
METHOD(st_GetFormat, 5) {
    MMS *m = ST_(ARG(0))->m;
    u32 ds[2] = {ARG(1), ARG(3)};
    for (int k = 0; k < 2; k++) {
        u32 d = ds[k];
        if (!d) continue;
        u32 size = RD32(d) == 0x7c ? 0x7c : 0x6c;
        memset(G2H(d), 0, size);
        WR32(d, size);
        WR32(d + 4, 0x1 | 0x2 | 0x4 | 0x1000);
        WR32(d + 8, (u32)m->h); WR32(d + 12, (u32)m->w);
        WR32(d + 0x48, 32); WR32(d + 0x4c, 0x40); WR32(d + 0x54, 16);
        WR32(d + 0x58, 0xF800); WR32(d + 0x5c, 0x07E0); WR32(d + 0x60, 0x001F);
        WR32(d + 0x68, 0x40 | 0x800);
    }
    if (ARG(2)) WR32(ARG(2), 0);
    if (ARG(4)) WR32(ARG(4), 0);
    return S_OK;
}
METHOD(st_SetFormat, 3) { return S_OK; }
METHOD(st_GetDirectDraw, 2) { Stream *s = ST_(ARG(0)); WR32(ARG(1), s->dd); addref_guest(s->dd); return S_OK; }
METHOD(st_SetDirectDraw, 2) { ST_(ARG(0))->dd = ARG(1); return S_OK; }
METHOD(st_CreateSample, 5) {
    Stream *st = ST_(ARG(0));
    u32 surf = ARG(1), rc = ARG(2), out = ARG(4);
    if (!out) return E_POINTER;
    if (!surf) { ONCE("CreateSample without surface unsupported"); return E_NOTIMPL; }
    Sample *s = calloc(1, sizeof *s);
    s->ref = 1; s->st = st; s->surf = surf;
    if (rc) SetRect(&s->rc, (LONG)RD32(rc), (LONG)RD32(rc + 4), (LONG)RD32(rc + 8), (LONG)RD32(rc + 12));
    else SetRect(&s->rc, 0, 0, st->m->w, st->m->h);
    s->g = new_obj(vt_smp, s);
    st->ref++;
    WR32(out, s->g);
    return S_OK;
}
METHOD(st_GetTimePerFrame, 2) {
    int64_t t = ST_(ARG(0))->m->frame_dur;
    if (ARG(1)) { WR32(ARG(1), (u32)t); WR32(ARG(1) + 4, (u32)((u64)t >> 32)); }
    return S_OK;
}

/* ============================================== IAMMultiMediaStream */
METHOD(mms_QueryInterface, 3) {
    u32 g = RD32(ARG(1));
    if (g == G_UNK || g == G_IMMS || g == G_IAMMMS) { M_(ARG(0))->ref++; WR32(ARG(2), ARG(0)); return S_OK; }
    rt_log("amstream: QueryInterface unsupported {%08X}", g);
    WR32(ARG(2), 0);
    return E_NOINTERFACE;
}
METHOD(mms_AddRef, 1) { return ++M_(ARG(0))->ref; }
METHOD(mms_Release, 1) {
    MMS *m = M_(ARG(0));
    if (!m) return 0;
    if (m->ref > 1) return --m->ref;
    m->ref = 0;
    if (m->dec) { vdec_audio(m->dec, 0); vdec_close(m->dec); m->dec = NULL; }
    return 0;   /* the objects stay: the game may still hold interfaces */
}
METHOD(mms_GetInformation, 3) {
    MMS *m = M_(ARG(0));
    if (ARG(1)) WR32(ARG(1), 0x1 | 0x8 | (m->audio ? 0x10 : 0));
    if (ARG(2)) WR32(ARG(2), 0);
    return S_OK;
}
static Stream *stream_for(MMS *m, u32 guid) { u32 g = RD32(guid); return g == G_VIDEO ? m->video : g == G_AUDIO ? m->audio : NULL; }
METHOD(mms_GetMediaStream, 3) {
    Stream *s = stream_for(M_(ARG(0)), ARG(1));
    if (!s) return MS_E_NOSTREAM;
    s->ref++;
    WR32(ARG(2), s->g);
    return S_OK;
}
METHOD(mms_EnumMediaStreams, 3) {
    MMS *m = M_(ARG(0));
    Stream *list[2] = {m->video, m->audio}, *s = NULL;
    for (int k = 0, n = 0; k < 2; k++) if (list[k] && n++ == (s32)ARG(1)) s = list[k];
    if (!s) return S_FALSE;
    s->ref++;
    WR32(ARG(2), s->g);
    return S_OK;
}
METHOD(mms_GetState, 2) { WR32(ARG(1), (u32)M_(ARG(0))->state); return S_OK; }
METHOD(mms_SetState, 2) {
    MMS *m = M_(ARG(0));
    u32 st = ARG(1);
    if (st == 1 && m->state != 1) {
        m->state = 1;
        m->t0 = SDL_GetTicksNS() - (u64)m->cur * 100;
        if (m->dec && m->want_audio && m->has_audio) { vdec_audio(m->dec, 1); m->audio_on = 1; }
    } else if (st == 0 && m->state == 1) {
        m->state = 0;
        if (m->dec && m->audio_on) { vdec_audio(m->dec, 0); m->audio_on = 0; }
    }
    return S_OK;
}
static void wr64(u32 p, int64_t v) { WR32(p, (u32)v); WR32(p + 4, (u32)((u64)v >> 32)); }
METHOD(mms_GetTime, 2) { MMS *m = M_(ARG(0)); wr64(ARG(1), m->state == 1 ? now_100ns(m) : m->cur); return S_OK; }
METHOD(mms_GetDuration, 2) { wr64(ARG(1), M_(ARG(0))->duration); return S_OK; }
METHOD(mms_Seek, 3) {
    MMS *m = M_(ARG(0));
    int64_t t = (int64_t)((u64)ARG(1) | (u64)ARG(2) << 32);
    if (!m->dec) return E_FAIL;
    vdec_seek(m->dec, t);
    m->cur = t;
    m->t0 = SDL_GetTicksNS() - (u64)t * 100;
    m->eos = 0;
    k32_event_set(m->eos_event, 0);
    return S_OK;
}
METHOD(mms_GetEndOfStreamEventHandle, 2) { WR32(ARG(1), M_(ARG(0))->eos_event); return S_OK; }
METHOD(mms_Initialize, 4) { return S_OK; }
METHOD(mms_GetFilterGraph, 2) { WR32(ARG(1), 0); return E_NOTIMPL; }
METHOD(mms_GetFilter, 2) { WR32(ARG(1), 0); return E_NOTIMPL; }
static Stream *new_stream(MMS *m, int video, u32 dd) {
    Stream *s = calloc(1, sizeof *s);
    s->ref = 1; s->m = m; s->video = video; s->dd = dd;
    s->g = new_obj(vt_st, s);
    return s;
}
METHOD(mms_AddMediaStream, 5) {
    MMS *m = M_(ARG(0));
    u32 g = RD32(ARG(2));
    Stream *s;
    if (g == G_VIDEO) s = m->video = new_stream(m, 1, ARG(1));
    else if (g == G_AUDIO) { s = m->audio = new_stream(m, 0, 0); m->want_audio = (ARG(3) & 1) != 0; }
    else return MS_E_NOSTREAM;
    if (ARG(4)) { s->ref++; WR32(ARG(4), s->g); }
    return S_OK;
}
METHOD(mms_OpenFile, 3) {
    MMS *m = M_(ARG(0));
    char g[MAX_PATH * 2], host[2048];
    u32 w = ARG(1), k = 0;
    for (; k + 1 < sizeof g && RD16(w + 2 * k); k++) { u16 ch = RD16(w + 2 * k); g[k] = ch < 256 ? (char)ch : '?'; }
    g[k] = 0;
    if (!path_to_host(g, host, sizeof host)) return FILE_NOT_FOUND;
    m->dec = vdec_open(host, &m->w, &m->h, &m->frame_dur, &m->duration, &m->has_audio);
    if (!m->dec) return FILE_NOT_FOUND;
    rt_log("amstream: %s %dx%d %.2f fps %.1fs audio %s", g, m->w, m->h, m->frame_dur ? 1e7 / m->frame_dur : 0,
           m->duration / 1e7, m->has_audio ? "yes" : "no");
    return S_OK;
}
METHOD(mms_OpenMoniker, 4) { return E_NOTIMPL; }
METHOD(mms_Render, 2) { return E_NOTIMPL; }

static u32 make_vt(GuestFn *f, int n) {
    u32 v = gstatic(4 * (u32)n);
    for (int k = 0; k < n; k++) WR32(v + 4 * k, rt_native_marker(f[k]));
    return v;
}
static void build_vtables(void) {
    if (vt_mms) return;
    GuestFn mms[19] = {mms_QueryInterface, mms_AddRef, mms_Release, mms_GetInformation, mms_GetMediaStream,
                       mms_EnumMediaStreams, mms_GetState, mms_SetState, mms_GetTime, mms_GetDuration, mms_Seek,
                       mms_GetEndOfStreamEventHandle, mms_Initialize, mms_GetFilterGraph, mms_GetFilter,
                       mms_AddMediaStream, mms_OpenFile, mms_OpenMoniker, mms_Render};
    GuestFn st[15] = {st_QueryInterface, st_AddRef, st_Release, st_GetMultiMediaStream, st_GetInformation,
                      st_SetSameFormat, st_AllocateSample, st_CreateSharedSample, st_SendEndOfStream, st_GetFormat,
                      st_SetFormat, st_GetDirectDraw, st_SetDirectDraw, st_CreateSample, st_GetTimePerFrame};
    GuestFn smp[10] = {smp_QueryInterface, smp_AddRef, smp_Release, smp_GetMediaStream, smp_GetSampleTimes,
                       smp_SetSampleTimes, smp_Update, smp_CompletionStatus, smp_GetSurface, smp_SetRect};
    vt_mms = make_vt(mms, 19); vt_st = make_vt(st, 15); vt_smp = make_vt(smp, 10);
}

/* The Steam wrapper's CoCreateInstance hook, called directly by the game. Only the
 * multimedia stream exists here. */
void OVERRIDE(0x59a300) {
    u32 clsid = ARG(0), out = ARG(4);
    if (clsid && RD32(clsid) == G_CLSID_MMS) {
        build_vtables();
        MMS *m = calloc(1, sizeof *m);
        m->ref = 1;
        m->eos_event = k32_event_new(1);
        m->g = new_obj(vt_mms, m);
        if (out) WR32(out, m->g);
        HLE_RET(S_OK, 5);
        return;
    }
    rt_log("CoCreateInstance({%08X}): class not available", clsid ? RD32(clsid) : 0);
    if (out) WR32(out, 0);
    HLE_RET(REGDB_E_CLASSNOTREG, 5);
}
