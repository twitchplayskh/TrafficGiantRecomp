/* The display model shared by every platform (see display.h): the virtual display mode the
 * game set, the UI scale and split layouts, the extra zoom, and mapping between the game's
 * coordinates and the real window's pixels. The presenters (present.c on Windows, the SDL one
 * in port/) only draw what this describes. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "display.h"

Display g_disp;

/* UI scale and the native game mode, from the monitor size and the layout. */
void disp_layout(void) {
    int mw = g_disp.mon.right - g_disp.mon.left, mh = g_disp.mon.bottom - g_disp.mon.top;
    /* render size: the chosen resolution (if it fits the monitor), else the monitor's */
    if (g_disp.res_w > 0 && g_disp.res_h > 0 && g_disp.res_w <= mw && g_disp.res_h <= mh) { mw = g_disp.res_w; mh = g_disp.res_h; }
    /* never smaller than the game's UI needs: the 1280-wide strip and 768 rows of map. On a
     * smaller screen or window the game draws at this size and the presenter scales it down;
     * a narrower mode left the strip hanging off the surfaces' right edge. */
    if (mw < 1280) mw = 1280;
    if (mh < 768) mh = 768;
    g_disp.rend_w = mw; g_disp.rend_h = mh;
    /* UI scale: integer, so the UI art stays crisp. 1080 rows -> 1x, 2160 -> 2x */
    const char *us = getenv("RECOMP_UISCALE"), *ub = getenv("RECOMP_UIBAR");
    int s = us ? atoi(us) : mh / 1080;
    if (s < 1) s = 1;
    if (s > 4) s = 4;
    g_disp.ui_bar = ub ? atoi(ub) : 160;           /* height of the game's bottom UI strip */
    g_disp.ui_w = 1280;                            /* its width */
    g_disp.ui_cut = 660;                           /* left edge of the minimap panel */
    /* The game mode is the monitor plus ui_bar rows in both layouts, so the
     * game places the strip ("height - 160") in rows of its own that the map
     * never draws, and switching layouts never moves anything in the game. */
    g_disp.game_w = mw;
    g_disp.game_h = mh + g_disp.ui_bar;
    if (g_disp.wide)       /* both strip pieces side by side must fit */
        while (s > 1 && g_disp.ui_w * s > mw) s--;
    else                   /* the whole strip, and enough map above it */
        while (s > 1 && (mw / s < g_disp.ui_w || mh - g_disp.ui_bar * s < 768)) s--;
    g_disp.ui_scale = s;
}

void disp_game_mode(int *w, int *h) { *w = g_disp.game_w; *h = g_disp.game_h; }

/* rows of the map shown on screen, in game pixels (before the extra zoom) */
int disp_map_vis(void) {
    int mh = g_disp.game_h - g_disp.ui_bar;
    return g_disp.wide ? mh : mh - g_disp.ui_bar * g_disp.ui_scale;
}

void disp_set_mode(int w, int h, int bpp) {
    int mw = g_disp.mon.right - g_disp.mon.left, mh = g_disp.mon.bottom - g_disp.mon.top;
    if (w <= 0 || h <= 0) { w = mw; h = mh; }
    g_disp.vw = w; g_disp.vh = h; g_disp.vbpp = bpp;
    g_disp.split = w == g_disp.game_w && h == g_disp.game_h;
    g_disp.split_y = g_disp.split ? h - g_disp.ui_bar : h;
    g_disp.out_w = w;
    g_disp.out_h = g_disp.split_y;            /* the monitor's height */
    w = g_disp.out_w; h = g_disp.out_h;
    /* largest aspect-correct fit, centred */
    int vw, vh;
    if ((long long)mw * h <= (long long)mh * w) { vw = mw; vh = (int)((long long)mw * h / w); }
    else { vh = mh; vw = (int)((long long)mh * w / h); }
    g_disp.vp.left = g_disp.mon.left + (mw - vw) / 2;
    g_disp.vp.top = g_disp.mon.top + (mh - vh) / 2;
    g_disp.vp.right = g_disp.vp.left + vw;
    g_disp.vp.bottom = g_disp.vp.top + vh;
}

int disp_is_game_window(HWND h) { return g_disp.active && h && h == g_disp.hwnd; }

void disp_real_to_virt(LONG *x, LONG *y) {
    if (!g_disp.active) return;
    LONG vw = g_disp.vp.right - g_disp.vp.left, vh = g_disp.vp.bottom - g_disp.vp.top;
    LONG gx = (LONG)(((long long)(*x - g_disp.vp.left) * g_disp.out_w) / vw);
    LONG gy = (LONG)(((long long)(*y - g_disp.vp.top) * g_disp.out_h) / vh);
    if (*x < g_disp.vp.left) gx = 0;
    if (*y < g_disp.vp.top) gy = 0;
    if (g_disp.split && g_disp.wide) {             /* the two strip pieces in the bottom corners */
        LONG sc = g_disp.ui_scale, ty = g_disp.out_h - g_disp.ui_bar * sc;
        LONG rx = g_disp.out_w - (g_disp.ui_w - g_disp.ui_cut) * sc;
        if (gy >= ty && gx >= 0 && gx < g_disp.ui_cut * sc) {
            gx /= sc; gy = g_disp.split_y + (gy - ty) / sc;
        } else if (gy >= ty && gx >= rx) {
            gx = g_disp.ui_cut + (gx - rx) / sc; gy = g_disp.split_y + (gy - ty) / sc;
        } else if (gy >= g_disp.split_y) gy = g_disp.split_y - 1;   /* map */
    } else if (g_disp.split) {                     /* the strip under the map's top rows */
        LONG sc = g_disp.ui_scale, ty = g_disp.out_h - g_disp.ui_bar * sc;
        if (gy >= ty) { gx /= sc; gy = g_disp.split_y + (gy - ty) / sc; }
    }
    if (g_disp.split && g_disp.mag > 1 && gy < g_disp.split_y) {   /* map, enlarged by the extra zoom */
        gx = (LONG)(gx / g_disp.mag); gy = (LONG)(gy / g_disp.mag);
    }
    if (gx >= g_disp.vw) gx = g_disp.vw - 1;
    if (gy >= g_disp.vh) gy = g_disp.vh - 1;
    *x = gx; *y = gy;
}

void disp_virt_to_real(LONG *x, LONG *y) {
    if (!g_disp.active) return;
    LONG vw = g_disp.vp.right - g_disp.vp.left, vh = g_disp.vp.bottom - g_disp.vp.top;
    long long ox = *x, oy = *y, s = 1;               /* output pixel (2x for sub-pixel centring) */
    if (g_disp.split && g_disp.wide && oy >= g_disp.split_y) {
        s = g_disp.ui_scale;
        long long bx = ox < g_disp.ui_w ? ox : g_disp.ui_w - 1;
        ox = bx < g_disp.ui_cut ? bx * s : g_disp.out_w - (g_disp.ui_w - bx) * s;
        oy = g_disp.out_h - g_disp.ui_bar * s + (oy - g_disp.split_y) * s;
    } else if (g_disp.split && oy >= g_disp.split_y) {
        s = g_disp.ui_scale;
        ox = ox * s; oy = g_disp.out_h - g_disp.ui_bar * s + (oy - g_disp.split_y) * s;
        if (ox >= g_disp.out_w) ox = g_disp.out_w - 1;
    } else if (g_disp.split) {                       /* map */
        if (g_disp.mag > 1) { ox = (long long)(ox * g_disp.mag); oy = (long long)(oy * g_disp.mag); }
        if (oy >= disp_map_vis()) oy = disp_map_vis() - 1;   /* rows hidden under the strip */
        if (ox >= g_disp.out_w) ox = g_disp.out_w - 1;
    }
    /* centre of the pixel, so a round trip maps back to the same pixel */
    *x = g_disp.vp.left + (LONG)((ox * 2 + s) * vw / (2LL * g_disp.out_w));
    *y = g_disp.vp.top + (LONG)((oy * 2 + s) * vh / (2LL * g_disp.out_h));
}

/* V-Sync (recomp.ini [display] VSync, default on; RECOMP_VSYNC overrides):
 * on, each frame waits for the monitor's refresh; off, it is shown at once,
 * tearing allowed where the driver supports it (flip model, Windows 10+). */
static int g_vsync = -1;
static void vsync_ini(char *p) {
    DWORD n = GetModuleFileNameA(NULL, p, MAX_PATH);
    while (n && p[n - 1] != '\\' && p[n - 1] != '/') n--;
    strcpy(p + n, "recomp.ini");
}
int present_vsync(void) {
    if (g_vsync < 0) {
        char p[MAX_PATH]; vsync_ini(p);
        const char *e = getenv("RECOMP_VSYNC");
        g_vsync = e ? atoi(e) != 0 : GetPrivateProfileIntA("display", "VSync", 1, p) != 0;
        rt_log("present: V-Sync %s", g_vsync ? "on" : "off");
    }
    return g_vsync;
}
void present_set_vsync(int on) {
    char p[MAX_PATH]; vsync_ini(p);
    g_vsync = on != 0;
    WritePrivateProfileStringA("display", "VSync", g_vsync ? "1" : "0", p);
    rt_log("present: V-Sync %s", g_vsync ? "on" : "off");
}
