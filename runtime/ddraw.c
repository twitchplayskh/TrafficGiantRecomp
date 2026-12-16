/* Native DirectDraw for the recompiled game.
 *
 * Replaces the Steam release's DirectDraw-on-D3D9 wrapper (guest code at
 * 0x598000+) with a host implementation: surfaces are DIB sections in host
 * memory (guest pointers are host pointers, so the game's Lock()ed writes
 * land there directly), blits are done in C, and the visible surface is
 * handed to the D3D11 presenter (present.c), which scales it aspect-correctly
 * onto the chosen monitor. No display mode change ever happens.
 *
 * The game calls these COM methods through guest vtable calls; the recompiled
 * code reaches them via rt_call_indirect -> native call (stdcall, this first).
 * Guest callbacks (EnumDisplayModes, EnumAttachedSurfaces) go back through
 * rt_guest_call. */
#define COBJMACROS
#include <ddraw.h>
#include <stdio.h>
#include "display.h"

#define ONCE(what) do { static int once_; if (!once_) { once_ = 1; rt_log("ddraw: %s", what); } } while (0)

/* DDSURFACEDESC2 with plain fields (the v1 DDSURFACEDESC is the same up to
 * and including the first caps dword, 0x6c bytes) */
typedef struct {
    DWORD dwSize, dwFlags, dwHeight, dwWidth;
    LONG lPitch;
    DWORD dwBackBufferCount, dwRefreshRate, dwAlphaBitDepth, dwReserved;
    void *lpSurface;
    DWORD ckDestOverlay[2], ckDestBlt[2], ckSrcOverlay[2], ckSrcBlt[2];
    DWORD pf[8];   /* DDPIXELFORMAT: size, flags, fourcc, bits, r, g, b, a */
    DWORD caps[4];
    DWORD dwTextureStage;
} SD;
_Static_assert(sizeof(SD) == 0x7c, "DDSURFACEDESC2 layout");
_Static_assert(__builtin_offsetof(SD, pf) == 0x48 && __builtin_offsetof(SD, caps) == 0x68, "DDSURFACEDESC2 layout");

typedef struct DD DD;
typedef struct Surf Surf;

struct DD {
    void **vt7, **vt1, **vt2;    /* IDirectDraw4/7, IDirectDraw, IDirectDraw2 */
    LONG ref;
    HWND hwnd;
    DWORD coop;
};

struct Surf {
    void **vt7;                  /* IDirectDrawSurface4/7 (DDSURFACEDESC2) */
    void **vt1;                  /* IDirectDrawSurface/2/3 (DDSURFACEDESC) */
    LONG ref;
    DD *dd;
    int w, h, bpp, pitch;
    u8 *bits;
    HBITMAP dib;
    HDC dc;
    HGDIOBJ dc_old;
    DWORD caps;
    int has_ck_src, has_ck_dst;
    DWORD ck_src[2], ck_dst[2];
    Surf *chain[3];              /* primary: back buffers, in flip order */
    int nchain;
    Surf *owner;                 /* back buffer: its primary */
    void *clipper, *palette;
    Surf *next;                  /* all live surfaces */
};

typedef struct { void **vt; LONG ref; HWND hwnd; } Clipper;
typedef struct { void **vt; LONG ref; DWORD caps; PALETTEENTRY e[256]; } Palette;

static void *vt_dd7[30], *vt_dd1[23], *vt_dd2[24], *vt_s7[49], *vt_s1[39], *vt_clip[9], *vt_pal[7];
static Surf *g_surfaces;
static Surf *g_primary;
static int g_dirty;
static DWORD g_last_present;

static DD *DDof(void *i) {
    if (!i) return NULL;
    void **vt = *(void ***)i;
    if (vt == vt_dd7) return (DD *)i;
    if (vt == vt_dd1) return (DD *)((char *)i - 4);
    if (vt == vt_dd2) return (DD *)((char *)i - 8);
    return NULL;
}
static Surf *Sof(void *i) {
    if (!i) return NULL;
    void **vt = *(void ***)i;
    if (vt == vt_s7) return (Surf *)i;
    if (vt == vt_s1) return (Surf *)((char *)i - 4);
    return NULL;
}
static int is7(void *i) { return i && *(void ***)i == vt_s7; }
static void *iface_like(Surf *s, void *like) { return is7(like) ? (void *)&s->vt7 : (void *)&s->vt1; }

/* ------------------------------------------------------------ helpers */
static void fill_pf(DWORD *pf, int bpp) {
    memset(pf, 0, 32);
    pf[0] = 32;
    pf[1] = DDPF_RGB | (bpp == 8 ? DDPF_PALETTEINDEXED8 : 0);
    pf[3] = bpp;
    if (bpp == 16) { pf[4] = 0xF800; pf[5] = 0x07E0; pf[6] = 0x001F; }
    else if (bpp >= 24) { pf[4] = 0xFF0000; pf[5] = 0x00FF00; pf[6] = 0x0000FF; }
}

static void fill_desc(Surf *s, SD *d, int with_ptr) {
    DWORD size = d->dwSize == sizeof(SD) ? sizeof(SD) : 0x6c;
    memset(d, 0, size);
    d->dwSize = size;
    d->dwFlags = DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT;
    d->dwWidth = s->w; d->dwHeight = s->h; d->lPitch = s->pitch;
    fill_pf(d->pf, s->bpp);
    d->caps[0] = s->caps;
    if (s->nchain) { d->dwFlags |= DDSD_BACKBUFFERCOUNT; d->dwBackBufferCount = s->nchain; }
    if (s->has_ck_src) { d->dwFlags |= DDSD_CKSRCBLT; d->ckSrcBlt[0] = s->ck_src[0]; d->ckSrcBlt[1] = s->ck_src[1]; }
    if (s->has_ck_dst) { d->dwFlags |= DDSD_CKDESTBLT; d->ckDestBlt[0] = s->ck_dst[0]; d->ckDestBlt[1] = s->ck_dst[1]; }
    if (with_ptr) { d->dwFlags |= DDSD_LPSURFACE; d->lpSurface = s->bits; }
}

static int surf_alloc(Surf *s) {
    struct { BITMAPINFOHEADER h; DWORD m[256]; } bi;
    memset(&bi, 0, sizeof bi);
    bi.h.biSize = sizeof bi.h;
    bi.h.biWidth = s->w;
    bi.h.biHeight = -s->h;
    bi.h.biPlanes = 1;
    bi.h.biBitCount = (WORD)s->bpp;
    if (s->bpp == 16) { bi.h.biCompression = BI_BITFIELDS; bi.m[0] = 0xF800; bi.m[1] = 0x07E0; bi.m[2] = 0x001F; }
    else if (s->bpp == 8) { bi.h.biClrUsed = 256; for (int k = 0; k < 256; k++) bi.m[k] = k * 0x010101; }
    s->dib = CreateDIBSection(NULL, (BITMAPINFO *)&bi, DIB_RGB_COLORS, (void **)&s->bits, NULL, 0);
    if (!s->dib) return 0;
    s->pitch = ((s->w * s->bpp + 31) / 32) * 4;
    memset(s->bits, 0, (size_t)s->pitch * s->h);
    return 1;
}

static Surf *surf_new(DD *dd, int w, int h, int bpp, DWORD caps) {
    Surf *s = calloc(1, sizeof *s);
    s->vt7 = vt_s7; s->vt1 = vt_s1; s->ref = 1; s->dd = dd;
    s->w = w; s->h = h; s->bpp = bpp; s->caps = caps;
    if (!surf_alloc(s)) { rt_log("ddraw: CreateDIBSection %dx%dx%d failed", w, h, bpp); free(s); return NULL; }
    s->next = g_surfaces; g_surfaces = s;
    return s;
}

static void surf_free(Surf *s) {
    for (Surf **p = &g_surfaces; *p; p = &(*p)->next)
        if (*p == s) { *p = s->next; break; }
    if (g_primary == s) g_primary = NULL;
    if (s->dc) { SelectObject(s->dc, s->dc_old); DeleteDC(s->dc); }
    if (s->dib) DeleteObject(s->dib);
    free(s);
}

static void present_primary(void) {
    Surf *p = g_primary;
    if (!p) return;
    GdiFlush();
    present_frame(p->bits, p->pitch, p->w, p->h, p->bpp);
    g_dirty = 0;
    g_last_present = GetTickCount();
}

/* called from the game's message loop when it is idle */
void ddraw_idle(void) {
    if (g_dirty && GetTickCount() - g_last_present >= 8) present_primary();
}

/* RECOMP_BLTLOG=1: log every drawing op aimed at the flip chain for a few in-game frames */
static int g_bltlog = -1, g_logframes;
static int bltlog_on(Surf *d) {
    if (g_bltlog < 0) g_bltlog = getenv("RECOMP_BLTLOG") != NULL;
    if (!g_bltlog || !g_primary || g_primary->w < 1920 || g_logframes < 400 || g_logframes > 403) return 0;
    return d == g_primary || d->owner == g_primary;
}
static void bltlog(const char *op, Surf *d, Surf *s, const RECT *sr, const RECT *dr, DWORD flags) {
    if (!bltlog_on(d)) return;
    {   /* plausible return addresses on the guest stack: a poor man's backtrace */
        CPU *c = rt_cpu();
        char buf[256]; int n = 0, k = 0;
        for (u32 a = c->esp; a < c->esp + 0x600 && k < 12; a += 4) {
            u32 v = RD32(a);
            if (v > 0x401000 && v < 0x538000) {
                u8 b5 = *(u8 *)(uintptr_t)(v - 5), b6 = *(u8 *)(uintptr_t)(v - 6), b2 = *(u8 *)(uintptr_t)(v - 2), b3 = *(u8 *)(uintptr_t)(v - 3);
                if (b5 == 0xE8 || (b6 == 0xFF) || (b2 == 0xFF) || (b3 == 0xFF)) { n += snprintf(buf + n, sizeof buf - n, " %06X", v); k++; }
            }
        }
        rt_log("BS%s", buf);
    }
    rt_log("BL f%d %s from %08X dst(%ld,%ld,%ld,%ld) src %dx%d (%ld,%ld,%ld,%ld) fl %lX", g_logframes, op, RD32(rt_cpu()->esp),
           dr ? dr->left : -1, dr ? dr->top : -1, dr ? dr->right : -1, dr ? dr->bottom : -1, s ? s->w : 0, s ? s->h : 0,
           sr ? sr->left : -1, sr ? sr->top : -1, sr ? sr->right : -1, sr ? sr->bottom : -1, flags);
}

static void touched(Surf *d, const RECT *r) {
    if (d != g_primary) return;
    if (r && r->left <= 0 && r->top <= 0 && r->right >= d->w && r->bottom >= d->h) present_primary();
    else g_dirty = 1;
}

/* ------------------------------------------------------------- blitter */
static inline u32 px_get(const u8 *p, int bp) { return bp == 2 ? *(const u16 *)p : bp == 4 ? *(const u32 *)p : bp == 1 ? *p : (u32)(p[0] | p[1] << 8 | p[2] << 16); }
static inline void px_put(u8 *p, int bp, u32 v) {
    if (bp == 2) *(u16 *)p = (u16)v;
    else if (bp == 4) *(u32 *)p = v;
    else if (bp == 1) *p = (u8)v;
    else { p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); }
}

static void fill_rect(Surf *d, RECT r, u32 color) {
    if (r.left < 0) r.left = 0;
    if (r.top < 0) r.top = 0;
    if (r.right > d->w) r.right = d->w;
    if (r.bottom > d->h) r.bottom = d->h;
    int bp = d->bpp / 8;
    for (int y = r.top; y < r.bottom; y++) {
        u8 *row = d->bits + (size_t)y * d->pitch + (size_t)r.left * bp;
        int n = r.right - r.left;
        if (bp == 2) { u16 *q = (u16 *)row, v = (u16)color; for (int x = 0; x < n; x++) q[x] = v; }
        else if (bp == 4) { u32 *q = (u32 *)row; for (int x = 0; x < n; x++) q[x] = color; }
        else for (int x = 0; x < n; x++) px_put(row + x * bp, bp, color);
    }
}

/* same-size copy; key modes: 0 none, 1 source key range, 2 dest key range */
static void copy_rect(Surf *d, int dx, int dy, Surf *s, RECT sr, int keymode, const DWORD *key) {
    int sx = sr.left, sy = sr.top, w = sr.right - sr.left, h = sr.bottom - sr.top;
    if (dx < 0) { sx -= dx; w += dx; dx = 0; }
    if (dy < 0) { sy -= dy; h += dy; dy = 0; }
    if (sx < 0) { dx -= sx; w += sx; sx = 0; }
    if (sy < 0) { dy -= sy; h += sy; sy = 0; }
    if (dx + w > d->w) w = d->w - dx;
    if (dy + h > d->h) h = d->h - dy;
    if (sx + w > s->w) w = s->w - sx;
    if (sy + h > s->h) h = s->h - sy;
    if (w <= 0 || h <= 0 || d->bpp != s->bpp) return;
    int bp = d->bpp / 8;
    int y0 = 0, y1 = h, step = 1;
    if (s == d && dy > sy) { y0 = h - 1; y1 = -1; step = -1; }   /* overlapping: copy bottom-up */
    u32 lo = key ? key[0] : 0, hi = key ? key[1] : 0;
    if (hi < lo) hi = lo;
    for (int y = y0; y != y1; y += step) {
        u8 *dp = d->bits + (size_t)(dy + y) * d->pitch + (size_t)dx * bp;
        const u8 *sp = s->bits + (size_t)(sy + y) * s->pitch + (size_t)sx * bp;
        if (!keymode) { memmove(dp, sp, (size_t)w * bp); continue; }
        if (bp == 2 && keymode == 1 && lo == hi) {
            u16 *q = (u16 *)dp; const u16 *p = (const u16 *)sp; u16 k = (u16)lo;
            if (s == d && dx > sx) { for (int x = w - 1; x >= 0; x--) if (p[x] != k) q[x] = p[x]; }
            else for (int x = 0; x < w; x++) { u16 v = p[x]; q[x] = v != k ? v : q[x]; }
            continue;
        }
        for (int x = 0; x < w; x++) {
            u32 v = px_get(sp + x * bp, bp);
            if (keymode == 1 && v >= lo && v <= hi) continue;
            if (keymode == 2) { u32 dv = px_get(dp + x * bp, bp); if (dv < lo || dv > hi) continue; }
            px_put(dp + x * bp, bp, v);
        }
    }
}

/* nearest-neighbour stretch with optional source key and mirroring */
static void stretch_rect(Surf *d, RECT dr, Surf *s, RECT sr, int keymode, const DWORD *key, DWORD fx) {
    int dw = dr.right - dr.left, dh = dr.bottom - dr.top, sw = sr.right - sr.left, sh = sr.bottom - sr.top;
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0 || d->bpp != s->bpp) return;
    int bp = d->bpp / 8;
    u32 lo = key ? key[0] : 0, hi = key ? key[1] : 0;
    if (hi < lo) hi = lo;
    int x0 = dr.left < 0 ? 0 : dr.left, x1 = dr.right > d->w ? d->w : dr.right;
    int y0 = dr.top < 0 ? 0 : dr.top, y1 = dr.bottom > d->h ? d->h : dr.bottom;
    if (x0 >= x1 || y0 >= y1) return;
    /* precompute the source column of every destination column */
    int *cols = malloc(sizeof(int) * (x1 - x0));
    for (int x = x0; x < x1; x++) {
        int i = (int)(((long long)(x - dr.left) * 2 + 1) * sw / (2LL * dw));
        if (fx & DDBLTFX_MIRRORLEFTRIGHT) i = sw - 1 - i;
        int c = sr.left + i;
        cols[x - x0] = c < 0 ? 0 : c >= s->w ? s->w - 1 : c;
    }
    for (int y = y0; y < y1; y++) {
        int j = (int)(((long long)(y - dr.top) * 2 + 1) * sh / (2LL * dh));
        if (fx & DDBLTFX_MIRRORUPDOWN) j = sh - 1 - j;
        int sy = sr.top + j;
        if (sy < 0) sy = 0;
        if (sy >= s->h) sy = s->h - 1;
        const u8 *srow = s->bits + (size_t)sy * s->pitch;
        u8 *drow = d->bits + (size_t)y * d->pitch;
        if (bp == 2 && !keymode) {
            u16 *q = (u16 *)drow; const u16 *p = (const u16 *)srow;
            for (int x = x0; x < x1; x++) q[x] = p[cols[x - x0]];
            continue;
        }
        for (int x = x0; x < x1; x++) {
            u32 v = px_get(srow + (size_t)cols[x - x0] * bp, bp);
            if (keymode == 1 && v >= lo && v <= hi) continue;
            if (keymode == 2) { u32 dv = px_get(drow + (size_t)x * bp, bp); if (dv < lo || dv > hi) continue; }
            px_put(drow + (size_t)x * bp, bp, v);
        }
    }
    free(cols);
}

/* ======================================================= IDirectDraw* */
static HRESULT WINAPI dd_QueryInterface(void *This, REFIID riid, void **out) {
    DD *dd = DDof(This);
    if (!out) return E_POINTER;
    *out = NULL;
    if (IsEqualGUID(riid, &IID_IDirectDraw7) || IsEqualGUID(riid, &IID_IDirectDraw4)) *out = &dd->vt7;
    else if (IsEqualGUID(riid, &IID_IDirectDraw2)) *out = &dd->vt2;
    else if (IsEqualGUID(riid, &IID_IDirectDraw) || IsEqualGUID(riid, &IID_IUnknown)) *out = &dd->vt1;
    else {
        rt_log("ddraw: IDirectDraw::QueryInterface unsupported {%08lX-%04X}", riid->Data1, riid->Data2);
        return E_NOINTERFACE;
    }
    dd->ref++;
    return S_OK;
}
static ULONG WINAPI dd_AddRef(void *This) { return ++DDof(This)->ref; }
static ULONG WINAPI dd_Release(void *This) {
    DD *dd = DDof(This);
    LONG r = --dd->ref;
    if (r <= 0) { ONCE("IDirectDraw released"); return 0; }   /* keep the object: cheap, and safe */
    return r;
}
static HRESULT WINAPI dd_Compact(void *This) { (void)This; return DD_OK; }

static HRESULT WINAPI dd_CreateClipper(void *This, DWORD flags, void **out, void *outer) {
    (void)This; (void)flags; (void)outer;
    Clipper *c = calloc(1, sizeof *c);
    c->vt = vt_clip; c->ref = 1;
    *out = c;
    return DD_OK;
}
static HRESULT WINAPI dd_CreatePalette(void *This, DWORD flags, PALETTEENTRY *e, void **out, void *outer) {
    (void)This; (void)outer;
    Palette *p = calloc(1, sizeof *p);
    p->vt = vt_pal; p->ref = 1; p->caps = flags;
    if (e) memcpy(p->e, e, (flags & DDPCAPS_8BIT) || !flags ? 256 * 4 : 16 * 4);
    *out = p;
    return DD_OK;
}

static HRESULT create_surface(DD *dd, SD *d, void **out, int v7) {
    if (!d || !out) return DDERR_INVALIDPARAMS;
    DWORD caps = (d->dwFlags & DDSD_CAPS) ? d->caps[0] : 0;
    int w, h, bpp = g_disp.vbpp ? g_disp.vbpp : 16;
    if (caps & DDSCAPS_PRIMARYSURFACE) { w = g_disp.vw; h = g_disp.vh; }
    else {
        if (!(d->dwFlags & DDSD_WIDTH) || !(d->dwFlags & DDSD_HEIGHT)) return DDERR_INVALIDPARAMS;
        w = d->dwWidth; h = d->dwHeight;
        if ((d->dwFlags & DDSD_PIXELFORMAT) && (d->pf[1] & DDPF_RGB) && d->pf[3]) bpp = d->pf[3];
    }
    if (!(caps & (DDSCAPS_SYSTEMMEMORY | DDSCAPS_VIDEOMEMORY))) caps |= DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM;
    int nback = (caps & DDSCAPS_PRIMARYSURFACE) && (d->dwFlags & DDSD_BACKBUFFERCOUNT) ? (int)d->dwBackBufferCount : 0;
    if (nback > 3) nback = 3;
    if (nback) caps |= DDSCAPS_FRONTBUFFER | DDSCAPS_FLIP | DDSCAPS_COMPLEX;
    if (caps & DDSCAPS_PRIMARYSURFACE) caps |= DDSCAPS_VISIBLE;
    Surf *s = surf_new(dd, w, h, bpp, caps);
    if (!s) return DDERR_OUTOFMEMORY;
    if (d->dwFlags & DDSD_CKSRCBLT) { s->has_ck_src = 1; s->ck_src[0] = d->ckSrcBlt[0]; s->ck_src[1] = d->ckSrcBlt[1]; }
    if (d->dwFlags & DDSD_CKDESTBLT) { s->has_ck_dst = 1; s->ck_dst[0] = d->ckDestBlt[0]; s->ck_dst[1] = d->ckDestBlt[1]; }
    for (int k = 0; k < nback; k++) {
        DWORD bc = DDSCAPS_FLIP | DDSCAPS_COMPLEX | DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM | (k == 0 ? DDSCAPS_BACKBUFFER : 0);
        Surf *b = surf_new(dd, w, h, bpp, bc);
        if (!b) return DDERR_OUTOFMEMORY;
        b->owner = s;
        s->chain[s->nchain++] = b;
    }
    if (caps & DDSCAPS_PRIMARYSURFACE) {
        g_primary = s;
        rt_log("ddraw: primary %dx%dx%d, %d back buffer(s)", w, h, bpp, nback);
    }
    *out = v7 ? (void *)&s->vt7 : (void *)&s->vt1;
    return DD_OK;
}
static HRESULT WINAPI dd_CreateSurface7(void *This, SD *d, void **out, void *outer) { (void)outer; return create_surface(DDof(This), d, out, 1); }
static HRESULT WINAPI dd_CreateSurface1(void *This, SD *d, void **out, void *outer) { (void)outer; return create_surface(DDof(This), d, out, 0); }

static HRESULT WINAPI dd_DuplicateSurface(void *This, void *src, void **out) {
    Surf *s = Sof(src);
    if (!s) return DDERR_INVALIDPARAMS;
    Surf *n = surf_new(DDof(This), s->w, s->h, s->bpp, s->caps & ~(DDSCAPS_PRIMARYSURFACE | DDSCAPS_FRONTBUFFER | DDSCAPS_BACKBUFFER | DDSCAPS_FLIP | DDSCAPS_COMPLEX | DDSCAPS_VISIBLE));
    if (!n) return DDERR_OUTOFMEMORY;
    memcpy(n->bits, s->bits, (size_t)s->pitch * s->h);
    n->has_ck_src = s->has_ck_src; memcpy(n->ck_src, s->ck_src, 8);
    *out = iface_like(n, src);
    return DD_OK;
}

static const int k_modes[][2] = {{640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 1024},
                                 {1600, 900}, {1920, 1080}, {2560, 1440}, {0, 0}};
static HRESULT enum_modes(DWORD cb, DWORD ctx, int v7) {
    CPU *c = rt_cpu();
    int mw = g_disp.mon.right - g_disp.mon.left, mh = g_disp.mon.bottom - g_disp.mon.top;
    int list[16][2], n = 0;
    for (int k = 0; k_modes[k][0]; k++)
        if (k_modes[k][0] <= mw && k_modes[k][1] <= mh) { list[n][0] = k_modes[k][0]; list[n][1] = k_modes[k][1]; n++; }
    /* the game's native slot (resolution table entry 3, see the 0x5985b0 override) */
    int tw = (int)RD32(0x5b22d0 + 0x2c * 3), th = (int)RD32(0x5b22d0 + 0x2c * 3 + 4);
    int dup = 0;
    for (int k = 0; k < n; k++) dup |= list[k][0] == tw && list[k][1] == th;
    if (!dup && tw > 0 && th > 0) { list[n][0] = tw; list[n][1] = th; n++; }
    static SD d;                     /* static: guest code reads it during the callback */
    for (int b = 0; b < 2; b++)
        for (int k = 0; k < n; k++) {
            memset(&d, 0, sizeof d);
            d.dwSize = v7 ? sizeof(SD) : 0x6c;
            d.dwFlags = DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE;
            d.dwWidth = list[k][0]; d.dwHeight = list[k][1];
            int bpp = b ? 32 : 16;
            d.lPitch = d.dwWidth * bpp / 8;
            d.dwRefreshRate = 60;
            fill_pf(d.pf, bpp);
            u32 args[2] = {(u32)(uintptr_t)&d, ctx};
            if (!rt_guest_call(c, cb, args, 2)) return DD_OK;
        }
    return DD_OK;
}
static HRESULT WINAPI dd_EnumDisplayModes7(void *This, DWORD flags, SD *d, void *ctx, void *cb) {
    (void)This; (void)flags; (void)d;
    return enum_modes((u32)(uintptr_t)cb, (u32)(uintptr_t)ctx, 1);
}
static HRESULT WINAPI dd_EnumDisplayModes1(void *This, DWORD flags, SD *d, void *ctx, void *cb) {
    (void)This; (void)flags; (void)d;
    return enum_modes((u32)(uintptr_t)cb, (u32)(uintptr_t)ctx, 0);
}
static HRESULT WINAPI dd_EnumSurfaces(void *This, DWORD flags, SD *d, void *ctx, void *cb) {
    (void)This; (void)flags; (void)d; (void)ctx; (void)cb;
    ONCE("EnumSurfaces (not enumerated)");
    return DD_OK;
}
static HRESULT WINAPI dd_FlipToGDISurface(void *This) { (void)This; return DD_OK; }

static void fill_caps(DDCAPS *k) {
    DWORD size = k->dwSize;
    if (size < 4 || size > sizeof(DDCAPS)) size = sizeof(DDCAPS);
    DDCAPS t;
    memset(&t, 0, sizeof t);
    t.dwSize = size;
    t.dwCaps = DDCAPS_BLT | DDCAPS_BLTCOLORFILL | DDCAPS_BLTSTRETCH | DDCAPS_COLORKEY | DDCAPS_CANBLTSYSMEM | DDCAPS_BLTFOURCC * 0;
    t.dwCaps2 = DDCAPS2_WIDESURFACES;
    t.dwCKeyCaps = DDCKEYCAPS_SRCBLT | DDCKEYCAPS_DESTBLT;
    t.dwFXCaps = DDFXCAPS_BLTSTRETCHX | DDFXCAPS_BLTSTRETCHY | DDFXCAPS_BLTSHRINKX | DDFXCAPS_BLTSHRINKY | DDFXCAPS_BLTMIRRORLEFTRIGHT | DDFXCAPS_BLTMIRRORUPDOWN;
    t.dwPalCaps = DDPCAPS_8BIT;
    t.dwVidMemTotal = 512u << 20;
    t.dwVidMemFree = 480u << 20;
    t.ddsCaps.dwCaps = DDSCAPS_BACKBUFFER | DDSCAPS_FLIP | DDSCAPS_FRONTBUFFER | DDSCAPS_OFFSCREENPLAIN | DDSCAPS_PRIMARYSURFACE |
                       DDSCAPS_SYSTEMMEMORY | DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM | DDSCAPS_COMPLEX;
    memcpy(k, &t, size);
}
static HRESULT WINAPI dd_GetCaps(void *This, DDCAPS *drv, DDCAPS *hel) {
    (void)This;
    if (drv) fill_caps(drv);
    if (hel) fill_caps(hel);
    return DD_OK;
}
static HRESULT WINAPI dd_GetDisplayMode(void *This, SD *d) {
    (void)This;
    if (!d) return DDERR_INVALIDPARAMS;
    DWORD size = d->dwSize == sizeof(SD) ? sizeof(SD) : 0x6c;
    memset(d, 0, size);
    d->dwSize = size;
    d->dwFlags = DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE;
    d->dwWidth = g_disp.vw; d->dwHeight = g_disp.vh;
    d->lPitch = g_disp.vw * g_disp.vbpp / 8;
    d->dwRefreshRate = 60;
    fill_pf(d->pf, g_disp.vbpp);
    return DD_OK;
}
static HRESULT WINAPI dd_GetFourCCCodes(void *This, DWORD *n, DWORD *codes) { (void)This; (void)codes; if (n) *n = 0; return DD_OK; }
static HRESULT WINAPI dd_GetGDISurface7(void *This, void **out) {
    (void)This;
    if (!g_primary) return DDERR_NOTFOUND;
    g_primary->ref++;
    *out = &g_primary->vt7;
    return DD_OK;
}
static HRESULT WINAPI dd_GetGDISurface1(void *This, void **out) {
    (void)This;
    if (!g_primary) return DDERR_NOTFOUND;
    g_primary->ref++;
    *out = &g_primary->vt1;
    return DD_OK;
}
static HRESULT WINAPI dd_GetMonitorFrequency(void *This, DWORD *f) { (void)This; if (f) *f = 60; return DD_OK; }
static HRESULT WINAPI dd_GetScanLine(void *This, DWORD *l) { (void)This; if (l) *l = 0; return DD_OK; }
static HRESULT WINAPI dd_GetVerticalBlankStatus(void *This, BOOL *b) { (void)This; if (b) *b = TRUE; return DD_OK; }
static HRESULT WINAPI dd_Initialize(void *This, GUID *g) { (void)This; (void)g; return DD_OK; }
static HRESULT WINAPI dd_RestoreDisplayMode(void *This) { (void)This; return DD_OK; }
static HRESULT WINAPI dd_SetCooperativeLevel(void *This, HWND hwnd, DWORD flags) {
    DD *dd = DDof(This);
    dd->hwnd = hwnd; dd->coop = flags;
    rt_log("ddraw: SetCooperativeLevel(%p, %lX)", (void *)hwnd, flags);
    if (hwnd) disp_attach_window(hwnd);    /* always fullscreen on the target monitor */
    return DD_OK;
}
static HRESULT set_mode(DWORD w, DWORD h, DWORD bpp) {
    rt_log("ddraw: SetDisplayMode(%lu, %lu, %lu)", w, h, bpp);
    if (!w || !h || w > 16384 || h > 16384) return DDERR_INVALIDMODE;
    disp_set_mode((int)w, (int)h, bpp ? (int)bpp : 16);
    if (g_disp.hwnd) disp_attach_window(g_disp.hwnd);
    return DD_OK;
}
static HRESULT WINAPI dd_SetDisplayMode1(void *This, DWORD w, DWORD h, DWORD bpp) { (void)This; return set_mode(w, h, bpp); }
static HRESULT WINAPI dd_SetDisplayMode7(void *This, DWORD w, DWORD h, DWORD bpp, DWORD rate, DWORD flags) {
    (void)This; (void)rate; (void)flags;
    return set_mode(w, h, bpp);
}
static HRESULT WINAPI dd_WaitForVerticalBlank(void *This, DWORD flags, HANDLE ev) {
    (void)This; (void)ev;
    if (flags & DDWAITVB_BLOCKBEGIN) present_wait_vblank();
    return DD_OK;
}
static HRESULT WINAPI dd_GetAvailableVidMem(void *This, void *caps, DWORD *total, DWORD *freem) {
    (void)This; (void)caps;
    if (total) *total = 512u << 20;
    if (freem) *freem = 480u << 20;
    return DD_OK;
}
static HRESULT WINAPI dd_GetSurfaceFromDC(void *This, HDC dc, void **out) {
    (void)This;
    for (Surf *s = g_surfaces; s; s = s->next)
        if (s->dc == dc) { s->ref++; *out = &s->vt7; return DD_OK; }
    return DDERR_NOTFOUND;
}
static HRESULT WINAPI dd_RestoreAllSurfaces(void *This) { (void)This; return DD_OK; }
static HRESULT WINAPI dd_TestCooperativeLevel(void *This) { (void)This; return DD_OK; }
static HRESULT WINAPI dd_GetDeviceIdentifier(void *This, DDDEVICEIDENTIFIER2 *id, DWORD flags) {
    (void)This; (void)flags;
    if (!id) return DDERR_INVALIDPARAMS;
    memset(id, 0, sizeof *id);
    lstrcpyA(id->szDriver, "recomp");
    lstrcpyA(id->szDescription, "Recompiled native DirectDraw");
    return DD_OK;
}
static HRESULT WINAPI dd_StartModeTest(void *This, SIZE *m, DWORD n, DWORD f) { (void)This; (void)m; (void)n; (void)f; return DDERR_UNSUPPORTED; }
static HRESULT WINAPI dd_EvaluateMode(void *This, DWORD f, DWORD *t) { (void)This; (void)f; (void)t; return DDERR_UNSUPPORTED; }

/* ================================================ IDirectDrawSurface* */
static HRESULT WINAPI s_QueryInterface(void *This, REFIID riid, void **out) {
    Surf *s = Sof(This);
    if (!out) return E_POINTER;
    *out = NULL;
    if (IsEqualGUID(riid, &IID_IDirectDrawSurface7) || IsEqualGUID(riid, &IID_IDirectDrawSurface4)) *out = &s->vt7;
    else if (IsEqualGUID(riid, &IID_IDirectDrawSurface) || IsEqualGUID(riid, &IID_IDirectDrawSurface2) ||
             IsEqualGUID(riid, &IID_IDirectDrawSurface3) || IsEqualGUID(riid, &IID_IUnknown)) *out = &s->vt1;
    else {
        rt_log("ddraw: IDirectDrawSurface::QueryInterface unsupported {%08lX-%04X}", riid->Data1, riid->Data2);
        return E_NOINTERFACE;
    }
    s->ref++;
    return S_OK;
}
static ULONG WINAPI s_AddRef(void *This) { return ++Sof(This)->ref; }
static ULONG WINAPI s_Release(void *This) {
    Surf *s = Sof(This);
    LONG r = --s->ref;
    if (r > 0) return r;
    if (s->owner) return 0;            /* back buffers live as long as their primary */
    for (int k = 0; k < s->nchain; k++) surf_free(s->chain[k]);
    surf_free(s);
    return 0;
}
static HRESULT WINAPI s_AddAttachedSurface(void *This, void *a) { (void)This; (void)a; ONCE("AddAttachedSurface"); return DD_OK; }
static HRESULT WINAPI s_AddOverlayDirtyRect(void *This, RECT *r) { (void)This; (void)r; return DDERR_UNSUPPORTED; }

static HRESULT WINAPI s_Blt(void *This, RECT *dst, void *src, RECT *srcr, DWORD flags, DWORD *fx) {
    Surf *d = Sof(This), *s = Sof(src);
    RECT dr;
    if (dst) dr = *dst; else SetRect(&dr, 0, 0, d->w, d->h);
    if (flags & DDBLT_COLORFILL) {
        if (!fx) return DDERR_INVALIDPARAMS;
        GdiFlush();
        bltlog("fill", d, NULL, NULL, &dr, fx[20]);
        fill_rect(d, dr, fx[20]);
        touched(d, &dr);
        return DD_OK;
    }
    if (!s) { if (flags & ~(DDBLT_WAIT | DDBLT_ASYNC | DDBLT_DONOTWAIT)) ONCE("Blt without source"); return DD_OK; }
    RECT sr;
    if (srcr) sr = *srcr; else SetRect(&sr, 0, 0, s->w, s->h);
    int keymode = 0;
    const DWORD *key = NULL;
    if (flags & DDBLT_KEYSRCOVERRIDE) { keymode = 1; key = fx + 23; }
    else if ((flags & DDBLT_KEYSRC) && s->has_ck_src) { keymode = 1; key = s->ck_src; }
    else if (flags & DDBLT_KEYDESTOVERRIDE) { keymode = 2; key = fx + 21; }
    else if ((flags & DDBLT_KEYDEST) && d->has_ck_dst) { keymode = 2; key = d->ck_dst; }
    DWORD mirror = (flags & DDBLT_DDFX) && fx ? fx[1] & (DDBLTFX_MIRRORLEFTRIGHT | DDBLTFX_MIRRORUPDOWN) : 0;
    bltlog("blt", d, s, &sr, &dr, flags);
    GdiFlush();
    if (!mirror && dr.right - dr.left == sr.right - sr.left && dr.bottom - dr.top == sr.bottom - sr.top)
        copy_rect(d, dr.left, dr.top, s, sr, keymode, key);
    else
        stretch_rect(d, dr, s, sr, keymode, key, mirror);
    touched(d, &dr);
    return DD_OK;
}
static HRESULT WINAPI s_BltBatch(void *This, void *b, DWORD n, DWORD f) { (void)This; (void)b; (void)n; (void)f; return DDERR_UNSUPPORTED; }
static HRESULT WINAPI s_BltFast(void *This, DWORD x, DWORD y, void *src, RECT *srcr, DWORD trans) {
    Surf *d = Sof(This), *s = Sof(src);
    if (!s) return DDERR_INVALIDPARAMS;
    RECT sr;
    if (srcr) sr = *srcr; else SetRect(&sr, 0, 0, s->w, s->h);
    int keymode = 0;
    const DWORD *key = NULL;
    if ((trans & DDBLTFAST_SRCCOLORKEY) && s->has_ck_src) { keymode = 1; key = s->ck_src; }
    else if ((trans & DDBLTFAST_DESTCOLORKEY) && d->has_ck_dst) { keymode = 2; key = d->ck_dst; }
    GdiFlush();
    RECT dr = {(LONG)x, (LONG)y, (LONG)x + sr.right - sr.left, (LONG)y + sr.bottom - sr.top};
    bltlog("fast", d, s, &sr, &dr, trans);
    copy_rect(d, (int)x, (int)y, s, sr, keymode, key);
    touched(d, &dr);
    return DD_OK;
}
static HRESULT WINAPI s_DeleteAttachedSurface(void *This, DWORD f, void *a) { (void)This; (void)f; (void)a; return DD_OK; }
static HRESULT WINAPI s_EnumAttachedSurfaces(void *This, void *ctx, void *cb) {
    Surf *s = Sof(This);
    CPU *c = rt_cpu();
    static SD d;
    for (int k = 0; k < s->nchain; k++) {
        Surf *b = s->chain[k];
        b->ref++;
        d.dwSize = is7(This) ? sizeof(SD) : 0x6c;
        fill_desc(b, &d, 0);
        u32 args[3] = {(u32)(uintptr_t)iface_like(b, This), (u32)(uintptr_t)&d, (u32)(uintptr_t)ctx};
        if (!rt_guest_call(c, (u32)(uintptr_t)cb, args, 3)) break;
    }
    return DD_OK;
}
static HRESULT WINAPI s_EnumOverlayZOrders(void *This, DWORD f, void *ctx, void *cb) { (void)This; (void)f; (void)ctx; (void)cb; return DD_OK; }

static void swap_buf(Surf *a, Surf *b) {
    u8 *bits = a->bits; HBITMAP dib = a->dib; HDC dc = a->dc; HGDIOBJ old = a->dc_old;
    a->bits = b->bits; a->dib = b->dib; a->dc = b->dc; a->dc_old = b->dc_old;
    b->bits = bits; b->dib = dib; b->dc = dc; b->dc_old = old;
}
static HRESULT WINAPI s_Flip(void *This, void *override, DWORD flags) {
    (void)override; (void)flags;
    Surf *s = Sof(This);
    Surf *p = s->owner ? s->owner : s;
    if (!p->nchain) return DDERR_NOTFLIPPABLE;
    GdiFlush();
    /* the primary object shows the first back buffer's memory; the chain rotates */
    for (int k = 0; k < p->nchain; k++) swap_buf(p, p->chain[k]);
    if (p->w >= 1920) g_logframes++;
    if (p == g_primary) present_primary();
    return DD_OK;
}
static HRESULT WINAPI s_GetAttachedSurface(void *This, DWORD *caps, void **out) {
    Surf *s = Sof(This);
    if (!caps || !out) return DDERR_INVALIDPARAMS;
    DWORD want = caps[0];
    Surf *p = s->owner ? s->owner : s;
    Surf *hit = NULL;
    if (!s->owner && s->nchain && (want & (DDSCAPS_BACKBUFFER | DDSCAPS_FLIP))) hit = s->chain[0];
    else if (s->owner && (want & DDSCAPS_FLIP)) {
        for (int k = 0; k < p->nchain; k++)
            if (p->chain[k] == s) { hit = k + 1 < p->nchain ? p->chain[k + 1] : p; break; }
    }
    if (!hit) { rt_log("ddraw: GetAttachedSurface(caps %lX) not found", want); return DDERR_NOTFOUND; }
    hit->ref++;
    *out = iface_like(hit, This);
    return DD_OK;
}
static HRESULT WINAPI s_GetBltStatus(void *This, DWORD f) { (void)This; (void)f; return DD_OK; }
static HRESULT WINAPI s_GetCaps(void *This, DWORD *caps) {
    Surf *s = Sof(This);
    if (!caps) return DDERR_INVALIDPARAMS;
    caps[0] = s->caps;
    if (is7(This)) caps[1] = caps[2] = caps[3] = 0;
    return DD_OK;
}
static HRESULT WINAPI s_GetClipper(void *This, void **out) {
    Surf *s = Sof(This);
    if (!s->clipper) return DDERR_NOCLIPPERATTACHED;
    ((Clipper *)s->clipper)->ref++;
    *out = s->clipper;
    return DD_OK;
}
static HRESULT WINAPI s_GetColorKey(void *This, DWORD flags, DWORD *key) {
    Surf *s = Sof(This);
    if (!key) return DDERR_INVALIDPARAMS;
    if (flags & DDCKEY_SRCBLT) { if (!s->has_ck_src) return DDERR_NOCOLORKEY; key[0] = s->ck_src[0]; key[1] = s->ck_src[1]; return DD_OK; }
    if (flags & DDCKEY_DESTBLT) { if (!s->has_ck_dst) return DDERR_NOCOLORKEY; key[0] = s->ck_dst[0]; key[1] = s->ck_dst[1]; return DD_OK; }
    return DDERR_UNSUPPORTED;
}
static HRESULT WINAPI s_GetDC(void *This, HDC *out) {
    Surf *s = Sof(This);
    if (!out) return DDERR_INVALIDPARAMS;
    bltlog("getdc", s, NULL, NULL, NULL, 0);
    if (!s->dc) {
        s->dc = CreateCompatibleDC(NULL);
        s->dc_old = SelectObject(s->dc, s->dib);
    } else SelectObject(s->dc, s->dib);    /* the DIB may have changed hands in a Flip */
    *out = s->dc;
    return DD_OK;
}
static HRESULT WINAPI s_GetFlipStatus(void *This, DWORD f) { (void)This; (void)f; return DD_OK; }
static HRESULT WINAPI s_GetOverlayPosition(void *This, LONG *x, LONG *y) { (void)This; (void)x; (void)y; return DDERR_NOTAOVERLAYSURFACE; }
static HRESULT WINAPI s_GetPalette(void *This, void **out) {
    Surf *s = Sof(This);
    if (!s->palette) return DDERR_NOPALETTEATTACHED;
    ((Palette *)s->palette)->ref++;
    *out = s->palette;
    return DD_OK;
}
static HRESULT WINAPI s_GetPixelFormat(void *This, DWORD *pf) {
    if (!pf) return DDERR_INVALIDPARAMS;
    fill_pf(pf, Sof(This)->bpp);
    return DD_OK;
}
static HRESULT WINAPI s_GetSurfaceDesc(void *This, SD *d) {
    if (!d) return DDERR_INVALIDPARAMS;
    fill_desc(Sof(This), d, 0);
    return DD_OK;
}
static HRESULT WINAPI s_Initialize(void *This, void *dd, SD *d) { (void)This; (void)dd; (void)d; return DDERR_ALREADYINITIALIZED; }
static HRESULT WINAPI s_IsLost(void *This) { (void)This; return DD_OK; }
static HRESULT WINAPI s_Lock(void *This, RECT *r, SD *d, DWORD flags, HANDLE ev) {
    (void)flags; (void)ev;
    Surf *s = Sof(This);
    if (!d) return DDERR_INVALIDPARAMS;
    GdiFlush();
    bltlog("lock", s, NULL, NULL, r, flags);
    fill_desc(s, d, 1);
    if (r) d->lpSurface = s->bits + (size_t)r->top * s->pitch + (size_t)r->left * (s->bpp / 8);
    return DD_OK;
}
static HRESULT WINAPI s_ReleaseDC(void *This, HDC dc) {
    (void)dc;
    Surf *s = Sof(This);
    GdiFlush();
    touched(s, NULL);
    return DD_OK;
}
static HRESULT WINAPI s_Restore(void *This) { (void)This; return DD_OK; }
static HRESULT WINAPI s_SetClipper(void *This, void *clip) {
    Surf *s = Sof(This);
    if (clip) ((Clipper *)clip)->ref++;
    s->clipper = clip;
    return DD_OK;
}
static HRESULT WINAPI s_SetColorKey(void *This, DWORD flags, DWORD *key) {
    Surf *s = Sof(This);
    if (flags & DDCKEY_SRCBLT) {
        s->has_ck_src = key != NULL;
        if (key) { s->ck_src[0] = key[0]; s->ck_src[1] = (flags & DDCKEY_COLORSPACE) ? key[1] : key[0]; }
    } else if (flags & DDCKEY_DESTBLT) {
        s->has_ck_dst = key != NULL;
        if (key) { s->ck_dst[0] = key[0]; s->ck_dst[1] = (flags & DDCKEY_COLORSPACE) ? key[1] : key[0]; }
    } else ONCE("SetColorKey overlay key ignored");
    return DD_OK;
}
static HRESULT WINAPI s_SetOverlayPosition(void *This, LONG x, LONG y) { (void)This; (void)x; (void)y; return DDERR_NOTAOVERLAYSURFACE; }
static HRESULT WINAPI s_SetPalette(void *This, void *pal) {
    Surf *s = Sof(This);
    if (pal) ((Palette *)pal)->ref++;
    s->palette = pal;
    return DD_OK;
}
static HRESULT WINAPI s_Unlock(void *This, void *r) {
    (void)r;
    touched(Sof(This), NULL);
    return DD_OK;
}
static HRESULT WINAPI s_UpdateOverlay(void *This, RECT *a, void *b, RECT *c_, DWORD f, void *fx) { (void)This; (void)a; (void)b; (void)c_; (void)f; (void)fx; return DDERR_NOTAOVERLAYSURFACE; }
static HRESULT WINAPI s_UpdateOverlayDisplay(void *This, DWORD f) { (void)This; (void)f; return DDERR_NOTAOVERLAYSURFACE; }
static HRESULT WINAPI s_UpdateOverlayZOrder(void *This, DWORD f, void *r) { (void)This; (void)f; (void)r; return DDERR_NOTAOVERLAYSURFACE; }
static HRESULT WINAPI s_GetDDInterface(void *This, void **out) {
    Surf *s = Sof(This);
    if (!out) return DDERR_INVALIDPARAMS;
    s->dd->ref++;
    *out = is7(This) ? (void *)&s->dd->vt7 : (void *)&s->dd->vt1;
    return DD_OK;
}
static HRESULT WINAPI s_PageLock(void *This, DWORD f) { (void)This; (void)f; return DD_OK; }
static HRESULT WINAPI s_PageUnlock(void *This, DWORD f) { (void)This; (void)f; return DD_OK; }
static HRESULT WINAPI s_SetSurfaceDesc(void *This, SD *d, DWORD f) { (void)This; (void)d; (void)f; ONCE("SetSurfaceDesc unsupported"); return DDERR_UNSUPPORTED; }
static HRESULT WINAPI s_SetPrivateData(void *This, REFGUID g, void *p, DWORD n, DWORD f) { (void)This; (void)g; (void)p; (void)n; (void)f; return DD_OK; }
static HRESULT WINAPI s_GetPrivateData(void *This, REFGUID g, void *p, DWORD *n) { (void)This; (void)g; (void)p; (void)n; return DDERR_NOTFOUND; }
static HRESULT WINAPI s_FreePrivateData(void *This, REFGUID g) { (void)This; (void)g; return DD_OK; }
static HRESULT WINAPI s_GetUniquenessValue(void *This, DWORD *v) { (void)This; if (v) *v = 1; return DD_OK; }
static HRESULT WINAPI s_ChangeUniquenessValue(void *This) { (void)This; return DD_OK; }
static HRESULT WINAPI s_SetPriority(void *This, DWORD p) { (void)This; (void)p; return DD_OK; }
static HRESULT WINAPI s_GetPriority(void *This, DWORD *p) { (void)This; if (p) *p = 0; return DD_OK; }
static HRESULT WINAPI s_SetLOD(void *This, DWORD l) { (void)This; (void)l; return DD_OK; }
static HRESULT WINAPI s_GetLOD(void *This, DWORD *l) { (void)This; if (l) *l = 0; return DD_OK; }

/* ===================================================== clipper / palette */
static HRESULT WINAPI c_QueryInterface(void *This, REFIID riid, void **out) {
    if (IsEqualGUID(riid, &IID_IDirectDrawClipper) || IsEqualGUID(riid, &IID_IUnknown)) { ((Clipper *)This)->ref++; *out = This; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI c_AddRef(void *This) { return ++((Clipper *)This)->ref; }
static ULONG WINAPI c_Release(void *This) { LONG r = --((Clipper *)This)->ref; return r > 0 ? r : 0; }
static HRESULT WINAPI c_GetClipList(void *This, RECT *r, void *list, DWORD *size) { (void)This; (void)r; (void)list; (void)size; return DDERR_NOCLIPLIST; }
static HRESULT WINAPI c_GetHWnd(void *This, HWND *h) { *h = ((Clipper *)This)->hwnd; return DD_OK; }
static HRESULT WINAPI c_Initialize(void *This, void *dd, DWORD f) { (void)This; (void)dd; (void)f; return DD_OK; }
static HRESULT WINAPI c_IsClipListChanged(void *This, BOOL *b) { (void)This; if (b) *b = FALSE; return DD_OK; }
static HRESULT WINAPI c_SetClipList(void *This, void *list, DWORD f) { (void)This; (void)list; (void)f; return DD_OK; }
static HRESULT WINAPI c_SetHWnd(void *This, DWORD f, HWND h) { (void)f; ((Clipper *)This)->hwnd = h; return DD_OK; }

static HRESULT WINAPI p_QueryInterface(void *This, REFIID riid, void **out) {
    if (IsEqualGUID(riid, &IID_IDirectDrawPalette) || IsEqualGUID(riid, &IID_IUnknown)) { ((Palette *)This)->ref++; *out = This; return S_OK; }
    *out = NULL;
    return E_NOINTERFACE;
}
static ULONG WINAPI p_AddRef(void *This) { return ++((Palette *)This)->ref; }
static ULONG WINAPI p_Release(void *This) { LONG r = --((Palette *)This)->ref; return r > 0 ? r : 0; }
static HRESULT WINAPI p_GetCaps(void *This, DWORD *c_) { *c_ = ((Palette *)This)->caps; return DD_OK; }
static HRESULT WINAPI p_GetEntries(void *This, DWORD f, DWORD base, DWORD n, PALETTEENTRY *e) {
    (void)f;
    if (base + n > 256) return DDERR_INVALIDPARAMS;
    memcpy(e, ((Palette *)This)->e + base, n * 4);
    return DD_OK;
}
static HRESULT WINAPI p_Initialize(void *This, void *dd, DWORD f, PALETTEENTRY *e) { (void)This; (void)dd; (void)f; (void)e; return DD_OK; }
static HRESULT WINAPI p_SetEntries(void *This, DWORD f, DWORD base, DWORD n, PALETTEENTRY *e) {
    (void)f;
    if (base + n > 256) return DDERR_INVALIDPARAMS;
    memcpy(((Palette *)This)->e + base, e, n * 4);
    return DD_OK;
}

/* ============================================================== vtables */
static void build_vtables(void) {
    static int done;
    if (done) return;
    done = 1;
    void *dd_common[23] = {
        dd_QueryInterface, dd_AddRef, dd_Release, dd_Compact, dd_CreateClipper, dd_CreatePalette, dd_CreateSurface1,
        dd_DuplicateSurface, dd_EnumDisplayModes1, dd_EnumSurfaces, dd_FlipToGDISurface, dd_GetCaps, dd_GetDisplayMode,
        dd_GetFourCCCodes, dd_GetGDISurface1, dd_GetMonitorFrequency, dd_GetScanLine, dd_GetVerticalBlankStatus,
        dd_Initialize, dd_RestoreDisplayMode, dd_SetCooperativeLevel, dd_SetDisplayMode1, dd_WaitForVerticalBlank};
    memcpy(vt_dd1, dd_common, sizeof dd_common);
    memcpy(vt_dd2, dd_common, sizeof dd_common);
    vt_dd2[21] = dd_SetDisplayMode7;
    vt_dd2[23] = dd_GetAvailableVidMem;
    memcpy(vt_dd7, vt_dd2, sizeof vt_dd2);
    vt_dd7[6] = dd_CreateSurface7;
    vt_dd7[8] = dd_EnumDisplayModes7;
    vt_dd7[14] = dd_GetGDISurface7;
    vt_dd7[24] = dd_GetSurfaceFromDC; vt_dd7[25] = dd_RestoreAllSurfaces; vt_dd7[26] = dd_TestCooperativeLevel;
    vt_dd7[27] = dd_GetDeviceIdentifier; vt_dd7[28] = dd_StartModeTest; vt_dd7[29] = dd_EvaluateMode;

    void *s_all[49] = {
        s_QueryInterface, s_AddRef, s_Release, s_AddAttachedSurface, s_AddOverlayDirtyRect, s_Blt, s_BltBatch, s_BltFast,
        s_DeleteAttachedSurface, s_EnumAttachedSurfaces, s_EnumOverlayZOrders, s_Flip, s_GetAttachedSurface,
        s_GetBltStatus, s_GetCaps, s_GetClipper, s_GetColorKey, s_GetDC, s_GetFlipStatus, s_GetOverlayPosition,
        s_GetPalette, s_GetPixelFormat, s_GetSurfaceDesc, s_Initialize, s_IsLost, s_Lock, s_ReleaseDC, s_Restore,
        s_SetClipper, s_SetColorKey, s_SetOverlayPosition, s_SetPalette, s_Unlock, s_UpdateOverlay,
        s_UpdateOverlayDisplay, s_UpdateOverlayZOrder, s_GetDDInterface, s_PageLock, s_PageUnlock, s_SetSurfaceDesc,
        s_SetPrivateData, s_GetPrivateData, s_FreePrivateData, s_GetUniquenessValue, s_ChangeUniquenessValue,
        s_SetPriority, s_GetPriority, s_SetLOD, s_GetLOD};
    memcpy(vt_s7, s_all, sizeof vt_s7);
    memcpy(vt_s1, s_all, sizeof vt_s1);

    void *clip[9] = {c_QueryInterface, c_AddRef, c_Release, c_GetClipList, c_GetHWnd, c_Initialize, c_IsClipListChanged, c_SetClipList, c_SetHWnd};
    memcpy(vt_clip, clip, sizeof clip);
    void *pal[7] = {p_QueryInterface, p_AddRef, p_Release, p_GetCaps, p_GetEntries, p_Initialize, p_SetEntries};
    memcpy(vt_pal, pal, sizeof pal);
}

/* Is this guest pointer one of our surfaces? (used by the video player) */
int ddraw_surface_info(u32 iface, u8 **bits, int *pitch, int *w, int *h, int *bpp) {
    Surf *s = Sof((void *)(uintptr_t)iface);
    if (!s) return 0;
    GdiFlush();
    *bits = s->bits; *pitch = s->pitch; *w = s->w; *h = s->h; *bpp = s->bpp;
    return 1;
}

/* ====================================================== guest overrides */
/* DirectDrawCreateEx(GUID *, void **out, REFIID, IUnknown *) -- the wrapper's
 * replacement, overridden at the game's import stub 0x5051a6, which jumps there */
void OVERRIDE(0x5051a6) {
    u32 out = ARG(1), iid = ARG(2);
    build_vtables();
    DD *dd = calloc(1, sizeof *dd);
    dd->vt7 = vt_dd7; dd->vt1 = vt_dd1; dd->vt2 = vt_dd2; dd->ref = 1;
    void *iface = &dd->vt7;
    if (iid) {
        const GUID *g = (const GUID *)(uintptr_t)iid;
        if (IsEqualGUID(g, &IID_IDirectDraw)) iface = &dd->vt1;
        else if (IsEqualGUID(g, &IID_IDirectDraw2)) iface = &dd->vt2;
    }
    if (out) WR32(out, (u32)(uintptr_t)iface);
    rt_log("ddraw: native DirectDrawCreateEx -> %p", iface);
    HLE_RET(DD_OK, 4);
}

/* The wrapper fills a 4-entry resolution table {w, h, wide, name[32]} that the
 * game's options use: slots 0-2 keep the game's fixed 640/800/1024 layouts,
 * slot 3 (originally 1280x1024, the layout the game re-anchors by height) is
 * the target monitor's native resolution. */
void OVERRIDE(0x5985b0) {
    static const u32 base = 0x5b22d0;
    int mw, mh;
    disp_game_mode(&mw, &mh);                               /* monitor size plus the UI strip's own rows */
    const char *env = getenv("RECOMP_RES");                 /* e.g. RECOMP_RES=2560x1440 */
    if (env) { int a, b; if (sscanf(env, "%dx%d", &a, &b) == 2 && a >= 1024 && b >= 768) { mw = a; mh = b; } }
    int ent[4][3] = {{640, 480, 0}, {800, 600, 0}, {1024, 768, 0}, {mw, mh, (long long)mw * 3 != (long long)mh * 4}};
    for (int k = 0; k < 4; k++) {
        u8 *e = (u8 *)(uintptr_t)(base + 0x2c * k);
        memset(e, 0, 0x2c);
        WR32((u32)(uintptr_t)e, ent[k][0]);
        WR32((u32)(uintptr_t)e + 4, ent[k][1]);
        WR32((u32)(uintptr_t)e + 8, ent[k][2]);
        snprintf((char *)e + 12, 32, "%d x %d", k == 3 ? g_disp.mon.right - g_disp.mon.left : ent[k][0],
                 k == 3 ? g_disp.mon.bottom - g_disp.mon.top : ent[k][1]);
    }
    rt_log("ddraw: resolution table: 640x480, 800x600, 1024x768, %dx%d", mw, mh);
    c->esp += 4;
}
