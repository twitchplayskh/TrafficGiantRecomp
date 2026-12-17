/* DirectDraw for the portable runtime: runtime/ddraw.c's design (surfaces in memory, blits
 * in C, the visible surface handed to the presenter, no mode change ever) with everything
 * the game touches in guest memory: the COM objects, their vtables (native markers) and the
 * surfaces' pixels, which the game writes directly after Lock(). */
#include "port.h"

#define ONCE(what) do { static int once_; if (!once_) { once_ = 1; rt_log("ddraw: %s", what); } } while (0)
volatile u32 g_dd_calls, g_dd_presents;
#define METHOD(name, n) static u32 name##_(CPU *c); static void LIFTED name(CPU *c) { g_dd_calls++; u32 r_ = name##_(c); HLE_RET(r_, n); } static u32 name##_(CPU *c)

enum {
    DD_OK = 0, E_NOINTERFACE = 0x80004002u, DDERR_INVALIDPARAMS = 0x80070057u, DDERR_OUTOFMEMORY = 0x8007000Eu,
    DDERR_NOTFOUND = 0x887600FFu, DDERR_UNSUPPORTED = 0x80004001u, DDERR_INVALIDMODE = 0x88760078u,
    DDERR_NOTFLIPPABLE = 0x887601A0u, DDERR_NOCOLORKEY = 0x887600D7u, DDERR_NOCLIPPERATTACHED = 0x88760245u,
    DDERR_NOPALETTEATTACHED = 0x887600EBu, DDERR_NOTAOVERLAYSURFACE = 0x88760244u, DDERR_ALREADYINITIALIZED = 0x88760005u,
    DDERR_NOCLIPLIST = 0x887600CDu,
};
enum { DDSD_CAPS = 1, DDSD_HEIGHT = 2, DDSD_WIDTH = 4, DDSD_PITCH = 8, DDSD_BACKBUFFERCOUNT = 0x20, DDSD_LPSURFACE = 0x800,
       DDSD_PIXELFORMAT = 0x1000, DDSD_CKDESTBLT = 0x4000, DDSD_CKSRCBLT = 0x10000, DDSD_REFRESHRATE = 0x40000 };
enum { DDSCAPS_BACKBUFFER = 4, DDSCAPS_COMPLEX = 8, DDSCAPS_FLIP = 0x10, DDSCAPS_FRONTBUFFER = 0x20, DDSCAPS_OFFSCREENPLAIN = 0x40,
       DDSCAPS_PRIMARYSURFACE = 0x200, DDSCAPS_SYSTEMMEMORY = 0x800, DDSCAPS_VIDEOMEMORY = 0x4000, DDSCAPS_VISIBLE = 0x8000,
       DDSCAPS_LOCALVIDMEM = 0x10000000 };
enum { DDBLT_ASYNC = 0x200, DDBLT_COLORFILL = 0x400, DDBLT_DDFX = 0x800, DDBLT_KEYDEST = 0x2000, DDBLT_KEYDESTOVERRIDE = 0x4000,
       DDBLT_KEYSRC = 0x8000, DDBLT_KEYSRCOVERRIDE = 0x10000, DDBLT_WAIT = 0x1000000, DDBLT_DONOTWAIT = 0x8000000 };
enum { MIRROR_LR = 2, MIRROR_UD = 4 };
enum { DDCKEY_COLORSPACE = 1, DDCKEY_DESTBLT = 2, DDCKEY_SRCBLT = 8 };

/* GUIDs, told apart by their first dword */
enum { G_DD = 0x6C14DB80, G_DD2 = 0xB3A6F3E0, G_DD4 = 0x9C59509A, G_DD7 = 0x15E65EC0, G_S1 = 0x6C14DB81, G_S2 = 0x57805885,
       G_S3 = 0xDA044E00, G_S4 = 0x0B2B8630, G_S7 = 0x06675A80, G_CLIP = 0x6C14DB85, G_PAL = 0x6C14DB84, G_UNK = 0 };

typedef struct Surf Surf;
typedef struct { u32 g; u32 ref; u32 hwnd, coop; } DD;          /* guest object: vt7, vt1, vt2 */
struct Surf {
    u32 g;                       /* guest object: vt7 (DDSURFACEDESC2 interfaces), vt1, index */
    u32 ref;
    DD *dd;
    int w, h, bpp, pitch;
    u32 bits;                    /* guest address of the pixels */
    u32 caps;
    int has_ck_src, has_ck_dst;
    u32 ck_src[2], ck_dst[2];
    Surf *chain[3];
    int nchain;
    Surf *owner;
    u32 clipper, palette;        /* guest objects */
    int alive;
};
#define MAXSURF 4096
static Surf *g_surf[MAXSURF];
static int g_nsurf;
static DD *g_dd[16];
static int g_ndd;
static Surf *g_primary;
static int g_dirty;
static u32 g_last_present;
static u32 vt_dd7, vt_dd1, vt_dd2, vt_s7, vt_s1, vt_clip, vt_pal;
static int g_ddlog = -1;   /* RECOMP_DDLOG: surfaces, locks and blits (the first few thousand) */
static int ddlog(void) { static int n; if (g_ddlog < 0) g_ddlog = getenv("RECOMP_DDLOG") != NULL; return g_ddlog && n++ < 400000; }
#define SID(x) ((x) ? (int)RD32((x)->g + 8) : -1)

static DD *DDof(u32 i) {
    if (!i) return NULL;
    u32 vt = RD32(i), base = vt == vt_dd7 ? i : vt == vt_dd1 ? i - 4 : vt == vt_dd2 ? i - 8 : 0;
    if (!base) return NULL;
    u32 k = RD32(base + 12);
    return k < (u32)g_ndd ? g_dd[k] : NULL;
}
static Surf *Sof(u32 i) {
    if (!i) return NULL;
    u32 vt = RD32(i), base = vt == vt_s7 ? i : vt == vt_s1 ? i - 4 : 0;
    if (!base) return NULL;
    u32 k = RD32(base + 8);
    return k < (u32)g_nsurf && g_surf[k] && g_surf[k]->alive ? g_surf[k] : NULL;
}
static int is7(u32 i) { return i && RD32(i) == vt_s7; }
static u32 iface_like(Surf *s, u32 like) { return is7(like) ? s->g : s->g + 4; }

/* ------------------------------------------------------------ helpers */
static void fill_pf(u32 pf, int bpp) {
    memset(G2H(pf), 0, 32);
    WR32(pf, 32);
    WR32(pf + 4, 0x40 | (bpp == 8 ? 0x20 : 0));
    WR32(pf + 12, (u32)bpp);
    if (bpp == 16) { WR32(pf + 16, 0xF800); WR32(pf + 20, 0x07E0); WR32(pf + 24, 0x001F); }
    else if (bpp >= 24) { WR32(pf + 16, 0xFF0000); WR32(pf + 20, 0x00FF00); WR32(pf + 24, 0x0000FF); }
}
static void fill_desc(Surf *s, u32 d, int with_ptr) {
    u32 size = RD32(d) == 0x7C ? 0x7C : 0x6C;
    memset(G2H(d), 0, size);
    WR32(d, size);
    u32 fl = DDSD_CAPS | DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT;
    WR32(d + 8, (u32)s->h); WR32(d + 12, (u32)s->w); WR32(d + 16, (u32)s->pitch);
    fill_pf(d + 0x48, s->bpp);
    WR32(d + 0x68, s->caps);
    if (s->nchain) { fl |= DDSD_BACKBUFFERCOUNT; WR32(d + 0x14, (u32)s->nchain); }
    if (s->has_ck_src) { fl |= DDSD_CKSRCBLT; WR32(d + 0x40, s->ck_src[0]); WR32(d + 0x44, s->ck_src[1]); }
    if (s->has_ck_dst) { fl |= DDSD_CKDESTBLT; WR32(d + 0x30, s->ck_dst[0]); WR32(d + 0x34, s->ck_dst[1]); }
    if (with_ptr) { fl |= DDSD_LPSURFACE; WR32(d + 0x24, s->bits); }
    WR32(d + 4, fl);
}

/* Surface pixels get their own memory, as Windows' DIB sections do, with room on both sides:
 * the game draws a little outside its surfaces at times (rows above the top), which on Windows
 * lands in unused page slack and here must not reach the heap. Freed blocks are kept for reuse. */
typedef struct { u32 base, size; } BitsBlock;
static BitsBlock g_free_bits[32];
static int g_nfree_bits;
static u32 bits_margin(u32 pitch) { u32 m = 16 * pitch; return m < 0x10000u ? 0x10000u : (m + 0xFFFFu) & ~0xFFFFu; }
static u32 bits_alloc(u32 pitch, u32 h) {
    u32 m = bits_margin(pitch), size = ((pitch * h + 0xFFFFu) & ~0xFFFFu) + 2 * m;
    for (int k = 0; k < g_nfree_bits; k++)
        if (g_free_bits[k].size == size) {
            u32 b = g_free_bits[k].base;
            g_free_bits[k] = g_free_bits[--g_nfree_bits];
            memset(G2H(b), 0, size);
            return b + m;
        }
    u32 b = gvirt_alloc(size);
    return b ? b + m : 0;
}
static void bits_free(u32 bits, u32 pitch, u32 h) {
    u32 m = bits_margin(pitch), size = ((pitch * h + 0xFFFFu) & ~0xFFFFu) + 2 * m;
    if (g_nfree_bits < 32) g_free_bits[g_nfree_bits++] = (BitsBlock){bits - m, size};
}

static Surf *surf_new(DD *dd, int w, int h, int bpp, u32 caps) {
    int k = -1;
    for (int j = 0; j < g_nsurf; j++) if (!g_surf[j]) { k = j; break; }
    if (k < 0) { if (g_nsurf >= MAXSURF) return NULL; k = g_nsurf++; }
    Surf *s = calloc(1, sizeof *s);
    s->ref = 1; s->dd = dd; s->w = w; s->h = h; s->bpp = bpp; s->caps = caps; s->alive = 1;
    s->pitch = ((w * bpp + 31) / 32) * 4;
    s->bits = bits_alloc((u32)s->pitch, (u32)h);
    s->g = gheap_alloc(16, 1);
    if (!s->bits || !s->g) { rt_log("ddraw: out of memory for a %dx%dx%d surface", w, h, bpp); free(s); return NULL; }
    WR32(s->g, vt_s7); WR32(s->g + 4, vt_s1); WR32(s->g + 8, (u32)k);
    g_surf[k] = s;
    return s;
}
static void surf_free(Surf *s) {
    if (g_primary == s) g_primary = NULL;
    u32 k = RD32(s->g + 8);
    if (k < MAXSURF) g_surf[k] = NULL;
    WR32(s->g, 0); WR32(s->g + 4, 0);
    bits_free(s->bits, (u32)s->pitch, (u32)s->h);
    s->alive = 0;
    free(s);   /* the guest object stays (16 bytes), so a stale pointer finds no surface */
}

static inline u8 *PX(Surf *s, int x, int y) { return (u8 *)G2H(s->bits) + (size_t)y * s->pitch + (size_t)x * (s->bpp / 8); }
static void present_primary(void) {
    Surf *p = g_primary;
    if (!p) return;
    g_dd_presents++;
    static u32 lastbox;
    if (getenv("RECOMP_WATCH") && p->bpp == 16 && (u32)SDL_GetTicks() - lastbox > 5000 && p->h > 160) {
        lastbox = (u32)SDL_GetTicks();
        int x0 = 99999, y0 = 99999, x1 = -1, y1 = -1, n = 0;
        for (int y = p->h - 160; y < p->h; y++) for (int x = 0; x < p->w; x++)
            if (*(u16 *)PX(p, x, y) == 0xFFFF) { n++; if (x < x0) x0 = x; if (y < y0) y0 = y; if (x > x1) x1 = x; if (y > y1) y1 = y; }
        rt_log("watch: frame %dx%d, %d white pixels in the bar, box %d,%d-%d,%d", p->w, p->h, n, x0, y0, x1, y1);
    }
    present_frame(G2H(p->bits), p->pitch, p->w, p->h, p->bpp);
    g_dirty = 0;
    g_last_present = (u32)SDL_GetTicks();
}
static void dump_surfaces(void) {   /* RECOMP_SHOTDIR/dump: every 16-bit surface as surf_N.bmp */
    static const char *dir; static int init;
    if (!init) { init = 1; dir = getenv("RECOMP_SHOTDIR"); }
    if (!dir) return;
    char p[1024];
    snprintf(p, sizeof p, "%s/dump", dir);
    FILE *f = fopen(p, "rb");
    if (!f) return;
    fclose(f); remove(p);
    for (int k = 0; k < g_nsurf; k++) {
        Surf *s = g_surf[k];
        if (!s || s->bpp != 16) continue;
        SDL_Surface *ss = SDL_CreateSurfaceFrom(s->w, s->h, SDL_PIXELFORMAT_RGB565, G2H(s->bits), s->pitch);
        if (!ss) continue;
        snprintf(p, sizeof p, "%s/surf_%d.bmp", dir, k);
        SDL_SaveBMP(ss, p);
        SDL_DestroySurface(ss);
    }
}
void ddraw_idle(void) {
    dump_surfaces();
    u32 since = (u32)SDL_GetTicks() - g_last_present;
    if ((g_dirty && since >= 8) || since >= 250) present_primary();   /* also a refresh while the game draws nothing */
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
        u8 *row = PX(d, r.left, y);
        int n = r.right - r.left;
        if (bp == 2) { u16 *q = (u16 *)row, v = (u16)color; for (int x = 0; x < n; x++) q[x] = v; }
        else if (bp == 4) { u32 *q = (u32 *)row; for (int x = 0; x < n; x++) q[x] = color; }
        else for (int x = 0; x < n; x++) px_put(row + x * bp, bp, color);
    }
}
static void copy_rect(Surf *d, int dx, int dy, Surf *s, RECT sr, int keymode, const u32 *key) {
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
    if (s == d && dy > sy) { y0 = h - 1; y1 = -1; step = -1; }
    u32 lo = key ? key[0] : 0, hi = key ? key[1] : 0;
    if (hi < lo) hi = lo;
    for (int y = y0; y != y1; y += step) {
        u8 *dp = PX(d, dx, dy + y);
        const u8 *sp = PX(s, sx, sy + y);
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
static void stretch_rect(Surf *d, RECT dr, Surf *s, RECT sr, int keymode, const u32 *key, u32 fx) {
    int dw = dr.right - dr.left, dh = dr.bottom - dr.top, sw = sr.right - sr.left, sh = sr.bottom - sr.top;
    if (dw <= 0 || dh <= 0 || sw <= 0 || sh <= 0 || d->bpp != s->bpp) return;
    int bp = d->bpp / 8;
    u32 lo = key ? key[0] : 0, hi = key ? key[1] : 0;
    if (hi < lo) hi = lo;
    int x0 = dr.left < 0 ? 0 : dr.left, x1 = dr.right > d->w ? d->w : dr.right;
    int y0 = dr.top < 0 ? 0 : dr.top, y1 = dr.bottom > d->h ? d->h : dr.bottom;
    if (x0 >= x1 || y0 >= y1) return;
    int *cols = malloc(sizeof(int) * (x1 - x0));
    for (int x = x0; x < x1; x++) {
        int i = (int)(((long long)(x - dr.left) * 2 + 1) * sw / (2LL * dw));
        if (fx & MIRROR_LR) i = sw - 1 - i;
        int cc = sr.left + i;
        cols[x - x0] = cc < 0 ? 0 : cc >= s->w ? s->w - 1 : cc;
    }
    for (int y = y0; y < y1; y++) {
        int j = (int)(((long long)(y - dr.top) * 2 + 1) * sh / (2LL * dh));
        if (fx & MIRROR_UD) j = sh - 1 - j;
        int sy = sr.top + j;
        if (sy < 0) sy = 0;
        if (sy >= s->h) sy = s->h - 1;
        const u8 *srow = PX(s, 0, sy);
        u8 *drow = PX(d, 0, y);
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
static RECT rd_rect(u32 p) { RECT r = {(LONG)RD32(p), (LONG)RD32(p + 4), (LONG)RD32(p + 8), (LONG)RD32(p + 12)}; return r; }

/* ======================================================= IDirectDraw* */
METHOD(dd_QueryInterface, 3) {
    DD *dd = DDof(ARG(0));
    u32 out = ARG(2), g = RD32(ARG(1));
    if (!out) return DDERR_INVALIDPARAMS;
    WR32(out, 0);
    if (g == G_DD7 || g == G_DD4) WR32(out, dd->g);
    else if (g == G_DD2) WR32(out, dd->g + 8);
    else if (g == G_DD || g == G_UNK) WR32(out, dd->g + 4);
    else { rt_log("ddraw: IDirectDraw::QueryInterface unsupported {%08X}", g); return E_NOINTERFACE; }
    dd->ref++;
    return DD_OK;
}
METHOD(dd_AddRef, 1) { return ++DDof(ARG(0))->ref; }
METHOD(dd_Release, 1) { DD *dd = DDof(ARG(0)); if (dd->ref > 1) return --dd->ref; ONCE("IDirectDraw released"); return 0; }
METHOD(dd_Compact, 1) { return DD_OK; }
METHOD(dd_CreateClipper, 4) {
    u32 o = gheap_alloc(16, 1);
    WR32(o, vt_clip); WR32(o + 4, 1);
    WR32(ARG(2), o);
    return DD_OK;
}
METHOD(dd_CreatePalette, 5) {
    u32 flags = ARG(1), e = ARG(2);
    u32 o = gheap_alloc(16 + 1024, 1);
    WR32(o, vt_pal); WR32(o + 4, 1); WR32(o + 8, flags);
    if (e) memcpy(G2H(o + 16), G2H(e), (flags & 4) || !flags ? 1024 : 64);
    WR32(ARG(3), o);
    return DD_OK;
}
static u32 create_surface(DD *dd, u32 d, u32 out, int v7) {
    if (!d || !out) return DDERR_INVALIDPARAMS;
    u32 fl = RD32(d + 4);
    u32 caps = (fl & DDSD_CAPS) ? RD32(d + 0x68) : 0;
    int w, h, bpp = g_disp.vbpp ? g_disp.vbpp : 16;
    if (caps & DDSCAPS_PRIMARYSURFACE) { w = g_disp.vw; h = g_disp.vh; }
    else {
        if (!(fl & DDSD_WIDTH) || !(fl & DDSD_HEIGHT)) return DDERR_INVALIDPARAMS;
        w = (int)RD32(d + 12); h = (int)RD32(d + 8);
        if ((fl & DDSD_PIXELFORMAT) && (RD32(d + 0x48 + 4) & 0x40) && RD32(d + 0x48 + 12)) bpp = (int)RD32(d + 0x48 + 12);
    }
    if (!(caps & (DDSCAPS_SYSTEMMEMORY | DDSCAPS_VIDEOMEMORY))) caps |= DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM;
    int nback = (caps & DDSCAPS_PRIMARYSURFACE) && (fl & DDSD_BACKBUFFERCOUNT) ? (int)RD32(d + 0x14) : 0;
    if (nback > 3) nback = 3;
    if (nback) caps |= DDSCAPS_FRONTBUFFER | DDSCAPS_FLIP | DDSCAPS_COMPLEX;
    if (caps & DDSCAPS_PRIMARYSURFACE) caps |= DDSCAPS_VISIBLE;
    Surf *s = surf_new(dd, w, h, bpp, caps);
    if (!s) return DDERR_OUTOFMEMORY;
    if (fl & DDSD_CKSRCBLT) { s->has_ck_src = 1; s->ck_src[0] = RD32(d + 0x40); s->ck_src[1] = RD32(d + 0x44); }
    if (fl & DDSD_CKDESTBLT) { s->has_ck_dst = 1; s->ck_dst[0] = RD32(d + 0x30); s->ck_dst[1] = RD32(d + 0x34); }
    for (int k = 0; k < nback; k++) {
        u32 bc = DDSCAPS_FLIP | DDSCAPS_COMPLEX | DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM | (k == 0 ? DDSCAPS_BACKBUFFER : 0);
        Surf *b = surf_new(dd, w, h, bpp, bc);
        if (!b) return DDERR_OUTOFMEMORY;
        b->owner = s;
        s->chain[s->nchain++] = b;
    }
    if (ddlog()) rt_log("dd: create %d: %dx%dx%d caps %X flags %X ck %d/%d bits %08X-%08X", SID(s), w, h, bpp, caps, fl, s->has_ck_src, s->has_ck_dst, s->bits, s->bits + s->pitch * h);
    if (caps & DDSCAPS_PRIMARYSURFACE) { g_primary = s; rt_log("ddraw: primary %dx%dx%d, %d back buffer(s)", w, h, bpp, nback); }
    WR32(out, v7 ? s->g : s->g + 4);
    return DD_OK;
}
METHOD(dd_CreateSurface7, 4) { return create_surface(DDof(ARG(0)), ARG(1), ARG(2), 1); }
METHOD(dd_CreateSurface1, 4) { return create_surface(DDof(ARG(0)), ARG(1), ARG(2), 0); }
METHOD(dd_DuplicateSurface, 3) {
    Surf *s = Sof(ARG(1));
    if (!s) return DDERR_INVALIDPARAMS;
    Surf *n = surf_new(DDof(ARG(0)), s->w, s->h, s->bpp, s->caps & ~(DDSCAPS_PRIMARYSURFACE | DDSCAPS_FRONTBUFFER | DDSCAPS_BACKBUFFER | DDSCAPS_FLIP | DDSCAPS_COMPLEX | DDSCAPS_VISIBLE));
    if (!n) return DDERR_OUTOFMEMORY;
    memcpy(G2H(n->bits), G2H(s->bits), (size_t)s->pitch * s->h);
    n->has_ck_src = s->has_ck_src; memcpy(n->ck_src, s->ck_src, 8);
    WR32(ARG(2), iface_like(n, ARG(1)));
    return DD_OK;
}
static const int k_modes[][2] = {{640, 480}, {800, 600}, {1024, 768}, {1280, 720}, {1280, 1024}, {1600, 900}, {1920, 1080}, {2560, 1440}, {0, 0}};
static u32 enum_modes(CPU *c, u32 cb, u32 ctx, int v7) {
    int mw = g_disp.mon.right - g_disp.mon.left, mh = g_disp.mon.bottom - g_disp.mon.top;
    int list[16][2], n = 0;
    for (int k = 0; k_modes[k][0]; k++)
        if (k_modes[k][0] <= mw && k_modes[k][1] <= mh) { list[n][0] = k_modes[k][0]; list[n][1] = k_modes[k][1]; n++; }
    int tw = (int)RD32(0x5b22d0 + 0x2c * 3), th = (int)RD32(0x5b22d0 + 0x2c * 3 + 4), dup = 0;
    for (int k = 0; k < n; k++) dup |= list[k][0] == tw && list[k][1] == th;
    if (!dup && tw > 0 && th > 0) { list[n][0] = tw; list[n][1] = th; n++; }
    static u32 d;
    if (!d) d = gstatic(0x80);
    for (int b = 0; b < 2; b++)
        for (int k = 0; k < n; k++) {
            memset(G2H(d), 0, 0x7C);
            WR32(d, v7 ? 0x7C : 0x6C);
            WR32(d + 4, DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE);
            int bpp = b ? 32 : 16;
            WR32(d + 12, (u32)list[k][0]); WR32(d + 8, (u32)list[k][1]); WR32(d + 16, (u32)(list[k][0] * bpp / 8));
            WR32(d + 0x18, 60);
            fill_pf(d + 0x48, bpp);
            u32 args[2] = {d, ctx};
            if (!rt_guest_call(c, cb, args, 2)) return DD_OK;
        }
    return DD_OK;
}
METHOD(dd_EnumDisplayModes7, 5) { return enum_modes(c, ARG(4), ARG(3), 1); }
METHOD(dd_EnumDisplayModes1, 5) { return enum_modes(c, ARG(4), ARG(3), 0); }
METHOD(dd_EnumSurfaces, 5) { ONCE("EnumSurfaces (not enumerated)"); return DD_OK; }
METHOD(dd_FlipToGDISurface, 1) { return DD_OK; }
static void fill_caps(u32 k) {
    u32 size = RD32(k);
    if (size < 4 || size > 0x17C) size = 0x17C;
    memset(G2H(k), 0, size);
    u8 t[0x17C] = {0};
#define P(o, v) do { u32 v_ = (v); memcpy(t + (o), &v_, 4); } while (0)
    P(0, size);
    P(4, 0x40 | 0x04000000 | 0x200 | 0x400000 | 0x80000000u);   /* BLT, BLTCOLORFILL, BLTSTRETCH, COLORKEY, CANBLTSYSMEM */
    P(8, 0x1000);                                              /* WIDESURFACES */
    P(12, 0x200 | 2);                                          /* key: SRCBLT, DESTBLT */
    P(16, 0x200000 | 0x2000000 | 0x20000 | 0x80000 | 0x10 | 0x20);
    P(24, 4);
    P(0x3C, 512u << 20); P(0x40, 480u << 20);
    P(0x84, DDSCAPS_BACKBUFFER | DDSCAPS_FLIP | DDSCAPS_FRONTBUFFER | DDSCAPS_OFFSCREENPLAIN | DDSCAPS_PRIMARYSURFACE |
            DDSCAPS_SYSTEMMEMORY | DDSCAPS_VIDEOMEMORY | DDSCAPS_LOCALVIDMEM | DDSCAPS_COMPLEX);
#undef P
    memcpy(G2H(k), t, size);
}
METHOD(dd_GetCaps, 3) { if (ARG(1)) fill_caps(ARG(1)); if (ARG(2)) fill_caps(ARG(2)); return DD_OK; }
METHOD(dd_GetDisplayMode, 2) {
    u32 d = ARG(1);
    if (!d) return DDERR_INVALIDPARAMS;
    u32 size = RD32(d) == 0x7C ? 0x7C : 0x6C;
    memset(G2H(d), 0, size);
    WR32(d, size);
    WR32(d + 4, DDSD_HEIGHT | DDSD_WIDTH | DDSD_PITCH | DDSD_PIXELFORMAT | DDSD_REFRESHRATE);
    WR32(d + 12, (u32)g_disp.vw); WR32(d + 8, (u32)g_disp.vh); WR32(d + 16, (u32)(g_disp.vw * g_disp.vbpp / 8));
    WR32(d + 0x18, 60);
    fill_pf(d + 0x48, g_disp.vbpp);
    return DD_OK;
}
METHOD(dd_GetFourCCCodes, 3) { if (ARG(1)) WR32(ARG(1), 0); return DD_OK; }
METHOD(dd_GetGDISurface7, 2) { if (!g_primary) return DDERR_NOTFOUND; g_primary->ref++; WR32(ARG(1), g_primary->g); return DD_OK; }
METHOD(dd_GetGDISurface1, 2) { if (!g_primary) return DDERR_NOTFOUND; g_primary->ref++; WR32(ARG(1), g_primary->g + 4); return DD_OK; }
METHOD(dd_GetMonitorFrequency, 2) { if (ARG(1)) WR32(ARG(1), 60); return DD_OK; }
METHOD(dd_GetScanLine, 2) { if (ARG(1)) WR32(ARG(1), 0); return DD_OK; }
METHOD(dd_GetVerticalBlankStatus, 2) { if (ARG(1)) WR32(ARG(1), 1); return DD_OK; }
METHOD(dd_Initialize, 2) { return DD_OK; }
METHOD(dd_RestoreDisplayMode, 1) { return DD_OK; }
METHOD(dd_SetCooperativeLevel, 3) {
    DD *dd = DDof(ARG(0));
    dd->hwnd = ARG(1); dd->coop = ARG(2);
    rt_log("ddraw: SetCooperativeLevel(%X, %X)", ARG(1), ARG(2));
    if (ARG(1)) disp_attach_window((HWND)(uintptr_t)ARG(1));
    return DD_OK;
}
void port_cursor_refresh(void);
static u32 set_mode(u32 w, u32 h, u32 bpp) {
    rt_log("ddraw: SetDisplayMode(%u, %u, %u)", w, h, bpp);
    if (!w || !h || w > 16384 || h > 16384) return DDERR_INVALIDMODE;
    disp_set_mode((int)w, (int)h, bpp ? (int)bpp : 16);
    if (g_disp.hwnd) disp_attach_window(g_disp.hwnd);
    port_cursor_refresh();
    return DD_OK;
}
METHOD(dd_SetDisplayMode1, 4) { return set_mode(ARG(1), ARG(2), ARG(3)); }
METHOD(dd_SetDisplayMode7, 6) { return set_mode(ARG(1), ARG(2), ARG(3)); }
METHOD(dd_WaitForVerticalBlank, 3) { if (ARG(1) & 1) present_wait_vblank(); return DD_OK; }
METHOD(dd_GetAvailableVidMem, 4) { if (ARG(2)) WR32(ARG(2), 512u << 20); if (ARG(3)) WR32(ARG(3), 480u << 20); return DD_OK; }
METHOD(dd_GetSurfaceFromDC, 3) { return DDERR_NOTFOUND; }
METHOD(dd_RestoreAllSurfaces, 1) { return DD_OK; }
METHOD(dd_TestCooperativeLevel, 1) { return DD_OK; }
METHOD(dd_GetDeviceIdentifier, 3) {
    u32 id = ARG(1);
    if (!id) return DDERR_INVALIDPARAMS;
    memset(G2H(id), 0, 0x438);
    strcpy((char *)G2H(id), "recomp");
    strcpy((char *)G2H(id + 512), "Recompiled native DirectDraw");
    return DD_OK;
}
METHOD(dd_StartModeTest, 4) { return DDERR_UNSUPPORTED; }
METHOD(dd_EvaluateMode, 3) { return DDERR_UNSUPPORTED; }

/* ================================================ IDirectDrawSurface* */
METHOD(s_QueryInterface, 3) {
    Surf *s = Sof(ARG(0));
    u32 out = ARG(2), g = RD32(ARG(1));
    if (!out) return DDERR_INVALIDPARAMS;
    WR32(out, 0);
    if (g == G_S7 || g == G_S4) WR32(out, s->g);
    else if (g == G_S1 || g == G_S2 || g == G_S3 || g == G_UNK) WR32(out, s->g + 4);
    else { rt_log("ddraw: IDirectDrawSurface::QueryInterface unsupported {%08X}", g); return E_NOINTERFACE; }
    s->ref++;
    return DD_OK;
}
METHOD(s_AddRef, 1) { return ++Sof(ARG(0))->ref; }
METHOD(s_Release, 1) {
    Surf *s = Sof(ARG(0));
    if (!s) return 0;
    if (s->ref > 1) return --s->ref;
    if (s->owner) return 0;
    for (int k = 0; k < s->nchain; k++) surf_free(s->chain[k]);
    surf_free(s);
    return 0;
}
METHOD(s_AddAttachedSurface, 2) { ONCE("AddAttachedSurface"); return DD_OK; }
METHOD(s_AddOverlayDirtyRect, 2) { return DDERR_UNSUPPORTED; }
METHOD(s_Blt, 6) {
    Surf *d = Sof(ARG(0)), *s = Sof(ARG(2));
    u32 dst = ARG(1), srcr = ARG(3), flags = ARG(4), fx = ARG(5);
    if (!d) return DDERR_INVALIDPARAMS;
    RECT dr;
    if (dst) dr = rd_rect(dst); else SetRect(&dr, 0, 0, d->w, d->h);
    if (flags & DDBLT_COLORFILL) {
        if (!fx) return DDERR_INVALIDPARAMS;
        if (ddlog()) rt_log("dd: fill %d (%d,%d-%d,%d) %X", SID(d), dr.left, dr.top, dr.right, dr.bottom, RD32(fx + 0x50));
        fill_rect(d, dr, RD32(fx + 0x50));
        touched(d, &dr);
        return DD_OK;
    }
    if (!s) { if (flags & ~(DDBLT_WAIT | DDBLT_ASYNC | DDBLT_DONOTWAIT)) ONCE("Blt without source"); return DD_OK; }
    RECT sr;
    if (srcr) sr = rd_rect(srcr); else SetRect(&sr, 0, 0, s->w, s->h);
    int keymode = 0;
    u32 kb[2];
    const u32 *key = NULL;
    if ((flags & DDBLT_KEYSRCOVERRIDE) && fx) { keymode = 1; kb[0] = RD32(fx + 0x5C); kb[1] = RD32(fx + 0x60); key = kb; }
    else if ((flags & DDBLT_KEYSRC) && s->has_ck_src) { keymode = 1; key = s->ck_src; }
    else if ((flags & DDBLT_KEYDESTOVERRIDE) && fx) { keymode = 2; kb[0] = RD32(fx + 0x54); kb[1] = RD32(fx + 0x58); key = kb; }
    else if ((flags & DDBLT_KEYDEST) && d->has_ck_dst) { keymode = 2; key = d->ck_dst; }
    u32 mirror = (flags & DDBLT_DDFX) && fx ? RD32(fx + 4) & (MIRROR_LR | MIRROR_UD) : 0;
    if (ddlog()) rt_log("dd: blt %d (%d,%d-%d,%d) <- %d (%d,%d-%d,%d) flags %X", SID(d), dr.left, dr.top, dr.right, dr.bottom, SID(s), sr.left, sr.top, sr.right, sr.bottom, flags);
    if (!mirror && dr.right - dr.left == sr.right - sr.left && dr.bottom - dr.top == sr.bottom - sr.top)
        copy_rect(d, dr.left, dr.top, s, sr, keymode, key);
    else
        stretch_rect(d, dr, s, sr, keymode, key, mirror);
    touched(d, &dr);
    return DD_OK;
}
METHOD(s_BltBatch, 4) { return DDERR_UNSUPPORTED; }
METHOD(s_BltFast, 6) {
    Surf *d = Sof(ARG(0)), *s = Sof(ARG(3));
    s32 x = (s32)ARG(1), y = (s32)ARG(2);
    u32 srcr = ARG(4), trans = ARG(5);
    if (!s || !d) return DDERR_INVALIDPARAMS;
    RECT sr;
    if (srcr) sr = rd_rect(srcr); else SetRect(&sr, 0, 0, s->w, s->h);
    int keymode = 0;
    const u32 *key = NULL;
    if ((trans & 1) && s->has_ck_src) { keymode = 1; key = s->ck_src; }
    else if ((trans & 2) && d->has_ck_dst) { keymode = 2; key = d->ck_dst; }
    RECT dr = {x, y, x + sr.right - sr.left, y + sr.bottom - sr.top};
    if (ddlog()) rt_log("dd: bltfast %d (%d,%d) <- %d (%d,%d-%d,%d) trans %X", SID(d), x, y, SID(s), sr.left, sr.top, sr.right, sr.bottom, trans);
    copy_rect(d, x, y, s, sr, keymode, key);
    touched(d, &dr);
    return DD_OK;
}
METHOD(s_DeleteAttachedSurface, 3) { return DD_OK; }
METHOD(s_EnumAttachedSurfaces, 3) {
    Surf *s = Sof(ARG(0));
    u32 ctx = ARG(1), cb = ARG(2);
    static u32 d;
    if (!d) d = gstatic(0x80);
    for (int k = 0; k < s->nchain; k++) {
        Surf *b = s->chain[k];
        b->ref++;
        WR32(d, is7(ARG(0)) ? 0x7C : 0x6C);
        fill_desc(b, d, 0);
        u32 args[3] = {iface_like(b, ARG(0)), d, ctx};
        if (!rt_guest_call(c, cb, args, 3)) break;
    }
    return DD_OK;
}
METHOD(s_EnumOverlayZOrders, 4) { return DD_OK; }
static void swap_buf(Surf *a, Surf *b) { u32 t = a->bits; a->bits = b->bits; b->bits = t; }
METHOD(s_Flip, 3) {
    Surf *s = Sof(ARG(0));
    Surf *p = s->owner ? s->owner : s;
    if (!p->nchain) return DDERR_NOTFLIPPABLE;
    for (int k = 0; k < p->nchain; k++) swap_buf(p, p->chain[k]);
    if (p == g_primary) present_primary();
    return DD_OK;
}
METHOD(s_GetAttachedSurface, 3) {
    Surf *s = Sof(ARG(0));
    u32 caps = ARG(1), out = ARG(2);
    if (!caps || !out) return DDERR_INVALIDPARAMS;
    u32 want = RD32(caps);
    Surf *p = s->owner ? s->owner : s, *hit = NULL;
    if (!s->owner && s->nchain && (want & (DDSCAPS_BACKBUFFER | DDSCAPS_FLIP))) hit = s->chain[0];
    else if (s->owner && (want & DDSCAPS_FLIP)) {
        for (int k = 0; k < p->nchain; k++) if (p->chain[k] == s) { hit = k + 1 < p->nchain ? p->chain[k + 1] : p; break; }
    }
    if (!hit) { rt_log("ddraw: GetAttachedSurface(caps %X) not found", want); return DDERR_NOTFOUND; }
    hit->ref++;
    WR32(out, iface_like(hit, ARG(0)));
    return DD_OK;
}
METHOD(s_GetBltStatus, 2) { return DD_OK; }
METHOD(s_GetCaps, 2) {
    Surf *s = Sof(ARG(0));
    u32 caps = ARG(1);
    if (!caps) return DDERR_INVALIDPARAMS;
    WR32(caps, s->caps);
    if (is7(ARG(0))) { WR32(caps + 4, 0); WR32(caps + 8, 0); WR32(caps + 12, 0); }
    return DD_OK;
}
METHOD(s_GetClipper, 2) { Surf *s = Sof(ARG(0)); if (!s->clipper) return DDERR_NOCLIPPERATTACHED; WR32(s->clipper + 4, RD32(s->clipper + 4) + 1); WR32(ARG(1), s->clipper); return DD_OK; }
METHOD(s_GetColorKey, 3) {
    Surf *s = Sof(ARG(0));
    u32 flags = ARG(1), key = ARG(2);
    if (!key) return DDERR_INVALIDPARAMS;
    if (flags & DDCKEY_SRCBLT) { if (!s->has_ck_src) return DDERR_NOCOLORKEY; WR32(key, s->ck_src[0]); WR32(key + 4, s->ck_src[1]); return DD_OK; }
    if (flags & DDCKEY_DESTBLT) { if (!s->has_ck_dst) return DDERR_NOCOLORKEY; WR32(key, s->ck_dst[0]); WR32(key + 4, s->ck_dst[1]); return DD_OK; }
    return DDERR_UNSUPPORTED;
}
METHOD(s_GetDC, 2) {   /* GDI is not drawn on the port: a placeholder DC */
    Surf *s = Sof(ARG(0));
    if (ddlog()) rt_log("dd: getdc %d", SID(s));
    ONCE("GetDC on a surface (GDI drawing is not shown)");
    if (!ARG(1)) return DDERR_INVALIDPARAMS;
    WR32(ARG(1), 0xDC100000u | RD32(s->g + 8));
    return DD_OK;
}
METHOD(s_GetFlipStatus, 2) { return DD_OK; }
METHOD(s_GetOverlayPosition, 3) { return DDERR_NOTAOVERLAYSURFACE; }
METHOD(s_GetPalette, 2) { Surf *s = Sof(ARG(0)); if (!s->palette) return DDERR_NOPALETTEATTACHED; WR32(s->palette + 4, RD32(s->palette + 4) + 1); WR32(ARG(1), s->palette); return DD_OK; }
METHOD(s_GetPixelFormat, 2) { if (!ARG(1)) return DDERR_INVALIDPARAMS; fill_pf(ARG(1), Sof(ARG(0))->bpp); return DD_OK; }
METHOD(s_GetSurfaceDesc, 2) { if (!ARG(1)) return DDERR_INVALIDPARAMS; fill_desc(Sof(ARG(0)), ARG(1), 0); return DD_OK; }
METHOD(s_Initialize, 3) { return DDERR_ALREADYINITIALIZED; }
METHOD(s_IsLost, 1) { return DD_OK; }
METHOD(s_Lock, 5) {
    Surf *s = Sof(ARG(0));
    u32 r = ARG(1), d = ARG(2);
    if (!d || !s) return DDERR_INVALIDPARAMS;
    fill_desc(s, d, 1);
    if (ddlog()) rt_log("dd: lock %d%s", SID(s), r ? " (rect)" : "");
    if (r) WR32(d + 0x24, s->bits + RD32(r + 4) * (u32)s->pitch + RD32(r) * (u32)(s->bpp / 8));
    return DD_OK;
}
METHOD(s_ReleaseDC, 2) { touched(Sof(ARG(0)), NULL); return DD_OK; }
METHOD(s_Restore, 1) { return DD_OK; }
METHOD(s_SetClipper, 2) { Surf *s = Sof(ARG(0)); if (ARG(1)) WR32(ARG(1) + 4, RD32(ARG(1) + 4) + 1); s->clipper = ARG(1); return DD_OK; }
METHOD(s_SetColorKey, 3) {
    Surf *s = Sof(ARG(0));
    u32 flags = ARG(1), key = ARG(2);
    if (flags & DDCKEY_SRCBLT) {
        s->has_ck_src = key != 0;
        if (key) { s->ck_src[0] = RD32(key); s->ck_src[1] = (flags & DDCKEY_COLORSPACE) ? RD32(key + 4) : RD32(key); }
    } else if (flags & DDCKEY_DESTBLT) {
        s->has_ck_dst = key != 0;
        if (key) { s->ck_dst[0] = RD32(key); s->ck_dst[1] = (flags & DDCKEY_COLORSPACE) ? RD32(key + 4) : RD32(key); }
    } else ONCE("SetColorKey overlay key ignored");
    return DD_OK;
}
METHOD(s_SetOverlayPosition, 3) { return DDERR_NOTAOVERLAYSURFACE; }
METHOD(s_SetPalette, 2) { Surf *s = Sof(ARG(0)); if (ARG(1)) WR32(ARG(1) + 4, RD32(ARG(1) + 4) + 1); s->palette = ARG(1); return DD_OK; }
static void watch_region(Surf *s, u32 ret) {   /* RECOMP_WATCH="x0,y0,x1,y1": log who changes that part of the back buffer */
    static int init; static int wx0, wy0, wx1, wy1; static u64 last;
    if (!init) { init = 1; const char *e = getenv("RECOMP_WATCH"); if (!e || sscanf(e, "%d,%d,%d,%d", &wx0, &wy0, &wx1, &wy1) != 4) wx1 = 0; }
    if (!wx1 || !s || s->h < wy1 || s->w < wx1 || s->bpp != 16) return;
    static u64 lasts[8]; int sid = SID(s); if (sid < 0 || sid > 7) return; last = lasts[sid];
    u64 h = 1469598103934665603ull; u32 white = 0, n = 0;
    for (int y = wy0; y < wy1; y++) for (int x = wx0; x < wx1; x++) { u16 v = *(u16 *)PX(s, x, y); h = (h ^ v) * 1099511628211ull; white += v == 0xFFFF; n++; }
    if (h != last) {
        char st[400]; int o = 0;
        u32 sp = rt_cpu()->esp;
        for (int i = 0, k = 0; i < 300 && k < 14; i++) {
            u32 v = RD32(sp + 4 * i);
            if (v > 0x401000 && v < 0x538000 && RD8(v - 5) == 0xE8) { o += snprintf(st + o, sizeof st - o, " %X", v); k++; }
        }
        rt_log("watch: surface %d changed (%u of %u white), calls:%s", sid, white, n, st);
        lasts[sid] = h;
    }
}
METHOD(s_Unlock, 2) { watch_region(Sof(ARG(0)), RD32(c->esp)); touched(Sof(ARG(0)), NULL); return DD_OK; }
METHOD(s_UpdateOverlay, 6) { return DDERR_NOTAOVERLAYSURFACE; }
METHOD(s_UpdateOverlayDisplay, 2) { return DDERR_NOTAOVERLAYSURFACE; }
METHOD(s_UpdateOverlayZOrder, 3) { return DDERR_NOTAOVERLAYSURFACE; }
METHOD(s_GetDDInterface, 2) {
    Surf *s = Sof(ARG(0));
    if (!ARG(1)) return DDERR_INVALIDPARAMS;
    s->dd->ref++;
    WR32(ARG(1), is7(ARG(0)) ? s->dd->g : s->dd->g + 4);
    return DD_OK;
}
METHOD(s_PageLock, 2) { return DD_OK; }
METHOD(s_PageUnlock, 2) { return DD_OK; }
METHOD(s_SetSurfaceDesc, 3) { ONCE("SetSurfaceDesc unsupported"); return DDERR_UNSUPPORTED; }
METHOD(s_SetPrivateData, 5) { return DD_OK; }
METHOD(s_GetPrivateData, 4) { return DDERR_NOTFOUND; }
METHOD(s_FreePrivateData, 2) { return DD_OK; }
METHOD(s_GetUniquenessValue, 2) { if (ARG(1)) WR32(ARG(1), 1); return DD_OK; }
METHOD(s_ChangeUniquenessValue, 1) { return DD_OK; }
METHOD(s_SetPriority, 2) { return DD_OK; }
METHOD(s_GetPriority, 2) { if (ARG(1)) WR32(ARG(1), 0); return DD_OK; }
METHOD(s_SetLOD, 2) { return DD_OK; }
METHOD(s_GetLOD, 2) { if (ARG(1)) WR32(ARG(1), 0); return DD_OK; }

/* ===================================================== clipper / palette
 * guest objects: clipper {vt, ref, hwnd}, palette {vt, ref, caps, -, entries[256]} */
METHOD(c_QueryInterface, 3) {
    u32 g = RD32(ARG(1));
    if (g == G_CLIP || g == G_UNK) { WR32(ARG(0) + 4, RD32(ARG(0) + 4) + 1); WR32(ARG(2), ARG(0)); return DD_OK; }
    WR32(ARG(2), 0);
    return E_NOINTERFACE;
}
METHOD(c_AddRef, 1) { u32 r = RD32(ARG(0) + 4) + 1; WR32(ARG(0) + 4, r); return r; }
METHOD(c_Release, 1) { u32 r = RD32(ARG(0) + 4); if (r) r--; WR32(ARG(0) + 4, r); return r; }
METHOD(c_GetClipList, 4) { return DDERR_NOCLIPLIST; }
METHOD(c_GetHWnd, 2) { WR32(ARG(1), RD32(ARG(0) + 8)); return DD_OK; }
METHOD(c_Initialize, 3) { return DD_OK; }
METHOD(c_IsClipListChanged, 2) { if (ARG(1)) WR32(ARG(1), 0); return DD_OK; }
METHOD(c_SetClipList, 3) { return DD_OK; }
METHOD(c_SetHWnd, 3) { WR32(ARG(0) + 8, ARG(2)); return DD_OK; }
METHOD(p_QueryInterface, 3) {
    u32 g = RD32(ARG(1));
    if (g == G_PAL || g == G_UNK) { WR32(ARG(0) + 4, RD32(ARG(0) + 4) + 1); WR32(ARG(2), ARG(0)); return DD_OK; }
    WR32(ARG(2), 0);
    return E_NOINTERFACE;
}
METHOD(p_GetCaps, 2) { WR32(ARG(1), RD32(ARG(0) + 8)); return DD_OK; }
METHOD(p_GetEntries, 5) {
    u32 base = ARG(2), n = ARG(3);
    if (base + n > 256) return DDERR_INVALIDPARAMS;
    memcpy(G2H(ARG(4)), G2H(ARG(0) + 16 + 4 * base), n * 4);
    return DD_OK;
}
METHOD(p_Initialize, 4) { return DD_OK; }
METHOD(p_SetEntries, 5) {
    u32 base = ARG(2), n = ARG(3);
    if (base + n > 256) return DDERR_INVALIDPARAMS;
    memcpy(G2H(ARG(0) + 16 + 4 * base), G2H(ARG(4)), n * 4);
    return DD_OK;
}

/* ============================================================== vtables */
static u32 make_vt(GuestFn *f, int n) {
    u32 v = gstatic(4 * (u32)n);
    for (int k = 0; k < n; k++) WR32(v + 4 * k, rt_native_marker(f[k]));
    return v;
}
static void build_vtables(void) {
    if (vt_dd7) return;
    GuestFn dd1[23] = {dd_QueryInterface, dd_AddRef, dd_Release, dd_Compact, dd_CreateClipper, dd_CreatePalette, dd_CreateSurface1,
                       dd_DuplicateSurface, dd_EnumDisplayModes1, dd_EnumSurfaces, dd_FlipToGDISurface, dd_GetCaps, dd_GetDisplayMode,
                       dd_GetFourCCCodes, dd_GetGDISurface1, dd_GetMonitorFrequency, dd_GetScanLine, dd_GetVerticalBlankStatus,
                       dd_Initialize, dd_RestoreDisplayMode, dd_SetCooperativeLevel, dd_SetDisplayMode1, dd_WaitForVerticalBlank};
    GuestFn dd2[24], dd7[30];
    memcpy(dd2, dd1, sizeof dd1);
    dd2[21] = dd_SetDisplayMode7;
    dd2[23] = dd_GetAvailableVidMem;
    memcpy(dd7, dd2, sizeof dd2);
    dd7[6] = dd_CreateSurface7; dd7[8] = dd_EnumDisplayModes7; dd7[14] = dd_GetGDISurface7;
    dd7[24] = dd_GetSurfaceFromDC; dd7[25] = dd_RestoreAllSurfaces; dd7[26] = dd_TestCooperativeLevel;
    dd7[27] = dd_GetDeviceIdentifier; dd7[28] = dd_StartModeTest; dd7[29] = dd_EvaluateMode;
    vt_dd1 = make_vt(dd1, 23); vt_dd2 = make_vt(dd2, 24); vt_dd7 = make_vt(dd7, 30);
    GuestFn s[49] = {
        s_QueryInterface, s_AddRef, s_Release, s_AddAttachedSurface, s_AddOverlayDirtyRect, s_Blt, s_BltBatch, s_BltFast,
        s_DeleteAttachedSurface, s_EnumAttachedSurfaces, s_EnumOverlayZOrders, s_Flip, s_GetAttachedSurface,
        s_GetBltStatus, s_GetCaps, s_GetClipper, s_GetColorKey, s_GetDC, s_GetFlipStatus, s_GetOverlayPosition,
        s_GetPalette, s_GetPixelFormat, s_GetSurfaceDesc, s_Initialize, s_IsLost, s_Lock, s_ReleaseDC, s_Restore,
        s_SetClipper, s_SetColorKey, s_SetOverlayPosition, s_SetPalette, s_Unlock, s_UpdateOverlay,
        s_UpdateOverlayDisplay, s_UpdateOverlayZOrder, s_GetDDInterface, s_PageLock, s_PageUnlock, s_SetSurfaceDesc,
        s_SetPrivateData, s_GetPrivateData, s_FreePrivateData, s_GetUniquenessValue, s_ChangeUniquenessValue,
        s_SetPriority, s_GetPriority, s_SetLOD, s_GetLOD};
    vt_s7 = make_vt(s, 49);
    vt_s1 = make_vt(s, 39);   /* the DDSURFACEDESC interfaces: the same methods, fewer of them */
    GuestFn cl[9] = {c_QueryInterface, c_AddRef, c_Release, c_GetClipList, c_GetHWnd, c_Initialize, c_IsClipListChanged, c_SetClipList, c_SetHWnd};
    vt_clip = make_vt(cl, 9);
    GuestFn pal[7] = {p_QueryInterface, c_AddRef, c_Release, p_GetCaps, p_GetEntries, p_Initialize, p_SetEntries};
    vt_pal = make_vt(pal, 7);
}

/* Is this guest pointer one of our surfaces? (the video player draws into them) */
int ddraw_surface_info(u32 iface, u8 **bits, int *pitch, int *w, int *h, int *bpp) {
    Surf *s = Sof(iface);
    if (!s) return 0;
    *bits = (u8 *)G2H(s->bits); *pitch = s->pitch; *w = s->w; *h = s->h; *bpp = s->bpp;
    return 1;
}
void ddraw_surface_touched(u32 iface) { Surf *s = Sof(iface); if (s) touched(s, NULL); }

/* DirectDrawCreateEx(GUID *, void **out, REFIID, IUnknown *): the Steam wrapper's, replaced */
void OVERRIDE(0x5051a6) {
    u32 out = ARG(1), iid = ARG(2);
    build_vtables();
    if (g_ndd >= 16) { HLE_RET(DDERR_OUTOFMEMORY, 4); return; }
    DD *dd = calloc(1, sizeof *dd);
    dd->ref = 1;
    dd->g = gheap_alloc(16, 1);
    WR32(dd->g, vt_dd7); WR32(dd->g + 4, vt_dd1); WR32(dd->g + 8, vt_dd2); WR32(dd->g + 12, (u32)g_ndd);
    g_dd[g_ndd++] = dd;
    u32 iface = dd->g;
    if (iid) { u32 g = RD32(iid); if (g == G_DD) iface = dd->g + 4; else if (g == G_DD2) iface = dd->g + 8; }
    if (out) WR32(out, iface);
    rt_log("ddraw: DirectDrawCreateEx -> %08X", iface);
    HLE_RET(DD_OK, 4);
}
