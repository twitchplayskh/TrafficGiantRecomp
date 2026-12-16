/* Native replacement for DirectShow multimedia streaming (amstream), used by
 * the game for its AVI cut-scenes (640x480 MPEG-4 + audio).
 *
 * The game creates CLSID_AMMultiMediaStream, adds a DirectDraw video stream
 * and a default-rendered audio stream, opens the file, creates a stream
 * sample on one of its own (native, see ddraw.c) surfaces and then calls the
 * synchronous IStreamSample::Update once per frame before blitting that
 * surface to the screen. Here Media Foundation decodes the video to RGB32
 * (converted into the game's 16-bit surface when each frame is due) and the
 * audio to PCM, played through waveOut on its own thread. */
#define COBJMACROS
#include <mfapi.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <mferror.h>
#include <mmsystem.h>
#include <stdio.h>
#include "display.h"

static const GUID CLSID_AMMultiMediaStream_ = {0x49c47ce5, 0x9ba4, 0x11d0, {0x82, 0x12, 0x00, 0xc0, 0x4f, 0xc3, 0x2c, 0x45}};
static const GUID IID_IAMMultiMediaStream_ = {0xbebe595c, 0x9a6f, 0x11d0, {0x8f, 0xde, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d}};
static const GUID IID_IMultiMediaStream_ = {0xb502d1bc, 0x9a57, 0x11d0, {0x8f, 0xde, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d}};
static const GUID IID_IMediaStream_ = {0xb502d1bd, 0x9a57, 0x11d0, {0x8f, 0xde, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d}};
static const GUID IID_IStreamSample_ = {0xb502d1be, 0x9a57, 0x11d0, {0x8f, 0xde, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d}};
static const GUID IID_IDirectDrawMediaStream_ = {0xf4104fce, 0x9a70, 0x11d0, {0x8f, 0xde, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d}};
static const GUID IID_IDirectDrawStreamSample_ = {0xf4104fcf, 0x9a70, 0x11d0, {0x8f, 0xde, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d}};
static const GUID MSPID_PrimaryVideo_ = {0xa35ff56a, 0x9fda, 0x11d0, {0x8f, 0xdf, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d}};
static const GUID MSPID_PrimaryAudio_ = {0xa35ff56b, 0x9fda, 0x11d0, {0x8f, 0xdf, 0x00, 0xc0, 0x4f, 0xd9, 0x18, 0x9d}};

#define MS_S_ENDOFSTREAM 0x00040003
#define MS_E_NOSTREAM    0x80040403
#define MS_E_NOTRUNNING  0x8004040A
#define AMMSF_ADDDEFAULTRENDERER 1

int ddraw_surface_info(u32 iface, u8 **bits, int *pitch, int *w, int *h, int *bpp);

typedef struct MMS MMS;
typedef struct { void **vt; LONG ref; MMS *m; int video; u32 dd; } Stream;
typedef struct { void **vt; LONG ref; Stream *st; u32 surf; RECT rc; } Sample;
typedef struct WaveBuf { WAVEHDR h; struct WaveBuf *next; } WaveBuf;

struct MMS {
    void **vt;
    LONG ref;
    Stream *video, *audio;
    int want_audio;
    IMFSourceReader *vr, *ar;
    int w, h;
    LONGLONG frame_dur, duration, cur;     /* 100 ns units */
    int state, eos;
    HANDLE eos_event;
    LARGE_INTEGER t0, freq;
    /* audio */
    HANDLE athread, aevent;
    volatile LONG astop;
    WAVEFORMATEX wfx;
};

static void *vt_mms[19], *vt_st[15], *vt_smp[10];

#define ONCE(what) do { static int once_; if (!once_) { once_ = 1; rt_log("amstream: %s", what); } } while (0)

/* ---------------------------------------------------------------- audio */
static DWORD WINAPI audio_thread(LPVOID p) {
    MMS *m = p;
    HWAVEOUT wo = NULL;
    if (waveOutOpen(&wo, WAVE_MAPPER, &m->wfx, (DWORD_PTR)m->aevent, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
        rt_log("amstream: waveOutOpen failed");
        return 0;
    }
    WaveBuf *head = NULL, **tail = &head;
    DWORD queued = 0, limit = m->wfx.nAvgBytesPerSec;        /* keep about one second in flight */
    int eof = 0;
    while (!m->astop) {
        /* reclaim finished buffers */
        while (head && (head->h.dwFlags & WHDR_DONE)) {
            WaveBuf *b = head;
            head = b->next;
            if (!head) tail = &head;
            queued -= b->h.dwBufferLength;
            waveOutUnprepareHeader(wo, &b->h, sizeof b->h);
            free(b);
        }
        if (eof) { if (!head) break; WaitForSingleObject(m->aevent, 50); continue; }
        if (queued >= limit) { WaitForSingleObject(m->aevent, 50); continue; }
        DWORD fl = 0;
        IMFSample *s = NULL;
        HRESULT hr = IMFSourceReader_ReadSample(m->ar, MF_SOURCE_READER_FIRST_AUDIO_STREAM, 0, NULL, &fl, NULL, &s);
        if (FAILED(hr) || (fl & MF_SOURCE_READERF_ENDOFSTREAM)) { eof = 1; if (s) IMFSample_Release(s); continue; }
        if (!s) continue;
        IMFMediaBuffer *mb = NULL;
        if (SUCCEEDED(IMFSample_ConvertToContiguousBuffer(s, &mb))) {
            BYTE *d; DWORD n;
            if (SUCCEEDED(IMFMediaBuffer_Lock(mb, &d, NULL, &n)) && n) {
                WaveBuf *b = malloc(sizeof *b + n);
                memset(b, 0, sizeof *b);
                b->h.lpData = (LPSTR)(b + 1);
                b->h.dwBufferLength = n;
                memcpy(b->h.lpData, d, n);
                waveOutPrepareHeader(wo, &b->h, sizeof b->h);
                waveOutWrite(wo, &b->h, sizeof b->h);
                *tail = b; tail = &b->next;
                queued += n;
                IMFMediaBuffer_Unlock(mb);
            }
            IMFMediaBuffer_Release(mb);
        }
        IMFSample_Release(s);
    }
    waveOutReset(wo);
    while (head) {
        WaveBuf *b = head;
        head = b->next;
        waveOutUnprepareHeader(wo, &b->h, sizeof b->h);
        free(b);
    }
    waveOutClose(wo);
    return 0;
}

static void audio_stop(MMS *m) {
    if (!m->athread) return;
    m->astop = 1;
    SetEvent(m->aevent);
    WaitForSingleObject(m->athread, 5000);
    CloseHandle(m->athread);
    m->athread = NULL;
}

/* ------------------------------------------------------------ decoding */
static LONGLONG now_100ns(MMS *m) {
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return (LONGLONG)((double)(t.QuadPart - m->t0.QuadPart) * 1e7 / (double)m->freq.QuadPart);
}

static IMFSourceReader *open_reader(const WCHAR *path, DWORD stream, const GUID *subtype, int video) {
    IMFAttributes *at = NULL;
    MFCreateAttributes(&at, 1);
    if (video) IMFAttributes_SetUINT32(at, &MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    IMFSourceReader *r = NULL;
    HRESULT hr = MFCreateSourceReaderFromURL(path, at, &r);
    IMFAttributes_Release(at);
    if (FAILED(hr)) { rt_log("amstream: open failed %08lX", hr); return NULL; }
    IMFSourceReader_SetStreamSelection(r, MF_SOURCE_READER_ALL_STREAMS, FALSE);
    if (FAILED(IMFSourceReader_SetStreamSelection(r, stream, TRUE))) { IMFSourceReader_Release(r); return NULL; }
    IMFMediaType *t = NULL;
    MFCreateMediaType(&t);
    IMFMediaType_SetGUID(t, &MF_MT_MAJOR_TYPE, video ? &MFMediaType_Video : &MFMediaType_Audio);
    IMFMediaType_SetGUID(t, &MF_MT_SUBTYPE, subtype);
    if (!video) IMFMediaType_SetUINT32(t, &MF_MT_AUDIO_BITS_PER_SAMPLE, 16);
    hr = IMFSourceReader_SetCurrentMediaType(r, stream, NULL, t);
    IMFMediaType_Release(t);
    if (FAILED(hr)) { rt_log("amstream: output type (%s) failed %08lX", video ? "RGB32" : "PCM", hr); IMFSourceReader_Release(r); return NULL; }
    return r;
}

static inline u16 rgb565(u32 p) { return (u16)(((p >> 8) & 0xF800) | ((p >> 5) & 0x07E0) | ((p >> 3) & 0x001F)); }

/* convert one RGB32 frame into the sample's surface rectangle (nearest scaling) */
static void blit_frame(Sample *smp, const u8 *src, LONG spitch, int sw, int sh) {
    u8 *bits; int pitch, w, h, bpp;
    if (!ddraw_surface_info(smp->surf, &bits, &pitch, &w, &h, &bpp)) { ONCE("sample surface is not native"); return; }
    RECT r = smp->rc;
    if (r.right <= r.left || r.bottom <= r.top) SetRect(&r, 0, 0, w, h);
    if (r.right > w) r.right = w;
    if (r.bottom > h) r.bottom = h;
    int dw = r.right - r.left, dh = r.bottom - r.top;
    for (int y = 0; y < dh; y++) {
        const u32 *sp = (const u32 *)(src + (LONGLONG)((long long)y * sh / dh) * spitch);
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

static HRESULT next_frame(Sample *smp) {
    MMS *m = smp->st->m;
    if (m->state != 1) return MS_E_NOTRUNNING;
    if (m->eos || !m->vr) return MS_S_ENDOFSTREAM;
    int dropped = 0;
    for (;;) {
        DWORD fl = 0;
        LONGLONG ts = 0;
        IMFSample *s = NULL;
        HRESULT hr = IMFSourceReader_ReadSample(m->vr, MF_SOURCE_READER_FIRST_VIDEO_STREAM, 0, NULL, &fl, &ts, &s);
        if (FAILED(hr) || (fl & MF_SOURCE_READERF_ENDOFSTREAM)) {
            if (s) IMFSample_Release(s);
            m->eos = 1;
            SetEvent(m->eos_event);
            return MS_S_ENDOFSTREAM;
        }
        if (!s) continue;
        LONGLONG t = now_100ns(m);
        if (ts + 2 * m->frame_dur < t && dropped < 8) { dropped++; IMFSample_Release(s); continue; }   /* late: catch up */
        while (ts > t) {                                   /* wait until the frame is due */
            LONGLONG ms = (ts - t) / 10000;
            Sleep(ms > 2 ? (DWORD)(ms - 1) : 0);
            t = now_100ns(m);
        }
        m->cur = ts;
        IMFMediaBuffer *mb = NULL;
        IMF2DBuffer *b2 = NULL;
        if (SUCCEEDED(IMFSample_GetBufferByIndex(s, 0, &mb))) {
            BYTE *p; LONG pitch; DWORD n;
            if (SUCCEEDED(IMFMediaBuffer_QueryInterface(mb, &IID_IMF2DBuffer, (void **)&b2)) &&
                SUCCEEDED(IMF2DBuffer_Lock2D(b2, &p, &pitch))) {
                blit_frame(smp, p, pitch, m->w, m->h);
                IMF2DBuffer_Unlock2D(b2);
            } else if (SUCCEEDED(IMFMediaBuffer_Lock(mb, &p, NULL, &n))) {
                blit_frame(smp, p, m->w * 4, m->w, m->h);
                IMFMediaBuffer_Unlock(mb);
            }
            if (b2) IMF2DBuffer_Release(b2);
            IMFMediaBuffer_Release(mb);
        }
        IMFSample_Release(s);
        return S_OK;
    }
}

/* ======================================================= stream sample */
static HRESULT WINAPI smp_QueryInterface(void *This, REFIID riid, void **out) {
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_IStreamSample_) || IsEqualGUID(riid, &IID_IDirectDrawStreamSample_)) {
        ((Sample *)This)->ref++; *out = This; return S_OK;
    }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI smp_AddRef(void *This) { return ++((Sample *)This)->ref; }
static ULONG WINAPI smp_Release(void *This) {
    Sample *s = This;
    LONG r = --s->ref;
    if (r > 0) return r;
    /* the surface reference is the game's: it releases its own interface */
    free(s);
    return 0;
}
static HRESULT WINAPI smp_GetMediaStream(void *This, void **out) {
    Sample *s = This;
    s->st->ref++;
    *out = s->st;
    return S_OK;
}
static HRESULT WINAPI smp_GetSampleTimes(void *This, LONGLONG *start, LONGLONG *end, LONGLONG *cur) {
    MMS *m = ((Sample *)This)->st->m;
    if (start) *start = m->cur;
    if (end) *end = m->cur + m->frame_dur;
    if (cur) *cur = m->state == 1 ? now_100ns(m) : 0;
    return S_OK;
}
static HRESULT WINAPI smp_SetSampleTimes(void *This, const LONGLONG *a, const LONGLONG *b) { (void)This; (void)a; (void)b; return E_NOTIMPL; }
static HRESULT WINAPI smp_Update(void *This, DWORD flags, HANDLE ev, void *apc, DWORD_PTR ctx) {
    (void)apc; (void)ctx;
    HRESULT hr = next_frame(This);
    if (ev && (flags & 1 /* SSUPDATE_ASYNC */)) SetEvent(ev);
    return hr;
}
static HRESULT WINAPI smp_CompletionStatus(void *This, DWORD flags, DWORD ms) {
    (void)flags; (void)ms;
    return ((Sample *)This)->st->m->eos ? MS_S_ENDOFSTREAM : S_OK;
}
static HRESULT WINAPI smp_GetSurface(void *This, void **surf, RECT *rc) {
    Sample *s = This;
    if (surf) {
        *surf = (void *)(uintptr_t)s->surf;
        if (s->surf) { void **vt = *(void ***)(uintptr_t)s->surf; ((ULONG(WINAPI *)(void *))vt[1])((void *)(uintptr_t)s->surf); }
    }
    if (rc) *rc = s->rc;
    return S_OK;
}
static HRESULT WINAPI smp_SetRect(void *This, const RECT *rc) { if (rc) ((Sample *)This)->rc = *rc; return S_OK; }

/* =============================================== media stream (video/audio) */
static HRESULT WINAPI st_QueryInterface(void *This, REFIID riid, void **out) {
    Stream *s = This;
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_IMediaStream_) ||
        (s->video && IsEqualGUID(riid, &IID_IDirectDrawMediaStream_))) {
        s->ref++; *out = This; return S_OK;
    }
    rt_log("amstream: stream QueryInterface unsupported {%08lX-%04X}", riid->Data1, riid->Data2);
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI st_AddRef(void *This) { return ++((Stream *)This)->ref; }
static ULONG WINAPI st_Release(void *This) { LONG r = --((Stream *)This)->ref; return r > 0 ? r : 0; }   /* owned by the MMS */
static HRESULT WINAPI st_GetMultiMediaStream(void *This, void **out) { MMS *m = ((Stream *)This)->m; m->ref++; *out = m; return S_OK; }
static HRESULT WINAPI st_GetInformation(void *This, GUID *id, DWORD *type) {
    Stream *s = This;
    if (id) *id = s->video ? MSPID_PrimaryVideo_ : MSPID_PrimaryAudio_;
    if (type) *type = 0;   /* STREAMTYPE_READ */
    return S_OK;
}
static HRESULT WINAPI st_SetSameFormat(void *This, void *o, DWORD f) { (void)This; (void)o; (void)f; return E_NOTIMPL; }
static HRESULT WINAPI st_AllocateSample(void *This, DWORD f, void **out) { (void)This; (void)f; (void)out; ONCE("AllocateSample unsupported"); return E_NOTIMPL; }
static HRESULT WINAPI st_CreateSharedSample(void *This, void *a, DWORD f, void **out) { (void)This; (void)a; (void)f; (void)out; return E_NOTIMPL; }
static HRESULT WINAPI st_SendEndOfStream(void *This, DWORD f) { (void)This; (void)f; return S_OK; }
static HRESULT WINAPI st_GetFormat(void *This, DWORD *cur, void **pal, DWORD *want, DWORD *flags) {
    MMS *m = ((Stream *)This)->m;
    DWORD *ds[2] = {cur, want};
    for (int k = 0; k < 2; k++) {
        DWORD *d = ds[k];
        if (!d) continue;
        DWORD size = d[0] == 0x7c ? 0x7c : 0x6c;
        memset(d, 0, size);
        d[0] = size;
        d[1] = 0x1 | 0x2 | 0x4 | 0x1000;                  /* CAPS | HEIGHT | WIDTH | PIXELFORMAT */
        d[2] = m->h; d[3] = m->w;
        d[0x48 / 4] = 32; d[0x4c / 4] = 0x40;             /* DDPIXELFORMAT: RGB, 16 bit 565 */
        d[0x54 / 4] = 16; d[0x58 / 4] = 0xF800; d[0x5c / 4] = 0x07E0; d[0x60 / 4] = 0x001F;
        d[0x68 / 4] = 0x40 | 0x800;                       /* OFFSCREENPLAIN | SYSTEMMEMORY */
    }
    if (pal) *pal = NULL;
    if (flags) *flags = 0;
    return S_OK;
}
static HRESULT WINAPI st_SetFormat(void *This, const void *d, void *pal) { (void)This; (void)d; (void)pal; return S_OK; }
static HRESULT WINAPI st_GetDirectDraw(void *This, void **out) {
    Stream *s = This;
    *out = (void *)(uintptr_t)s->dd;
    if (s->dd) { void **vt = *(void ***)(uintptr_t)s->dd; ((ULONG(WINAPI *)(void *))vt[1])((void *)(uintptr_t)s->dd); }
    return S_OK;
}
static HRESULT WINAPI st_SetDirectDraw(void *This, void *dd) { ((Stream *)This)->dd = (u32)(uintptr_t)dd; return S_OK; }
static HRESULT WINAPI st_CreateSample(void *This, void *surf, const RECT *rc, DWORD flags, void **out) {
    (void)flags;
    Stream *st = This;
    if (!out) return E_POINTER;
    if (!surf) { ONCE("CreateSample without surface unsupported"); return E_NOTIMPL; }
    Sample *s = calloc(1, sizeof *s);
    s->vt = vt_smp; s->ref = 1; s->st = st;
    s->surf = (u32)(uintptr_t)surf;
    if (rc) s->rc = *rc; else SetRect(&s->rc, 0, 0, st->m->w, st->m->h);
    st->ref++;
    *out = s;
    return S_OK;
}
static HRESULT WINAPI st_GetTimePerFrame(void *This, LONGLONG *t) { if (t) *t = ((Stream *)This)->m->frame_dur; return S_OK; }

/* ============================================== IAMMultiMediaStream */
static HRESULT WINAPI mms_QueryInterface(void *This, REFIID riid, void **out) {
    if (IsEqualGUID(riid, &IID_IUnknown) || IsEqualGUID(riid, &IID_IMultiMediaStream_) || IsEqualGUID(riid, &IID_IAMMultiMediaStream_)) {
        ((MMS *)This)->ref++; *out = This; return S_OK;
    }
    rt_log("amstream: QueryInterface unsupported {%08lX-%04X}", riid->Data1, riid->Data2);
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI mms_AddRef(void *This) { return ++((MMS *)This)->ref; }
static ULONG WINAPI mms_Release(void *This) {
    MMS *m = This;
    LONG r = --m->ref;
    if (r > 0) return r;
    audio_stop(m);
    if (m->vr) IMFSourceReader_Release(m->vr);
    if (m->ar) IMFSourceReader_Release(m->ar);
    if (m->eos_event) CloseHandle(m->eos_event);
    if (m->aevent) CloseHandle(m->aevent);
    /* stream objects are left to leak: the game may still hold interfaces */
    free(m);
    return 0;
}
static HRESULT WINAPI mms_GetInformation(void *This, DWORD *flags, DWORD *type) {
    MMS *m = This;
    if (flags) *flags = 0x1 | 0x8 | (m->audio ? 0x10 : 0);   /* CLOCK | SEEKING | ... */
    if (type) *type = 0;
    return S_OK;
}
static HRESULT WINAPI mms_GetMediaStream(void *This, const GUID *id, void **out) {
    MMS *m = This;
    Stream *s = NULL;
    if (IsEqualGUID(id, &MSPID_PrimaryVideo_)) s = m->video;
    else if (IsEqualGUID(id, &MSPID_PrimaryAudio_)) s = m->audio;
    if (!s) return MS_E_NOSTREAM;
    s->ref++;
    *out = s;
    return S_OK;
}
static HRESULT WINAPI mms_EnumMediaStreams(void *This, LONG i, void **out) {
    MMS *m = This;
    Stream *list[2] = {m->video, m->audio}, *s = NULL;
    for (int k = 0, n = 0; k < 2; k++)
        if (list[k] && n++ == i) s = list[k];
    if (!s) return S_FALSE;
    s->ref++;
    *out = s;
    return S_OK;
}
static HRESULT WINAPI mms_GetState(void *This, DWORD *st) { *st = ((MMS *)This)->state; return S_OK; }
static HRESULT WINAPI mms_SetState(void *This, DWORD st) {
    MMS *m = This;
    if (st == 1 && m->state != 1) {
        m->state = 1;
        QueryPerformanceFrequency(&m->freq);
        QueryPerformanceCounter(&m->t0);
        if (m->ar && !m->athread) {
            m->astop = 0;
            m->athread = CreateThread(NULL, 0, audio_thread, m, 0, NULL);
        }
    } else if (st == 0 && m->state == 1) {
        m->state = 0;
        audio_stop(m);
    }
    return S_OK;
}
static HRESULT WINAPI mms_GetTime(void *This, LONGLONG *t) { MMS *m = This; *t = m->state == 1 ? now_100ns(m) : m->cur; return S_OK; }
static HRESULT WINAPI mms_GetDuration(void *This, LONGLONG *t) { *t = ((MMS *)This)->duration; return S_OK; }
static HRESULT WINAPI mms_Seek(void *This, LONGLONG t) {
    MMS *m = This;
    if (!m->vr) return E_FAIL;
    PROPVARIANT v;
    PropVariantInit(&v);
    v.vt = VT_I8; v.hVal.QuadPart = t;
    IMFSourceReader_SetCurrentPosition(m->vr, &GUID_NULL, &v);
    m->eos = 0;
    ResetEvent(m->eos_event);
    return S_OK;
}
static HRESULT WINAPI mms_GetEndOfStreamEventHandle(void *This, HANDLE *h) { *h = ((MMS *)This)->eos_event; return S_OK; }
static HRESULT WINAPI mms_Initialize(void *This, DWORD type, DWORD flags, void *graph) { (void)This; (void)type; (void)flags; (void)graph; return S_OK; }
static HRESULT WINAPI mms_GetFilterGraph(void *This, void **out) { (void)This; *out = NULL; return E_NOTIMPL; }
static HRESULT WINAPI mms_GetFilter(void *This, void **out) { (void)This; *out = NULL; return E_NOTIMPL; }
static Stream *new_stream(MMS *m, int video, u32 dd) {
    Stream *s = calloc(1, sizeof *s);
    s->vt = vt_st; s->ref = 1; s->m = m; s->video = video; s->dd = dd;
    return s;
}
static HRESULT WINAPI mms_AddMediaStream(void *This, void *obj, const GUID *id, DWORD flags, void **out) {
    MMS *m = This;
    Stream *s;
    if (IsEqualGUID(id, &MSPID_PrimaryVideo_)) s = m->video = new_stream(m, 1, (u32)(uintptr_t)obj);
    else if (IsEqualGUID(id, &MSPID_PrimaryAudio_)) {
        s = m->audio = new_stream(m, 0, 0);
        m->want_audio = (flags & AMMSF_ADDDEFAULTRENDERER) != 0;
    } else return MS_E_NOSTREAM;
    if (out) { s->ref++; *out = s; }
    return S_OK;
}
static HRESULT WINAPI mms_OpenFile(void *This, const WCHAR *path, DWORD flags) {
    (void)flags;
    MMS *m = This;
    static int mf_up;
    if (!mf_up) {
        CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
        if (FAILED(MFStartup(MF_VERSION, MFSTARTUP_FULL))) { rt_log("amstream: MFStartup failed"); return E_FAIL; }
        mf_up = 1;
    }
    char p8[MAX_PATH];
    WideCharToMultiByte(CP_ACP, 0, path, -1, p8, sizeof p8, NULL, NULL);
    if (m->video) {
        m->vr = open_reader(path, MF_SOURCE_READER_FIRST_VIDEO_STREAM, &MFVideoFormat_RGB32, 1);
        if (!m->vr) return HRESULT_FROM_WIN32(ERROR_FILE_NOT_FOUND);
        IMFMediaType *t = NULL;
        UINT32 w = 640, h = 480, num = 25, den = 1;
        if (SUCCEEDED(IMFSourceReader_GetCurrentMediaType(m->vr, MF_SOURCE_READER_FIRST_VIDEO_STREAM, &t))) {
            UINT64 v64;
            if (SUCCEEDED(IMFMediaType_GetUINT64(t, &MF_MT_FRAME_SIZE, &v64))) { w = (UINT32)(v64 >> 32); h = (UINT32)v64; }
            if (SUCCEEDED(IMFMediaType_GetUINT64(t, &MF_MT_FRAME_RATE, &v64))) { num = (UINT32)(v64 >> 32); den = (UINT32)v64; }
            IMFMediaType_Release(t);
        }
        m->w = w; m->h = h;
        m->frame_dur = num ? (LONGLONG)10000000 * den / num : 400000;
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(IMFSourceReader_GetPresentationAttribute(m->vr, MF_SOURCE_READER_MEDIASOURCE, &MF_PD_DURATION, &v))) {
            m->duration = (LONGLONG)v.uhVal.QuadPart;
            PropVariantClear(&v);
        }
    }
    if (m->want_audio) {
        m->ar = open_reader(path, MF_SOURCE_READER_FIRST_AUDIO_STREAM, &MFAudioFormat_PCM, 0);
        IMFMediaType *t = NULL;
        if (m->ar && SUCCEEDED(IMFSourceReader_GetCurrentMediaType(m->ar, MF_SOURCE_READER_FIRST_AUDIO_STREAM, &t))) {
            WAVEFORMATEX *wf = NULL;
            UINT32 n = 0;
            if (SUCCEEDED(MFCreateWaveFormatExFromMFMediaType(t, &wf, &n, 0)) && wf) {
                m->wfx = *wf;
                m->wfx.wFormatTag = WAVE_FORMAT_PCM;
                m->wfx.cbSize = 0;
                CoTaskMemFree(wf);
            }
            IMFMediaType_Release(t);
            m->aevent = CreateEventA(NULL, FALSE, FALSE, NULL);
        } else if (m->ar) { IMFSourceReader_Release(m->ar); m->ar = NULL; }
    }
    rt_log("amstream: %s %dx%d %.2f fps %.1fs audio %s", p8, m->w, m->h, m->frame_dur ? 1e7 / m->frame_dur : 0,
           m->duration / 1e7, m->ar ? "yes" : "no");
    return S_OK;
}
static HRESULT WINAPI mms_OpenMoniker(void *This, void *a, void *b, DWORD f) { (void)This; (void)a; (void)b; (void)f; return E_NOTIMPL; }
static HRESULT WINAPI mms_Render(void *This, DWORD f) { (void)This; (void)f; return E_NOTIMPL; }

static void build_vtables(void) {
    static int done;
    if (done) return;
    done = 1;
    void *mms[19] = {mms_QueryInterface, mms_AddRef, mms_Release, mms_GetInformation, mms_GetMediaStream,
                     mms_EnumMediaStreams, mms_GetState, mms_SetState, mms_GetTime, mms_GetDuration, mms_Seek,
                     mms_GetEndOfStreamEventHandle, mms_Initialize, mms_GetFilterGraph, mms_GetFilter,
                     mms_AddMediaStream, mms_OpenFile, mms_OpenMoniker, mms_Render};
    memcpy(vt_mms, mms, sizeof mms);
    void *st[15] = {st_QueryInterface, st_AddRef, st_Release, st_GetMultiMediaStream, st_GetInformation,
                    st_SetSameFormat, st_AllocateSample, st_CreateSharedSample, st_SendEndOfStream, st_GetFormat,
                    st_SetFormat, st_GetDirectDraw, st_SetDirectDraw, st_CreateSample, st_GetTimePerFrame};
    memcpy(vt_st, st, sizeof st);
    void *smp[10] = {smp_QueryInterface, smp_AddRef, smp_Release, smp_GetMediaStream, smp_GetSampleTimes,
                     smp_SetSampleTimes, smp_Update, smp_CompletionStatus, smp_GetSurface, smp_SetRect};
    memcpy(vt_smp, smp, sizeof smp);
}

/* The wrapper's CoCreateInstance hook (called directly by the game). The
 * multimedia stream is ours; everything else is the real COM class. */
void OVERRIDE(0x59a300) {
    const GUID *clsid = (const GUID *)(uintptr_t)ARG(0), *riid = (const GUID *)(uintptr_t)ARG(3);
    void **out = (void **)(uintptr_t)ARG(4);
    HRESULT hr;
    if (clsid && IsEqualGUID(clsid, &CLSID_AMMultiMediaStream_)) {
        build_vtables();
        MMS *m = calloc(1, sizeof *m);
        m->vt = vt_mms; m->ref = 1;
        m->eos_event = CreateEventA(NULL, TRUE, FALSE, NULL);
        hr = mms_QueryInterface(m, riid, out);
        m->ref--;
        if (FAILED(hr)) free(m);
    } else
        hr = CoCreateInstance(clsid, (IUnknown *)(uintptr_t)ARG(1), ARG(2), riid, out);
    HLE_RET(hr, 5);
}
