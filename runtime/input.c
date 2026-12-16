/* Input and window-geometry virtualisation for the native display layer.
 *
 * The game was written for a real fullscreen mode switch: it expects screen
 * coordinates == pixels of its W x H display and its window at (0,0) filling
 * that display. The real window covers the 4K monitor and shows the frame in
 * a scaled viewport, so every API that exchanges coordinates or window
 * geometry with the game is translated here (only for the game's window, and
 * only once DirectDraw took it over). */
#include "display.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

void ddraw_idle(void);

/* a mouse-wheel message for the game window, once it is taken off the queue */
static void wheel(CPU *c, MSG *m) {
    if (m->message == WM_MOUSEWHEEL && disp_is_game_window(m->hwnd))
        ws_wheel(c, (short)HIWORD(m->wParam));
}

/* The mouse stays on the game's monitor while the game is in front, as under the
 * original's real fullscreen mode switch; it is let go when the game loses focus
 * (Alt+Tab, the Windows key), and a clip the game asks for itself comes first.
 * recomp.ini [input] LockCursor=0 or RECOMP_LOCKCURSOR=0 turns it off. */
static int g_guest_clip;     /* the game set a clip rectangle of its own: g_guest_rect */
static RECT g_guest_rect;
static int g_locked;         /* a clip of ours is on */
static int lock_wanted(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("RECOMP_LOCKCURSOR");
        char p[MAX_PATH];
        DWORD n = GetModuleFileNameA(NULL, p, MAX_PATH);
        while (n && p[n - 1] != '\\' && p[n - 1] != '/') n--;
        strcpy(p + n, "recomp.ini");
        on = e ? atoi(e) != 0 : GetPrivateProfileIntA("input", "LockCursor", 1, p) != 0;
    }
    return on;
}
void disp_cursor_lock(void) {
    if (!g_guest_clip && !lock_wanted()) return;
    HWND fg = GetForegroundWindow();
    int want = g_disp.active && g_disp.hwnd && fg == g_disp.hwnd && !IsIconic(g_disp.hwnd);
    if (want) {
        const RECT *r = g_guest_clip ? &g_guest_rect : &g_disp.mon;
        RECT cur;   /* Windows drops a clip on focus changes and desktop switches: set it again when it went */
        if (!g_locked || !GetClipCursor(&cur) || !EqualRect(&cur, r)) {
            ClipCursor(r);
            g_locked = 1;
        }
    } else if (g_locked) {
        ClipCursor(NULL);
        g_locked = 0;
    }
}

static BOOL peek(CPU *c, MSG *m, HWND h, UINT lo, UINT hi, UINT rm) {
    disp_cursor_lock();
    BOOL r = PeekMessageA(m, h, lo, hi, rm);
    if (r) disp_translate_msg(m);
    if (r && (rm & PM_REMOVE)) wheel(c, m);
    return r;
}

/* The wrapper's PeekMessageA hook (the game's main loop calls it directly):
 * idle time is when a partially updated primary surface gets presented. */
void OVERRIDE(0x59a3c0) {
    BOOL r = peek(c, (MSG *)(uintptr_t)ARG(0), (HWND)(uintptr_t)ARG(1), ARG(2), ARG(3), ARG(4));
    if (!r) ddraw_idle();
    HLE_RET(r, 5);
}

void HLE(user32, PeekMessageA) {
    BOOL r = peek(c, (MSG *)(uintptr_t)ARG(0), (HWND)(uintptr_t)ARG(1), ARG(2), ARG(3), ARG(4));
    if (!r) ddraw_idle();
    HLE_RET(r, 5);
}

void HLE(user32, GetMessageA) {
    MSG *m = (MSG *)(uintptr_t)ARG(0);
    ddraw_idle();
    disp_cursor_lock();
    BOOL r = GetMessageA(m, (HWND)(uintptr_t)ARG(1), ARG(2), ARG(3));
    if (r > 0) disp_translate_msg(m);
    if (r > 0) wheel(c, m);
    HLE_RET(r, 4);
}

/* The game polls the cursor for edge scrolling. Under a real mode switch the
 * cursor could not leave its screen; here it can (another monitor, or the
 * game in the background), and clamping it to the nearest edge would make the
 * map scroll forever. While it is away, the game sees where it left. */
static LONG g_last_vx = -1, g_last_vy = -1;
static void cursor_virt(LONG *x, LONG *y) {
    static int fake = -1; static LONG fx, fy;           /* RECOMP_FAKECURSOR=x,y (virtual): testing aid */
    if (fake < 0) { const char *f = getenv("RECOMP_FAKECURSOR"); fake = f && sscanf(f, "%ld,%ld", &fx, &fy) == 2; }
    if (fake && g_disp.active) { *x = fx; *y = fy; return; }
    POINT p = {*x, *y};
    if (g_disp.active && (!PtInRect(&g_disp.mon, p) || GetForegroundWindow() != g_disp.hwnd)) {
        if (g_last_vx < 0) { g_last_vx = g_disp.vw / 2; g_last_vy = g_disp.vh / 2; }
        *x = g_last_vx; *y = g_last_vy;
        return;
    }
    disp_real_to_virt(x, y);
    if (g_disp.active) { g_last_vx = *x; g_last_vy = *y; }
}

void HLE(user32, GetMessagePos) {
    DWORD p = GetMessagePos();
    if (g_disp.active) {
        LONG x = (short)LOWORD(p), y = (short)HIWORD(p);
        cursor_virt(&x, &y);
        p = MAKELONG((WORD)x, (WORD)y);
    }
    HLE_RET(p, 0);
}

void HLE(user32, GetCursorPos) {
    POINT *pt = (POINT *)(uintptr_t)ARG(0);
    BOOL r = GetCursorPos(pt);
    if (r) cursor_virt(&pt->x, &pt->y);
    HLE_RET(r, 1);
}

void HLE(user32, SetCursorPos) {
    LONG x = (LONG)ARG(0), y = (LONG)ARG(1);
    disp_virt_to_real(&x, &y);
    HLE_RET(SetCursorPos(x, y), 2);
}

void HLE(user32, ClipCursor) {
    const RECT *r = (const RECT *)(uintptr_t)ARG(0);
    BOOL ok;
    if (r && g_disp.active) {
        LONG l = r->left, t = r->top, rr = r->right - 1, b = r->bottom - 1;
        disp_virt_to_real(&l, &t);
        disp_virt_to_real(&rr, &b);
        RECT q = {l, t, rr + 1, b + 1};
        g_guest_rect = q; g_guest_clip = 1; g_locked = 0;
        ok = TRUE;
        disp_cursor_lock();   /* on while the game is in front */
    } else if (g_disp.active) {
        g_guest_clip = 0; g_locked = 0;
        ok = ClipCursor(NULL);
        disp_cursor_lock();   /* back to the monitor lock */
    } else ok = ClipCursor(r);
    HLE_RET(ok, 1);
}

void HLE(user32, WindowFromPoint) {
    LONG x = (LONG)ARG(0), y = (LONG)ARG(1);
    disp_virt_to_real(&x, &y);
    POINT p = {x, y};
    HLE_RET(rt_unwrap((u32)(uintptr_t)WindowFromPoint(p)), 2);
}

/* in the virtual space the game's client area starts at the screen origin */
void HLE(user32, ClientToScreen) {
    HWND h = (HWND)(uintptr_t)ARG(0);
    POINT *p = (POINT *)(uintptr_t)ARG(1);
    HLE_RET(disp_is_game_window(h) ? TRUE : ClientToScreen(h, p), 2);
}

void HLE(user32, ScreenToClient) {
    HWND h = (HWND)(uintptr_t)ARG(0);
    POINT *p = (POINT *)(uintptr_t)ARG(1);
    HLE_RET(disp_is_game_window(h) ? TRUE : ScreenToClient(h, p), 2);
}

void HLE(user32, MapWindowPoints) {
    HWND from = (HWND)(uintptr_t)ARG(0), to = (HWND)(uintptr_t)ARG(1);
    POINT *pts = (POINT *)(uintptr_t)ARG(2);
    UINT n = ARG(3);
    if ((disp_is_game_window(from) || !from) && (disp_is_game_window(to) || !to) && (from || to))
        HLE_RET(0, 4);                                   /* identity: zero offset */
    else
        HLE_RET(MapWindowPoints(from, to, pts, n), 4);
}

void HLE(user32, GetClientRect) {
    HWND h = (HWND)(uintptr_t)ARG(0);
    RECT *r = (RECT *)(uintptr_t)ARG(1);
    if (disp_is_game_window(h)) { SetRect(r, 0, 0, g_disp.vw, g_disp.vh); HLE_RET(TRUE, 2); }
    else HLE_RET(GetClientRect(h, r), 2);
}

void HLE(user32, GetWindowRect) {
    HWND h = (HWND)(uintptr_t)ARG(0);
    RECT *r = (RECT *)(uintptr_t)ARG(1);
    if (disp_is_game_window(h)) { SetRect(r, 0, 0, g_disp.vw, g_disp.vh); HLE_RET(TRUE, 2); }
    else HLE_RET(GetWindowRect(h, r), 2);
}

/* the game's window stays on the target monitor whatever size it asks for */
void HLE(user32, SetWindowPos) {
    HWND h = (HWND)(uintptr_t)ARG(0), after = (HWND)(uintptr_t)ARG(1);
    int x = (int)ARG(2), y = (int)ARG(3), cx = (int)ARG(4), cy = (int)ARG(5);
    UINT f = ARG(6);
    if (disp_is_game_window(h)) {
        x = g_disp.mon.left; y = g_disp.mon.top;
        cx = g_disp.mon.right - g_disp.mon.left; cy = g_disp.mon.bottom - g_disp.mon.top;
    }
    HLE_RET(SetWindowPos(h, after, x, y, cx, cy, f), 7);
}

void HLE(user32, MoveWindow) {
    HWND h = (HWND)(uintptr_t)ARG(0);
    int x = (int)ARG(1), y = (int)ARG(2), cx = (int)ARG(3), cy = (int)ARG(4);
    if (disp_is_game_window(h)) {
        x = g_disp.mon.left; y = g_disp.mon.top;
        cx = g_disp.mon.right - g_disp.mon.left; cy = g_disp.mon.bottom - g_disp.mon.top;
    }
    HLE_RET(MoveWindow(h, x, y, cx, cy, ARG(5)), 6);
}

void HLE(user32, GetSystemMetrics) {
    int i = (int)ARG(0);
    int r;
    if (g_disp.active && (i == SM_CXSCREEN || i == SM_CXFULLSCREEN)) r = g_disp.vw;
    else if (g_disp.active && (i == SM_CYSCREEN || i == SM_CYFULLSCREEN)) r = g_disp.vh;
    else r = GetSystemMetrics(i);
    HLE_RET(r, 1);
}

/* The game's own cursors (resources 0x97..0x9D) are 32x32 Windows cursors:
 * scale them by the UI scale, nearest-neighbour so they stay crisp, to match
 * the enlarged UI. System cursors (hinst 0) are already sized by Windows. */
static HBITMAP scale_bmp(HBITMAP src, int s) {
    BITMAP b;
    if (!src || !GetObjectA(src, sizeof b, &b)) return NULL;
    HDC sdc = CreateCompatibleDC(NULL), ddc = CreateCompatibleDC(NULL);
    HBITMAP dst;
    if (b.bmBitsPixel == 1) dst = CreateBitmap(b.bmWidth * s, b.bmHeight * s, 1, 1, NULL);
    else {
        BITMAPINFO bi = {{sizeof(BITMAPINFOHEADER), b.bmWidth * s, -b.bmHeight * s, 1, 32, BI_RGB}};
        void *bits;
        dst = CreateDIBSection(NULL, &bi, DIB_RGB_COLORS, &bits, NULL, 0);
    }
    HGDIOBJ o1 = SelectObject(sdc, src), o2 = SelectObject(ddc, dst);
    SetStretchBltMode(ddc, COLORONCOLOR);
    StretchBlt(ddc, 0, 0, b.bmWidth * s, b.bmHeight * s, sdc, 0, 0, b.bmWidth, b.bmHeight, SRCCOPY);
    SelectObject(sdc, o1); SelectObject(ddc, o2);
    DeleteDC(sdc); DeleteDC(ddc);
    return dst;
}

static HCURSOR scale_cursor(HCURSOR c, int s) {
    ICONINFO ii;
    if (!c || s <= 1 || !GetIconInfo(c, &ii)) return c;
    ICONINFO n = ii;
    n.xHotspot = ii.xHotspot * s; n.yHotspot = ii.yHotspot * s;
    n.hbmMask = scale_bmp(ii.hbmMask, s);
    n.hbmColor = ii.hbmColor ? scale_bmp(ii.hbmColor, s) : NULL;
    HCURSOR r = n.hbmMask ? (HCURSOR)CreateIconIndirect(&n) : NULL;
    if (ii.hbmMask) DeleteObject(ii.hbmMask);
    if (ii.hbmColor) DeleteObject(ii.hbmColor);
    if (n.hbmMask) DeleteObject(n.hbmMask);
    if (n.hbmColor) DeleteObject(n.hbmColor);
    return r ? r : c;
}

/* The game's own cursors are kept at their resource size (32x32) and shown
 * enlarged by how big the UI appears on the monitor: the UI scale times the
 * presenter's scale (2 for 1920x1080 on a 4K monitor), rounded. The game may
 * hold any of a cursor's handles; SetCursor picks the one for the current
 * scale, so a resolution change in the options takes effect at once. */
typedef struct { u32 hi, id; HCURSOR native; HCURSOR v[5]; } CurRec;
static CurRec g_cur[32];
static int g_ncur;

static int cursor_scale(void) {
    int mh = g_disp.mon.bottom - g_disp.mon.top, rh = g_disp.rend_h > 0 ? g_disp.rend_h : mh;
    int s = (int)((double)g_disp.ui_scale * mh / rh + 0.5);
    return s < 1 ? 1 : s > 4 ? 4 : s;
}

static HCURSOR cursor_for(HCURSOR h) {
    for (int k = 0; k < g_ncur; k++) {
        CurRec *r = &g_cur[k];
        int hit = r->native == h;
        for (int j = 0; j < 5 && !hit; j++) hit = r->v[j] == h;
        if (!hit) continue;
        int s = cursor_scale();
        if (s <= 1) return r->native;
        if (!r->v[s]) r->v[s] = scale_cursor(r->native, s);
        return r->v[s];
    }
    return h;
}

void HLE(user32, LoadCursorA) {
    u32 hi = ARG(0), id = ARG(1);
    HINSTANCE h = hi == GUEST_HINST ? (HINSTANCE)(uintptr_t)rt_host_hinst() : (HINSTANCE)(uintptr_t)hi;
    for (int k = 0; k < g_ncur; k++)               /* loaded before: same handles */
        if (g_cur[k].hi == hi && g_cur[k].id == id) { HLE_RET((u32)(uintptr_t)cursor_for(g_cur[k].native), 2); return; }
    HCURSOR cur = NULL;
    if (h)                              /* the resource's own size (32x32), not the DPI-stretched one */
        cur = (HCURSOR)LoadImageA(h, (LPCSTR)(uintptr_t)id, IMAGE_CURSOR, 0, 0, LR_DEFAULTCOLOR);
    if (!cur || g_ncur >= 32) { HLE_RET((u32)(uintptr_t)(cur ? cur : LoadCursorA(h, (LPCSTR)(uintptr_t)id)), 2); return; }
    memset(&g_cur[g_ncur], 0, sizeof g_cur[0]);
    g_cur[g_ncur].hi = hi; g_cur[g_ncur].id = id;
    g_cur[g_ncur++].native = cur;
    HCURSOR r = cursor_for(cur);
    rt_log("cursor %X: scale %d", id, cursor_scale());
    HLE_RET((u32)(uintptr_t)r, 2);
}

void HLE(user32, SetCursor) {
    HLE_RET((u32)(uintptr_t)SetCursor(cursor_for((HCURSOR)(uintptr_t)ARG(0))), 1);
}
