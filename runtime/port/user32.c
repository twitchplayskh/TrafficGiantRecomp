/* USER32 (and the little GDI32 the game asks for) for the portable runtime.
 *
 * The game is an MFC program with one fullscreen window. Windows, classes, the message
 * queue, hooks, timers and painting are emulated here in C; the real window is the SDL one
 * the presenter owns (present_sdl.c), and its mouse and keyboard events become the game's
 * window messages. Coordinates the game sees are always the virtual display's (display.c),
 * as on Windows, where input.c translates them. */
#include "port.h"
#include <ctype.h>
#include <stdarg.h>

#define RET(v, n) do { HLE_RET((v), (n)); return; } while (0)

/* ---------------------------------------------------------------- constants */
enum {
    WM_CREATE = 1, WM_DESTROY = 2, WM_MOVE = 3, WM_SIZE = 5, WM_ACTIVATE = 6, WM_SETFOCUS = 7, WM_KILLFOCUS = 8,
    WM_ENABLE = 0xA, WM_SETTEXT = 0xC, WM_GETTEXT = 0xD, WM_GETTEXTLENGTH = 0xE, WM_PAINT = 0xF, WM_CLOSE = 0x10,
    WM_QUIT = 0x12, WM_ERASEBKGND = 0x14, WM_SHOWWINDOW = 0x18, WM_ACTIVATEAPP = 0x1C, WM_SETCURSOR = 0x20,
    WM_MOUSEACTIVATE = 0x21, WM_GETMINMAXINFO = 0x24, WM_WINDOWPOSCHANGING = 0x46, WM_WINDOWPOSCHANGED = 0x47,
    WM_NCCREATE = 0x81, WM_NCDESTROY = 0x82, WM_NCCALCSIZE = 0x83, WM_NCHITTEST = 0x84, WM_NCACTIVATE = 0x86,
    WM_KEYDOWN = 0x100, WM_KEYUP = 0x101, WM_CHAR = 0x102, WM_SYSKEYDOWN = 0x104, WM_SYSKEYUP = 0x105,
    WM_SYSCHAR = 0x106, WM_TIMER = 0x113, WM_SYSCOMMAND = 0x112, WM_MOUSEMOVE = 0x200, WM_LBUTTONDOWN = 0x201,
    WM_LBUTTONUP = 0x202, WM_LBUTTONDBLCLK = 0x203, WM_RBUTTONDOWN = 0x204, WM_RBUTTONUP = 0x205,
    WM_RBUTTONDBLCLK = 0x206, WM_MBUTTONDOWN = 0x207, WM_MBUTTONUP = 0x208, WM_MBUTTONDBLCLK = 0x209,
    WM_MOUSEWHEEL = 0x20A,
};
#define WS_CHILD 0x40000000u
#define WS_VISIBLE 0x10000000u
#define WS_DISABLED 0x08000000u
#define CS_DBLCLKS 8u
#define HTCLIENT 1

/* ---------------------------------------------------------------- classes, windows */
typedef struct { char name[64]; u32 atom, style, proc, clsextra, wndextra, inst, icon, cursor, brush, menu; } Cls;
static Cls g_cls[64];
static int g_ncls;

typedef struct Win {
    u32 h;
    int cls;
    u32 proc, style, ex, parent, owner, id, menu, inst, userdata;
    RECT rc;                    /* window rect, screen coordinates (virtual for the game window) */
    char text[256];
    u32 extra[64];
    struct { u32 atom, val; } props[16];
    int alive, visible, invalid, shown_once;
} Win;
#define MAXWIN 256
static Win g_win[MAXWIN];
#define HWND_BASE 0x00010000u          /* window handles: HWND_BASE + 4 * slot (slot 0: the desktop) */
static u32 g_main;                      /* the first top-level window: the game's frame */
static u32 g_focus, g_capture, g_active;

static Win *W(u32 h) {
    u32 k = (h - HWND_BASE) / 4;
    if (h < HWND_BASE || (h & 3) || k >= MAXWIN || !g_win[k].alive) return NULL;
    return &g_win[k];
}

static u32 atom_of_name(const char *n) {   /* class atoms 0xC100+ */
    for (int k = 0; k < g_ncls; k++) if (!_stricmp(g_cls[k].name, n)) return g_cls[k].atom;
    return 0;
}
static int cls_find(u32 inst_or_any, u32 name) {
    (void)inst_or_any;
    for (int k = 0; k < g_ncls; k++) {
        if (!(name >> 16)) { if (g_cls[k].atom == name) return k; }
        else if (GSTR(name) && !_stricmp(g_cls[k].name, GSTR(name))) return k;
    }
    return -1;
}

/* ---------------------------------------------------------------- calling the game */
static u32 call_proc(u32 proc, u32 h, u32 m, u32 wp, u32 lp) {
    if (!proc) return 0;
    u32 a[4] = {h, m, wp, lp};
    return rt_guest_call(rt_cpu(), proc, a, 4);
}
static u32 send(u32 h, u32 m, u32 wp, u32 lp) {
    Win *w = W(h);
    return w ? call_proc(w->proc, h, m, wp, lp) : 0;
}

/* ---------------------------------------------------------------- hooks */
typedef struct { u32 h, type, proc; } Hook;
static Hook g_hooks[16];
static u32 g_nexthook = 0x00F00000u;
static u32 call_cbt(u32 code, u32 wp, u32 lp) {
    for (int k = 15; k >= 0; k--)
        if (g_hooks[k].h && g_hooks[k].type == 5 /* WH_CBT */) {
            u32 a[3] = {code, wp, lp};
            return rt_guest_call(rt_cpu(), g_hooks[k].proc, a, 3);
        }
    return 0;
}

/* ---------------------------------------------------------------- the message queue */
typedef struct { u32 h, m, wp, lp, time; s32 x, y; } QMsg;
static QMsg g_q[2048];
static int g_qhead, g_qn;
static SDL_Mutex *g_qlock;
static int g_quit, g_quit_code;
static s32 g_mx, g_my;                   /* last cursor position (virtual) */
static u8 g_keys[256];                    /* GetKeyState: 0x80 down, 1 toggled */

static void post(u32 h, u32 m, u32 wp, u32 lp) {
    if (!g_qlock) g_qlock = SDL_CreateMutex();
    SDL_LockMutex(g_qlock);
    if (g_qn < 2048) {
        QMsg *q = &g_q[(g_qhead + g_qn++) % 2048];
        q->h = h; q->m = m; q->wp = wp; q->lp = lp; q->time = (u32)SDL_GetTicks(); q->x = g_mx; q->y = g_my;
    }
    SDL_UnlockMutex(g_qlock);
}
static int in_filter(const QMsg *q, u32 h, u32 lo, u32 hi) {
    if (h && h != 0xFFFFFFFFu && q->h != h) return 0;
    if (h == 0xFFFFFFFFu && q->h) return 0;
    if (!lo && !hi) return 1;
    return q->m >= lo && q->m <= hi;
}
static int take(QMsg *out, u32 h, u32 lo, u32 hi, int remove) {
    if (!g_qlock) g_qlock = SDL_CreateMutex();
    SDL_LockMutex(g_qlock);
    for (int k = 0; k < g_qn; k++) {
        QMsg *q = &g_q[(g_qhead + k) % 2048];
        if (!in_filter(q, h, lo, hi)) continue;
        *out = *q;
        if (remove) {
            for (int j = k; j > 0; j--) g_q[(g_qhead + j) % 2048] = g_q[(g_qhead + j - 1) % 2048];
            g_qhead = (g_qhead + 1) % 2048; g_qn--;
        }
        SDL_UnlockMutex(g_qlock);
        return 1;
    }
    SDL_UnlockMutex(g_qlock);
    return 0;
}

/* ---- timers */
typedef struct { u32 h, id, ms, proc; u64 due; int on; } Timer;
static Timer g_timers[64];
static int next_timer(QMsg *out, u32 h, u32 lo, u32 hi, int remove) {
    u64 now = SDL_GetTicks();
    for (int k = 0; k < 64; k++) {
        Timer *t = &g_timers[k];
        if (!t->on || now < t->due) continue;
        QMsg q = {t->h, WM_TIMER, t->id, t->proc, (u32)now, g_mx, g_my};
        if (!in_filter(&q, h, lo, hi)) continue;
        if (remove) t->due = now + (t->ms ? t->ms : 1);
        *out = q;
        return 1;
    }
    return 0;
}
static u64 timer_wait_ms(void) {
    u64 now = SDL_GetTicks(), best = 50;
    for (int k = 0; k < 64; k++) if (g_timers[k].on) { u64 d = g_timers[k].due > now ? g_timers[k].due - now : 0; if (d < best) best = d; }
    return best;
}
static int next_paint(QMsg *out, u32 h, u32 lo, u32 hi) {
    for (int k = 1; k < MAXWIN; k++) {
        Win *w = &g_win[k];
        if (!w->alive || !w->invalid || !w->visible) continue;
        QMsg q = {w->h, WM_PAINT, 0, 0, (u32)SDL_GetTicks(), g_mx, g_my};
        if (!in_filter(&q, h, lo, hi)) continue;
        *out = q;
        return 1;
    }
    return 0;
}

/* ---- input from SDL */
void port_pump(void);                     /* present_sdl.c: SDL events -> port_input_* below */
static u32 game_hwnd(void) { return g_disp.hwnd ? (u32)(uintptr_t)g_disp.hwnd : g_main; }
static u32 mk_state(void) {
    return (g_keys[1] & 0x80 ? 1u : 0) | (g_keys[2] & 0x80 ? 2u : 0) | (g_keys[0x10] & 0x80 ? 4u : 0) |
           (g_keys[0x11] & 0x80 ? 8u : 0) | (g_keys[4] & 0x80 ? 0x10u : 0);
}
static void set_key(int vk, int down) {
    if (down && !(g_keys[vk] & 0x80)) g_keys[vk] ^= 1;
    g_keys[vk] = (u8)((g_keys[vk] & 1) | (down ? 0x80 : 0));
}
void port_input_mouse_move(s32 x, s32 y) {
    g_mx = x; g_my = y;
    u32 h = game_hwnd();
    if (h) post(h, WM_MOUSEMOVE, mk_state(), (u32)(u16)x | (u32)(u16)y << 16);
}
void port_input_mouse_button(int button, int down, int clicks) {   /* button: 1 left, 2 right, 3 middle */
    static const int vk[4] = {0, 1, 2, 4};
    static const u32 base[4] = {0, WM_LBUTTONDOWN, WM_RBUTTONDOWN, WM_MBUTTONDOWN};
    if (button < 1 || button > 3) return;
    set_key(vk[button], down);
    u32 h = game_hwnd();
    if (!h) return;
    Win *w = W(h);
    u32 m = base[button] + (down ? 0 : 1);
    if (down && clicks == 2 && w && w->cls >= 0 && (g_cls[w->cls].style & CS_DBLCLKS)) m = base[button] + 2;
    post(h, m, mk_state(), (u32)(u16)g_mx | (u32)(u16)g_my << 16);
}
void port_input_wheel(int delta) {
    u32 h = game_hwnd();
    if (!h) return;
    post(h, WM_MOUSEWHEEL, mk_state() | (u32)(u16)(s16)delta << 16, (u32)(u16)g_mx | (u32)(u16)g_my << 16);
    ws_wheel(rt_cpu(), delta);   /* the extra zoom level (widescreen.c), as input.c does on Windows */
}
void port_input_key(int vk, int scancode, int down, int repeat, int ch, int alt) {
    if (vk <= 0 || vk > 255) return;
    set_key(vk, down);
    if (vk == 0xA0 || vk == 0xA1) set_key(0x10, down);
    if (vk == 0xA2 || vk == 0xA3) set_key(0x11, down);
    if (vk == 0xA4 || vk == 0xA5) set_key(0x12, down);
    u32 h = g_focus && W(g_focus) ? g_focus : game_hwnd();
    if (!h) return;
    u32 lp = 1u | (u32)(scancode & 0xFF) << 16 | (alt ? 1u << 29 : 0) | (repeat ? 1u << 30 : 0) | (down ? 0 : 0xC0000000u);
    int gvk = vk >= 0xA0 && vk <= 0xA5 ? (vk <= 0xA1 ? 0x10 : vk <= 0xA3 ? 0x11 : 0x12) : vk;
    post(h, alt ? (down ? WM_SYSKEYDOWN : WM_SYSKEYUP) : (down ? WM_KEYDOWN : WM_KEYUP), (u32)gvk, lp);
    if (down && ch) post(h, alt ? WM_SYSCHAR : WM_CHAR, (u32)ch, lp);
}
void port_input_focus(int on) {
    u32 h = game_hwnd();
    if (!h) return;
    post(h, WM_ACTIVATEAPP, on ? 1 : 0, 0);
    post(h, WM_ACTIVATE, on ? 1 : 0, 0);
    if (!on) memset(g_keys, 0, sizeof g_keys);
}
void port_input_quit(void) { u32 h = g_main; if (h) post(h, WM_CLOSE, 0, 0); else g_quit = 1; }
void port_input_cursor_pos(s32 *x, s32 *y) { *x = g_mx; *y = g_my; }

/* one message for Get/PeekMessage: posted, then input, then paint, then timers */
static int next_msg(QMsg *q, u32 h, u32 lo, u32 hi, int remove) {
    port_pump();
    if (take(q, h, lo, hi, remove)) return 1;
    if (g_quit) { memset(q, 0, sizeof *q); q->m = WM_QUIT; q->wp = (u32)g_quit_code; if (remove) g_quit = 0; return 1; }
    if (next_paint(q, h, lo, hi)) return 1;
    return next_timer(q, h, lo, hi, remove);
}
static void write_msg(u32 p, const QMsg *q) {
    WR32(p, q->h); WR32(p + 4, q->m); WR32(p + 8, q->wp); WR32(p + 12, q->lp); WR32(p + 16, q->time);
    WR32(p + 20, (u32)q->x); WR32(p + 24, (u32)q->y);
}
static void before_mouse(const QMsg *q) {   /* Windows asks the window for its cursor first */
    if (q->m >= WM_MOUSEMOVE && q->m <= WM_MBUTTONDBLCLK && q->h)
        send(q->h, WM_SETCURSOR, q->h, HTCLIENT | q->m << 16);
}
static u32 g_msgtime;
static s32 g_msgx, g_msgy;
static BOOL peek(u32 out, u32 h, u32 lo, u32 hi, u32 rm) {
    QMsg q;
    if (!next_msg(&q, h, lo, hi, rm & 1)) return 0;
    if (rm & 1) before_mouse(&q);
    g_msgtime = q.time; g_msgx = q.x; g_msgy = q.y;
    write_msg(out, &q);
    return 1;
}

void ddraw_idle(void);
void OVERRIDE(0x59a3c0) {   /* the Steam wrapper's PeekMessageA hook, the game's main loop */
    BOOL r = peek(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4));
    if (!r) ddraw_idle();
    HLE_RET(r, 5);
}
void HLE(user32, PeekMessageA) {
    BOOL r = peek(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4));
    if (!r) ddraw_idle();
    HLE_RET(r, 5);
}
void HLE(user32, GetMessageA) {
    u32 out = ARG(0), h = ARG(1), lo = ARG(2), hi = ARG(3);
    QMsg q;
    for (;;) {
        if (next_msg(&q, h, lo, hi, 1)) break;
        ddraw_idle();
        SDL_WaitEventTimeout(NULL, (Sint32)timer_wait_ms());
    }
    before_mouse(&q);
    g_msgtime = q.time; g_msgx = q.x; g_msgy = q.y;
    write_msg(out, &q);
    HLE_RET(q.m != WM_QUIT, 4);
}
PAPI(PostMessageA) { post(ARG(0), ARG(1), ARG(2), ARG(3)); RET(1, 4); }
PAPI(PostQuitMessage) { g_quit = 1; g_quit_code = (int)ARG(0); RET(0, 1); }
PAPI(SendMessageA) { u32 r = send(ARG(0), ARG(1), ARG(2), ARG(3)); RET(r, 4); }
PAPI(DispatchMessageA) {
    u32 p = ARG(0), h = RD32(p), m = RD32(p + 4), wp = RD32(p + 8), lp = RD32(p + 12), r = 0;
    if (m == WM_TIMER && lp) { u32 a[4] = {h, m, wp, (u32)SDL_GetTicks()}; r = rt_guest_call(rt_cpu(), lp, a, 4); }
    else r = send(h, m, wp, lp);
    if (m == WM_PAINT) { Win *w = W(h); if (w) w->invalid = 0; }   /* a window that did not paint is valid now */
    RET(r, 1);
}
PAPI(TranslateMessage) { RET(0, 1); }   /* WM_CHAR comes with the key itself */
PAPI(GetMessageTime) { RET(g_msgtime, 0); }
void HLE(user32, GetMessagePos) { HLE_RET((u32)(u16)g_msgx | (u32)(u16)g_msgy << 16, 0); }
PAPI(SetTimer) {
    u32 h = ARG(0), id = ARG(1), ms = ARG(2), proc = ARG(3);
    int free_ = -1;
    for (int k = 0; k < 64; k++) {
        if (g_timers[k].on && g_timers[k].h == h && g_timers[k].id == id && h) { free_ = k; break; }
        if (!g_timers[k].on && free_ < 0) free_ = k;
    }
    if (free_ < 0) RET(0, 4);
    if (!h && !id) id = 0x7000 + (u32)free_;
    Timer *t = &g_timers[free_];
    t->h = h; t->id = id; t->ms = ms; t->proc = proc; t->due = SDL_GetTicks() + ms; t->on = 1;
    RET(id, 4);
}
PAPI(KillTimer) {
    for (int k = 0; k < 64; k++) if (g_timers[k].on && g_timers[k].h == ARG(0) && g_timers[k].id == ARG(1)) { g_timers[k].on = 0; RET(1, 2); }
    RET(0, 2);
}
PAPI(RegisterWindowMessageA) {
    static char names[64][64]; static int n;
    const char *s = GSTR(ARG(0));
    if (!s) RET(0, 1);
    for (int k = 0; k < n; k++) if (!strcmp(names[k], s)) RET(0xC000u + (u32)k, 1);
    if (n < 64) { snprintf(names[n], 64, "%s", s); RET(0xC000u + (u32)n++, 1); }
    RET(0, 1);
}
PAPI(SetWindowsHookExA) {
    for (int k = 0; k < 16; k++)
        if (!g_hooks[k].h) { g_hooks[k].h = g_nexthook++; g_hooks[k].type = ARG(0); g_hooks[k].proc = ARG(1); RET(g_hooks[k].h, 4); }
    RET(0, 4);
}
PAPI(UnhookWindowsHookEx) { for (int k = 0; k < 16; k++) if (g_hooks[k].h == ARG(0)) g_hooks[k].h = 0; RET(1, 1); }
PAPI(CallNextHookEx) { RET(0, 4); }
PAPI(CallWindowProcA) { u32 r = call_proc(ARG(0), ARG(1), ARG(2), ARG(3), ARG(4)); RET(r, 5); }

/* ---------------------------------------------------------------- classes */
void HLE(user32, RegisterClassA) {
    u32 p = ARG(0);
    const char *n = GSTR(RD32(p + 36));
    if (!n || g_ncls >= 64) HLE_RET(0, 1);
    else {
        int k = cls_find(0, RD32(p + 36));
        if (k >= 0) { SETERR(1410); HLE_RET(0, 1); return; }   /* ERROR_CLASS_ALREADY_EXISTS */
        Cls *cl = &g_cls[g_ncls];
        memset(cl, 0, sizeof *cl);
        snprintf(cl->name, sizeof cl->name, "%s", n);
        cl->atom = 0xC100u + (u32)g_ncls;
        cl->style = RD32(p); cl->proc = RD32(p + 4); cl->clsextra = RD32(p + 8); cl->wndextra = RD32(p + 12);
        cl->inst = RD32(p + 16); cl->icon = RD32(p + 20); cl->cursor = RD32(p + 24); cl->brush = RD32(p + 28);
        cl->menu = RD32(p + 32);
        g_ncls++;
        HLE_RET(cl->atom, 1);
    }
}
static void builtin_classes(void) {   /* the system classes MFC may ask about */
    static int done;
    if (done) return;
    done = 1;
    static const char *names[] = {"#32770", "Button", "Edit", "Static", "ListBox", "ComboBox", "ScrollBar", "MDIClient"};
    u32 def = 0;
    int k = rt_import_index("DefWindowProcA");
    extern u32 rt_marker_for(int);
    if (k >= 0) def = rt_marker_for(k);
    for (unsigned j = 0; j < sizeof names / sizeof names[0]; j++) {
        Cls *cl = &g_cls[g_ncls];
        snprintf(cl->name, sizeof cl->name, "%s", names[j]);
        cl->atom = 0xC100u + (u32)g_ncls++;
        cl->proc = def;
    }
}
void HLE(user32, GetClassInfoA) {
    builtin_classes();
    int k = cls_find(ARG(0), ARG(1));
    u32 p = ARG(2);
    if (k < 0) { HLE_RET(0, 3); return; }
    Cls *cl = &g_cls[k];
    WR32(p, cl->style); WR32(p + 4, cl->proc); WR32(p + 8, cl->clsextra); WR32(p + 12, cl->wndextra);
    WR32(p + 16, cl->inst); WR32(p + 20, cl->icon); WR32(p + 24, cl->cursor); WR32(p + 28, cl->brush);
    WR32(p + 32, cl->menu); WR32(p + 36, ARG(1));
    HLE_RET(1, 3);
}
PAPI(UnregisterClassA) { RET(1, 2); }
PAPI(GetClassNameA) {
    Win *w = W(ARG(0));
    if (!w || w->cls < 0 || !ARG(2)) RET(0, 3);
    snprintf((char *)G2H(ARG(1)), ARG(2), "%s", g_cls[w->cls].name);
    RET((u32)strlen((char *)G2H(ARG(1))), 3);
}
void HLE(user32, GetClassLongA) {
    Win *w = W(ARG(0));
    Cls *cl = w && w->cls >= 0 ? &g_cls[w->cls] : NULL;
    u32 r = 0;
    if (cl) switch ((s32)ARG(1)) {
        case -12: r = cl->cursor; break;
        case -14: r = cl->icon; break;
        case -10: r = cl->brush; break;
        case -24: r = cl->proc; break;
        case -26: r = cl->style; break;
        case -18: r = cl->wndextra; break;
        case -16: r = cl->inst; break;
        case -32: r = cl->atom; break;
        case -8: r = cl->menu; break;
    }
    HLE_RET(r, 2);
}

/* ---------------------------------------------------------------- windows */
static void child_rect_to_screen(Win *w, RECT *r);
static int is_game(u32 h) { return disp_is_game_window((HWND)(uintptr_t)h); }
static void win_size_msgs(Win *w) {
    s32 cw = w->rc.right - w->rc.left, ch = w->rc.bottom - w->rc.top;
    send(w->h, WM_SIZE, 0, (u32)(u16)cw | (u32)(u16)ch << 16);
    send(w->h, WM_MOVE, 0, (u32)(u16)w->rc.left | (u32)(u16)w->rc.top << 16);
}
PAPI(CreateWindowExA) {
    u32 ex = ARG(0), clsname = ARG(1), name = ARG(2), style = ARG(3);
    s32 x = (s32)ARG(4), y = (s32)ARG(5), cw = (s32)ARG(6), ch = (s32)ARG(7);
    u32 parent = ARG(8), menu = ARG(9), inst = ARG(10), param = ARG(11);
    builtin_classes();
    int k = cls_find(inst, clsname);
    if (k < 0) { rt_log("CreateWindowExA: unknown class %s", clsname >> 16 ? GSTR(clsname) : "#atom"); SETERR(1407); RET(0, 12); }
    int slot = -1;
    for (int j = 1; j < MAXWIN; j++) if (!g_win[j].alive) { slot = j; break; }
    if (slot < 0) RET(0, 12);
    Win *w = &g_win[slot];
    memset(w, 0, sizeof *w);
    w->alive = 1; w->h = HWND_BASE + 4u * (u32)slot; w->cls = k; w->proc = g_cls[k].proc;
    w->style = style; w->ex = ex; w->inst = inst;
    if (style & WS_CHILD) { w->parent = parent; w->id = menu; } else { w->owner = parent; w->menu = menu; }
    if (x == (s32)0x80000000) { x = 0; y = 0; }
    if (cw == (s32)0x80000000) { cw = 640; ch = 480; }
    SetRect(&w->rc, x, y, x + cw, y + ch);
    if (name && GSTR(name)) snprintf(w->text, sizeof w->text, "%s", GSTR(name));
    if (!g_main && !(style & WS_CHILD)) g_main = w->h;
    /* CREATESTRUCTA and CBT_CREATEWNDA on the guest stack's spare room: a static block */
    static u32 cs;
    if (!cs) cs = gstatic(64);
    WR32(cs, param); WR32(cs + 4, inst); WR32(cs + 8, menu); WR32(cs + 12, parent); WR32(cs + 16, (u32)ch);
    WR32(cs + 20, (u32)cw); WR32(cs + 24, (u32)y); WR32(cs + 28, (u32)x); WR32(cs + 32, style); WR32(cs + 36, name);
    WR32(cs + 40, clsname); WR32(cs + 44, ex);
    WR32(cs + 48, cs); WR32(cs + 52, 0);
    u32 csl = cs;
    /* re-entrant creation (WM_CREATE making children) needs its own copy */
    u32 mine = gheap_alloc(56, 0);
    memcpy(G2H(mine), G2H(cs), 56);
    WR32(mine + 48, mine);
    csl = mine;
    if (call_cbt(3 /* HCBT_CREATEWND */, w->h, mine + 48)) { w->alive = 0; gheap_free(mine); RET(0, 12); }
    if (!send(w->h, WM_NCCREATE, 0, csl)) { rt_log("CreateWindowExA: WM_NCCREATE refused"); w->alive = 0; gheap_free(mine); RET(0, 12); }
    if ((s32)send(w->h, WM_CREATE, 0, csl) == -1) { w->alive = 0; gheap_free(mine); RET(0, 12); }
    gheap_free(mine);
    if (!W(w->h)) RET(0, 12);
    win_size_msgs(w);
    if (style & WS_VISIBLE) { w->visible = 1; w->invalid = 1; send(w->h, WM_SHOWWINDOW, 1, 0); }
    rt_log("window %X: class %s \"%s\" style %08X %dx%d", w->h, g_cls[k].name, w->text, style, cw, ch);
    RET(w->h, 12);
}
static void destroy(u32 h) {
    Win *w = W(h);
    if (!w) return;
    send(h, WM_DESTROY, 0, 0);
    for (int k = 1; k < MAXWIN; k++) if (g_win[k].alive && (g_win[k].parent == h || g_win[k].owner == h)) destroy(g_win[k].h);
    send(h, WM_NCDESTROY, 0, 0);
    for (int k = 0; k < 64; k++) if (g_timers[k].on && g_timers[k].h == h) g_timers[k].on = 0;
    if (g_focus == h) g_focus = 0;
    if (g_capture == h) g_capture = 0;
    w = W(h);
    if (w) w->alive = 0;
    if (h == g_main) { g_main = 0; rt_log("main window destroyed"); }
}
PAPI(DestroyWindow) { destroy(ARG(0)); RET(1, 1); }
PAPI(IsWindow) { RET(W(ARG(0)) != NULL, 1); }
PAPI(IsWindowVisible) { Win *w = W(ARG(0)); RET(w && w->visible, 1); }
PAPI(IsWindowEnabled) { Win *w = W(ARG(0)); RET(w && !(w->style & WS_DISABLED), 1); }
PAPI(EnableWindow) {
    Win *w = W(ARG(0));
    if (!w) RET(0, 2);
    int was = !!(w->style & WS_DISABLED);
    if (ARG(1)) w->style &= ~WS_DISABLED; else w->style |= WS_DISABLED;
    RET(was, 2);
}
PAPI(IsIconic) { RET(0, 1); }
PAPI(IsChild) { Win *w = W(ARG(1)); while (w && w->parent) { if (w->parent == ARG(0)) RET(1, 2); w = W(w->parent); } RET(0, 2); }
PAPI(GetParent) { Win *w = W(ARG(0)); RET(w ? (w->style & WS_CHILD ? w->parent : w->owner) : 0, 1); }
PAPI(GetDesktopWindow) { RET(HWND_BASE, 0); }
PAPI(GetWindow) {
    Win *w = W(ARG(0));
    u32 cmd = ARG(1);
    if (!w) RET(0, 2);
    if (cmd == 4) RET(w->owner, 2);                                    /* GW_OWNER */
    if (cmd == 5) { for (int k = 1; k < MAXWIN; k++) if (g_win[k].alive && g_win[k].parent == w->h) RET(g_win[k].h, 2); RET(0, 2); }
    if (cmd == 2) {                                                     /* GW_HWNDNEXT: next sibling */
        for (int k = (int)((w->h - HWND_BASE) / 4) + 1; k < MAXWIN; k++)
            if (g_win[k].alive && g_win[k].parent == w->parent) RET(g_win[k].h, 2);
        RET(0, 2);
    }
    if (cmd == 0) { for (int k = 1; k < MAXWIN; k++) if (g_win[k].alive && g_win[k].parent == w->parent) RET(g_win[k].h, 2); }
    RET(0, 2);
}
PAPI(GetTopWindow) {
    u32 h = ARG(0);
    for (int k = 1; k < MAXWIN; k++) if (g_win[k].alive && g_win[k].parent == (h == HWND_BASE ? 0 : h) && (h || !(g_win[k].style & WS_CHILD))) RET(g_win[k].h, 1);
    RET(0, 1);
}
PAPI(GetLastActivePopup) { RET(ARG(0), 1); }
PAPI(GetDlgItem) { for (int k = 1; k < MAXWIN; k++) if (g_win[k].alive && g_win[k].parent == ARG(0) && g_win[k].id == ARG(1)) RET(g_win[k].h, 2); RET(0, 2); }
PAPI(GetDlgCtrlID) { Win *w = W(ARG(0)); RET(w ? w->id : 0, 1); }
PAPI(GetNextDlgTabItem) { RET(0, 3); }
PAPI(SetWindowTextA) { Win *w = W(ARG(0)); if (w) snprintf(w->text, sizeof w->text, "%s", GSTR(ARG(1)) ? GSTR(ARG(1)) : ""); RET(w != NULL, 2); }
PAPI(GetWindowTextA) {
    Win *w = W(ARG(0));
    if (!w || !ARG(2)) RET(0, 3);
    snprintf((char *)G2H(ARG(1)), ARG(2), "%s", w->text);
    RET((u32)strlen((char *)G2H(ARG(1))), 3);
}
PAPI(GetWindowTextLengthA) { Win *w = W(ARG(0)); RET(w ? (u32)strlen(w->text) : 0, 1); }

void HLE(user32, GetWindowLongA) {
    Win *w = W(ARG(0));
    s32 i = (s32)ARG(1);
    u32 r = 0;
    if (w) switch (i) {
        case -4: r = w->proc; break;
        case -6: r = w->inst; break;
        case -8: r = w->style & WS_CHILD ? w->parent : w->owner; break;
        case -12: r = w->id; break;
        case -16: r = w->style; break;
        case -20: r = w->ex; break;
        case -21: r = w->userdata; break;
        default: if (i >= 0 && i / 4 < 64) r = w->extra[i / 4];
    }
    HLE_RET(r, 2);
}
void HLE(user32, SetWindowLongA) {
    Win *w = W(ARG(0));
    s32 i = (s32)ARG(1);
    u32 v = ARG(2), old = 0;
    if (w) switch (i) {
        case -4: old = w->proc; w->proc = v; break;
        case -6: old = w->inst; w->inst = v; break;
        case -8: old = w->owner; w->owner = v; break;
        case -12: old = w->id; w->id = v; break;
        case -16: old = w->style; w->style = v; break;
        case -20: old = w->ex; w->ex = v; break;
        case -21: old = w->userdata; w->userdata = v; break;
        default: if (i >= 0 && i / 4 < 64) { old = w->extra[i / 4]; w->extra[i / 4] = v; }
    }
    HLE_RET(old, 3);
}
static u32 prop_atom(u32 a) {
    if (!(a >> 16)) return a;
    extern u32 k32_atom(const char *s, int add);
    return k32_atom(GSTR(a), 1);
}
PAPI(SetPropA) {
    Win *w = W(ARG(0));
    if (!w) RET(0, 3);
    u32 a = prop_atom(ARG(1));
    for (int k = 0; k < 16; k++) if (w->props[k].atom == a || !w->props[k].atom) { w->props[k].atom = a; w->props[k].val = ARG(2); RET(1, 3); }
    RET(0, 3);
}
PAPI(GetPropA) {
    Win *w = W(ARG(0));
    if (!w) RET(0, 2);
    u32 a = prop_atom(ARG(1));
    for (int k = 0; k < 16; k++) if (w->props[k].atom == a) RET(w->props[k].val, 2);
    RET(0, 2);
}
PAPI(RemovePropA) {
    Win *w = W(ARG(0));
    if (!w) RET(0, 2);
    u32 a = prop_atom(ARG(1));
    for (int k = 0; k < 16; k++) if (w->props[k].atom == a) { u32 v = w->props[k].val; w->props[k].atom = 0; RET(v, 2); }
    RET(0, 2);
}

static void show(Win *w, int on) {
    if (!w) return;
    int was = w->visible;
    w->visible = on;
    if (on == was && w->shown_once) return;
    send(w->h, WM_SHOWWINDOW, (u32)on, 0);
    if (on) {
        w->invalid = 1;
        if (!w->shown_once && !(w->style & WS_CHILD)) {
            w->shown_once = 1;
            g_active = w->h;
            send(w->h, WM_ACTIVATEAPP, 1, 0);
            send(w->h, WM_NCACTIVATE, 1, 0);
            send(w->h, WM_ACTIVATE, 1, 0);
            if (!g_focus) { g_focus = w->h; send(w->h, WM_SETFOCUS, 0, 0); }
            win_size_msgs(w);
        }
    }
}
PAPI(ShowWindow) { Win *w = W(ARG(0)); int was = w && w->visible; show(w, ARG(1) != 0); RET(was, 2); }
PAPI(UpdateWindow) { Win *w = W(ARG(0)); if (w && w->invalid && w->visible) { send(w->h, WM_PAINT, 0, 0); w->invalid = 0; } RET(1, 1); }
PAPI(InvalidateRect) { Win *w = W(ARG(0)); if (w) w->invalid = 1; RET(1, 3); }
PAPI(ValidateRect) { Win *w = W(ARG(0)); if (w) w->invalid = 0; RET(1, 2); }
PAPI(BringWindowToTop) { RET(1, 1); }
PAPI(ShowOwnedPopups) { RET(1, 2); }
PAPI(SetFocus) {
    u32 old = g_focus, h = ARG(0);
    if (h != old) {
        if (W(old)) send(old, WM_KILLFOCUS, h, 0);
        g_focus = h;
        if (W(h)) send(h, WM_SETFOCUS, old, 0);
    }
    RET(old, 1);
}
PAPI(GetFocus) { RET(g_focus, 0); }
PAPI(GetActiveWindow) { RET(g_active ? g_active : g_main, 0); }
PAPI(SetActiveWindow) { u32 o = g_active; g_active = ARG(0); RET(o, 1); }
PAPI(GetForegroundWindow) { RET(g_active ? g_active : g_main, 0); }
PAPI(SetForegroundWindow) { g_active = ARG(0); RET(1, 1); }
PAPI(GetCapture) { RET(g_capture, 0); }
PAPI(SetCapture) { u32 o = g_capture; g_capture = ARG(0); RET(o, 1); }
PAPI(ReleaseCapture) { g_capture = 0; RET(1, 0); }

/* geometry: the game's window is the virtual screen; others keep what they were given */
static void child_rect_to_screen(Win *w, RECT *r) { (void)w; (void)r; }
void HLE(user32, GetClientRect) {
    Win *w = W(ARG(0));
    u32 r = ARG(1);
    if (!w) { HLE_RET(0, 2); return; }
    s32 cw = w->rc.right - w->rc.left, ch = w->rc.bottom - w->rc.top;
    if (is_game(w->h)) { cw = g_disp.vw; ch = g_disp.vh; }
    WR32(r, 0); WR32(r + 4, 0); WR32(r + 8, (u32)cw); WR32(r + 12, (u32)ch);
    HLE_RET(1, 2);
}
void HLE(user32, GetWindowRect) {
    Win *w = W(ARG(0));
    u32 r = ARG(1);
    if (!w && ARG(0) != HWND_BASE) { HLE_RET(0, 2); return; }
    RECT q;
    if (!w || is_game(w->h)) SetRect(&q, 0, 0, g_disp.active ? g_disp.vw : g_disp.mon.right, g_disp.active ? g_disp.vh : g_disp.mon.bottom);
    else q = w->rc;
    WR32(r, (u32)q.left); WR32(r + 4, (u32)q.top); WR32(r + 8, (u32)q.right); WR32(r + 12, (u32)q.bottom);
    HLE_RET(1, 2);
}
static void move_win(Win *w, s32 x, s32 y, s32 cw, s32 ch, int nomove, int nosize) {
    if (!w) return;
    if (is_game(w->h)) { x = 0; y = 0; cw = g_disp.vw; ch = g_disp.vh; nomove = nosize = 0; }
    RECT o = w->rc;
    if (!nomove) OffsetRect(&w->rc, x - w->rc.left, y - w->rc.top);
    if (!nosize) { w->rc.right = w->rc.left + cw; w->rc.bottom = w->rc.top + ch; }
    if (!EqualRect(&o, &w->rc)) win_size_msgs(w);
}
/* The game window follows the virtual screen, as on Windows, where the presenter sizes it to the
 * monitor on each mode change: WM_SIZE lets the frame lay its views out again (the map view's
 * size comes from there; at the creation size the minimap's view was negative). */
void port_game_window_fit(void) {
    Win *w = W((u32)(uintptr_t)g_disp.hwnd);
    if (w) move_win(w, 0, 0, g_disp.vw, g_disp.vh, 0, 0);
}
void HLE(user32, SetWindowPos) {
    Win *w = W(ARG(0));
    u32 f = ARG(6);
    move_win(w, (s32)ARG(2), (s32)ARG(3), (s32)ARG(4), (s32)ARG(5), f & 2, f & 1);
    if (w && (f & 0x40)) show(w, 1);      /* SWP_SHOWWINDOW */
    if (w && (f & 0x80)) show(w, 0);      /* SWP_HIDEWINDOW */
    HLE_RET(w != NULL, 7);
}
void HLE(user32, MoveWindow) {
    Win *w = W(ARG(0));
    move_win(w, (s32)ARG(1), (s32)ARG(2), (s32)ARG(3), (s32)ARG(4), 0, 0);
    HLE_RET(w != NULL, 6);
}
PAPI(BeginDeferWindowPos) { RET(0xDEF00001u, 1); }
PAPI(DeferWindowPos) {
    Win *w = W(ARG(1));
    u32 f = ARG(7);
    move_win(w, (s32)ARG(3), (s32)ARG(4), (s32)ARG(5), (s32)ARG(6), f & 2, f & 1);
    RET(ARG(0), 8);
}
PAPI(EndDeferWindowPos) { RET(1, 1); }
PAPI(AdjustWindowRectEx) { RET(1, 4); }
PAPI(GetWindowPlacement) {
    u32 p = ARG(1);
    Win *w = W(ARG(0));
    memset(G2H(p + 4), 0, 40);
    WR32(p, 44); WR32(p + 8, 1);
    if (w) { WR32(p + 28, (u32)w->rc.left); WR32(p + 32, (u32)w->rc.top); WR32(p + 36, (u32)w->rc.right); WR32(p + 40, (u32)w->rc.bottom); }
    RET(w != NULL, 2);
}
PAPI(SetWindowPlacement) { RET(1, 2); }
void HLE(user32, ClientToScreen) {
    Win *w = W(ARG(0));
    if (w && !is_game(w->h) && (w->style & WS_CHILD)) { WR32(ARG(1), RD32(ARG(1)) + (u32)w->rc.left); WR32(ARG(1) + 4, RD32(ARG(1) + 4) + (u32)w->rc.top); }
    HLE_RET(w != NULL, 2);
}
void HLE(user32, ScreenToClient) {
    Win *w = W(ARG(0));
    if (w && !is_game(w->h) && (w->style & WS_CHILD)) { WR32(ARG(1), RD32(ARG(1)) - (u32)w->rc.left); WR32(ARG(1) + 4, RD32(ARG(1) + 4) - (u32)w->rc.top); }
    HLE_RET(w != NULL, 2);
}
void HLE(user32, MapWindowPoints) { HLE_RET(0, 4); }   /* one screen, windows at its origin */
void HLE(user32, WindowFromPoint) { HLE_RET(game_hwnd(), 2); }
void HLE(user32, GetSystemMetrics) {
    s32 i = (s32)ARG(0), r = 0;
    s32 sw = g_disp.active ? g_disp.vw : g_disp.mon.right - g_disp.mon.left;
    s32 sh = g_disp.active ? g_disp.vh : g_disp.mon.bottom - g_disp.mon.top;
    switch (i) {
    case 0: case 16: case 78: r = sw; break;
    case 1: case 17: case 79: r = sh; break;
    case 11: case 12: case 13: case 14: r = 32; break;   /* icon, cursor */
    case 49: case 50: r = 16; break;                      /* small icon */
    case 2: case 3: case 20: case 21: r = 16; break;      /* scroll bars */
    case 5: case 6: r = 1; break;                         /* border */
    case 7: case 8: r = 3; break;                         /* dialog frame */
    case 32: case 33: r = 4; break;                       /* frame */
    case 4: r = 19; break;                                /* caption */
    case 15: r = 19; break;                               /* menu */
    case 36: case 37: r = 4; break;                       /* double-click area */
    case 43: r = 3; break;                                /* mouse buttons */
    case 19: r = 1; break;                                /* mouse present */
    case 80: r = 1; break;                                /* monitors */
    }
    HLE_RET((u32)r, 1);
}
PAPI(SystemParametersInfoA) {
    u32 a = ARG(0), pv = ARG(2);
    if (a == 0x30 && pv) {   /* SPI_GETWORKAREA */
        WR32(pv, 0); WR32(pv + 4, 0);
        WR32(pv + 8, (u32)(g_disp.active ? g_disp.vw : g_disp.mon.right)); WR32(pv + 12, (u32)(g_disp.active ? g_disp.vh : g_disp.mon.bottom));
        RET(1, 4);
    }
    if (pv && (a == 0x26 || a == 0x68)) WR32(pv, 0);
    RET(1, 4);
}

/* ---------------------------------------------------------------- DefWindowProc */
PAPI(DefWindowProcA) {
    u32 h = ARG(0), m = ARG(1), wp = ARG(2), lp = ARG(3), r = 0;
    Win *w = W(h);
    switch (m) {
    case WM_NCCREATE:
        if (w && lp && RD32(lp + 36) && GSTR(RD32(lp + 36))) snprintf(w->text, sizeof w->text, "%s", GSTR(RD32(lp + 36)));
        r = 1; break;
    case WM_NCHITTEST: r = HTCLIENT; break;
    case WM_SETCURSOR:
        if ((lp & 0xFFFF) == HTCLIENT && w && w->cls >= 0 && g_cls[w->cls].cursor) {
            u32 a[1] = {g_cls[w->cls].cursor};
            int k = rt_import_index("SetCursor");
            extern u32 rt_marker_for(int);
            if (k >= 0) rt_guest_call(rt_cpu(), rt_marker_for(k), a, 1);
            r = 1;
        }
        break;
    case WM_CLOSE: destroy(h); break;
    case WM_SETTEXT: if (w) snprintf(w->text, sizeof w->text, "%s", GSTR(lp) ? GSTR(lp) : ""); r = 1; break;
    case WM_GETTEXT:
        if (w && wp) { snprintf((char *)G2H(lp), wp, "%s", w->text); r = (u32)strlen((char *)G2H(lp)); }
        break;
    case WM_GETTEXTLENGTH: r = w ? (u32)strlen(w->text) : 0; break;
    case WM_ERASEBKGND: r = 1; break;
    case WM_PAINT: if (w) w->invalid = 0; break;
    case WM_NCACTIVATE: r = 1; break;
    case WM_MOUSEACTIVATE: r = 1; break;
    case WM_SYSCOMMAND: if ((wp & 0xFFF0) == 0xF060) post(h, WM_CLOSE, 0, 0); break;
    case WM_ACTIVATE: if ((wp & 0xFFFF) && w && !(w->style & WS_CHILD)) g_focus = h; break;
    case 0x11: case 0x13: r = 1; break;   /* WM_QUERYENDSESSION, WM_QUERYOPEN */
    }
    RET(r, 4);
}

/* ---------------------------------------------------------------- painting, DCs, GDI */
#define FAKE_DC 0xDC000001u
#define ONCE_LOG(what) do { static int once_; if (!once_) { once_ = 1; rt_log("%s", what); } } while (0)
static u32 g_gdi_next = 0x00A00000u;
PAPI(GetDC) { RET(FAKE_DC, 1); }
PAPI(GetWindowDC) { RET(FAKE_DC, 1); }
PAPI(ReleaseDC) { RET(1, 2); }
PAPI(BeginPaint) {
    Win *w = W(ARG(0));
    u32 ps = ARG(1);
    memset(G2H(ps), 0, 64);
    WR32(ps, FAKE_DC); WR32(ps + 4, 1);
    if (w) { WR32(ps + 16, (u32)(w->rc.right - w->rc.left)); WR32(ps + 20, (u32)(w->rc.bottom - w->rc.top)); w->invalid = 0; }
    RET(FAKE_DC, 2);
}
PAPI(EndPaint) { RET(1, 2); }
PAPI(GetDeviceCaps) {
    s32 i = (s32)ARG(1), r = 0;
    switch (i) {
    case 8: r = g_disp.active ? g_disp.vw : g_disp.mon.right; break;   /* HORZRES */
    case 10: r = g_disp.active ? g_disp.vh : g_disp.mon.bottom; break; /* VERTRES */
    case 12: r = g_disp.vbpp ? g_disp.vbpp : 32; break;                 /* BITSPIXEL */
    case 14: r = 1; break;                                              /* PLANES */
    case 88: case 90: r = 96; break;                                    /* LOGPIXELSX/Y */
    case 24: r = -1; break;                                             /* NUMCOLORS */
    case 38: r = 0x7E99; break;                                         /* RASTERCAPS */
    case 2: r = 3; break;                                               /* TECHNOLOGY? DT_RASDISPLAY=1 */
    case 4: r = 320; break; case 6: r = 240; break;                     /* HORZSIZE/VERTSIZE mm */
    case 116: r = 60; break;                                            /* VREFRESH */
    }
    if (i == 2) r = 1;
    RET((u32)r, 2);
}
PAPI(GetStockObject) { RET(0x00B00000u + ARG(0), 1); }
PAPI(CreateCompatibleDC) { RET(FAKE_DC + 0x10 + (g_gdi_next++ & 0xFFF), 1); }
PAPI(SelectObject) { RET(0x00B00000u, 2); }
PAPI(DeleteDC) { RET(1, 1); }
/* bitmaps loaded from .bmp files as DIB sections: pixels in guest memory, as stored in the file */
typedef struct { u32 bits; int w, h, bpp, stride; } GBmp;
#define BMP_BASE 0x00BB0000u
static GBmp g_bmp[4096];
static GBmp *bmp_of(u32 h) { u32 k = h - BMP_BASE; return k < 4096 && g_bmp[k].bits ? &g_bmp[k] : NULL; }
static u32 load_bmp_file(const char *g) {
    char host[2048];
    path_to_host(g, host, sizeof host);
    FILE *f = fopen(host, "rb");
    if (!f) { if (getenv("RECOMP_FILELOG")) rt_log("LoadImage: cannot open %s", g); return 0; }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    u8 *d = malloc(n > 0 ? (size_t)n : 1);
    long got = (long)fread(d, 1, (size_t)n, f);
    fclose(f);
    u32 r = 0;
    if (got >= 54 && d[0] == 'B' && d[1] == 'M') {
        u32 off = *(u32 *)(d + 10), hs = *(u32 *)(d + 14);
        s32 w = *(s32 *)(d + 18), h = *(s32 *)(d + 22);
        int bpp = *(u16 *)(d + 28);
        u32 comp = *(u32 *)(d + 30);
        int stride = ((w * bpp + 31) / 32) * 4, ah = h < 0 ? -h : h;
        if (hs >= 40 && w > 0 && ah > 0 && (comp == 0 || comp == 3) && off + (u64)stride * ah <= (u64)got) {
            int k = -1;
            for (int j = 0; j < 4096; j++) if (!g_bmp[j].bits) { k = j; break; }
            if (k >= 0) {
                GBmp *b = &g_bmp[k];
                b->bits = gheap_alloc((u32)(stride * ah), 0);
                memcpy(G2H(b->bits), d + off, (size_t)stride * ah);
                b->w = w; b->h = h; b->bpp = bpp; b->stride = stride;
                r = BMP_BASE + (u32)k;
            }
        } else rt_log("LoadImage: unsupported bitmap %s (%dx%d, %d bit, compression %u)", g, w, h, bpp, comp);
    }
    free(d);
    return r;
}
PAPI(DeleteObject) {
    GBmp *b = bmp_of(ARG(0));
    if (b) { gheap_free(b->bits); b->bits = 0; }
    RET(1, 1);
}
PAPI(CreateSolidBrush) { RET(g_gdi_next++, 1); }
PAPI(CreatePen) { RET(g_gdi_next++, 3); }
PAPI(CreateFontIndirectA) { RET(g_gdi_next++, 1); }
PAPI(CreateBitmap) { RET(g_gdi_next++, 5); }
PAPI(CreateRectRgn) { RET(g_gdi_next++, 4); }
PAPI(SaveDC) { RET(1, 1); }
PAPI(RestoreDC) { RET(1, 2); }
PAPI(GetObjectA) {
    GBmp *b = bmp_of(ARG(0));
    u32 n = ARG(1), p = ARG(2);
    if (b) {
        if (!p) RET(24, 3);
        if (n < 24) RET(0, 3);
        memset(G2H(p), 0, n);
        WR32(p + 4, (u32)b->w); WR32(p + 8, (u32)(b->h < 0 ? -b->h : b->h)); WR32(p + 12, (u32)b->stride);
        WR16(p + 16, 1); WR16(p + 18, (u16)b->bpp); WR32(p + 20, b->bits);
        RET(24, 3);
    }
    if (p && n) memset(G2H(p), 0, n);
    RET(0, 3);
}
PAPI(GetTextMetricsA) {
    u32 p = ARG(1);
    memset(G2H(p), 0, 56);
    WR32(p, 16); WR32(p + 4, 13); WR32(p + 8, 3); WR32(p + 20, 7); WR32(p + 24, 14); WR32(p + 28, 400);
    RET(1, 2);
}
PAPI(GetSysColor) { static const u32 col[] = {0xC0C0C0, 0x808000, 0x800000, 0x808080, 0xC0C0C0, 0xFFFFFF, 0, 0, 0}; RET(ARG(0) < 9 ? col[ARG(0)] : 0xC0C0C0, 1); }
PAPI(GetSysColorBrush) { RET(0x00B10000u + ARG(0), 1); }
PAPI(DrawTextA) { RET(16, 5); }
PAPI(TabbedTextOutA) { RET(0, 8); }
PAPI(GrayStringA) { RET(1, 9); }
PAPI(TextOutA) { RET(1, 5); }
PAPI(ExtTextOutA) { RET(1, 8); }

/* ---------------------------------------------------------------- rectangles */
static RECT rd_rect(u32 p) { RECT r = {(LONG)RD32(p), (LONG)RD32(p + 4), (LONG)RD32(p + 8), (LONG)RD32(p + 12)}; return r; }
static void wr_rect(u32 p, RECT r) { WR32(p, (u32)r.left); WR32(p + 4, (u32)r.top); WR32(p + 8, (u32)r.right); WR32(p + 12, (u32)r.bottom); }
PAPI(SetRect) { RECT r = {(LONG)ARG(1), (LONG)ARG(2), (LONG)ARG(3), (LONG)ARG(4)}; wr_rect(ARG(0), r); RET(1, 5); }
PAPI(SetRectEmpty) { RECT r = {0, 0, 0, 0}; wr_rect(ARG(0), r); RET(1, 1); }
PAPI(CopyRect) { wr_rect(ARG(0), rd_rect(ARG(1))); RET(1, 2); }
PAPI(OffsetRect) { RECT r = rd_rect(ARG(0)); OffsetRect(&r, (LONG)ARG(1), (LONG)ARG(2)); wr_rect(ARG(0), r); RET(1, 3); }
PAPI(EqualRect) { RECT a = rd_rect(ARG(0)), b = rd_rect(ARG(1)); RET(EqualRect(&a, &b), 2); }
PAPI(PtInRect) { RECT r = rd_rect(ARG(0)); s32 x = (s32)ARG(1), y = (s32)ARG(2); RET(x >= r.left && x < r.right && y >= r.top && y < r.bottom, 3); }
PAPI(IntersectRect) {
    RECT a = rd_rect(ARG(1)), b = rd_rect(ARG(2)), r;
    r.left = a.left > b.left ? a.left : b.left; r.top = a.top > b.top ? a.top : b.top;
    r.right = a.right < b.right ? a.right : b.right; r.bottom = a.bottom < b.bottom ? a.bottom : b.bottom;
    int ok = r.left < r.right && r.top < r.bottom;
    if (!ok) SetRect(&r, 0, 0, 0, 0);
    wr_rect(ARG(0), r);
    RET(ok, 3);
}

/* ---------------------------------------------------------------- resources: strings, cursors */
PAPI(LoadStringA) {
    u32 id = ARG(1), out = ARG(2), n = ARG(3);
    u32 e = res_find(id / 16 + 1, 6);
    if (!e || !n) { if (n) WR8(out, 0); RET(0, 4); }
    u32 p = res_data(e, NULL);
    for (u32 k = 0; k < (id & 15); k++) p += 2 + 2 * RD16(p);
    u32 len = RD16(p), k = 0;
    for (; k < len && k + 1 < n; k++) { u16 ch = RD16(p + 2 + 2 * k); WR8(out + k, ch < 256 ? (u8)ch : '?'); }
    WR8(out + k, 0);
    RET(k, 4);
}

/* Cursors: the game's own (32x32 resources, shown enlarged with the UI as on Windows) and
 * the system ones. A cursor handle is 0x00C50000 + index. */
typedef struct { u32 hi, id; SDL_Surface *img; int hx, hy; SDL_Cursor *v[5]; SDL_SystemCursor sys; int is_sys; } CurRec;
static CurRec g_cur[48];
static int g_ncur;
static u32 g_cur_set;
static int g_show_count;
static int cursor_scale(void) {
    int mh = g_disp.mon.bottom - g_disp.mon.top, rh = g_disp.rend_h > 0 ? g_disp.rend_h : mh;
    int s = (int)((double)(g_disp.ui_scale ? g_disp.ui_scale : 1) * mh / (rh ? rh : 1) + 0.5);
    return s < 1 ? 1 : s > 4 ? 4 : s;
}
/* a Windows cursor resource (BITMAPINFOHEADER + colours + XOR + AND, height doubled) */
static SDL_Surface *cursor_image(u32 data, u32 size, int *hx, int *hy) {
    if (size < 4 + 40) return NULL;
    *hx = RD16(data); *hy = RD16(data + 2);
    u32 bi = data + 4;
    s32 w = (s32)RD32(bi + 4), h = (s32)RD32(bi + 8) / 2;
    u32 bpp = RD16(bi + 14), ncol = RD32(bi + 32);
    if (w <= 0 || h <= 0 || w > 256 || h > 256) return NULL;
    if (!ncol && bpp <= 8) ncol = 1u << bpp;
    u32 pal = bi + RD32(bi), xorp = pal + 4 * ncol;
    u32 xstride = ((w * bpp + 31) / 32) * 4, astride = ((w + 31) / 32) * 4, andp = xorp + xstride * h;
    SDL_Surface *s = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_ARGB8888);
    if (!s) return NULL;
    for (s32 y = 0; y < h; y++) {
        u32 sy = (u32)(h - 1 - y);
        u32 *row = (u32 *)((u8 *)s->pixels + y * s->pitch);
        for (s32 x = 0; x < w; x++) {
            int a = (RD8(andp + sy * astride + x / 8) >> (7 - x % 8)) & 1;
            u32 rgb;
            if (bpp == 32) rgb = RD32(xorp + sy * xstride + 4 * x) & 0xFFFFFF;
            else if (bpp == 24) rgb = RD8(xorp + sy * xstride + 3 * x) | RD8(xorp + sy * xstride + 3 * x + 1) << 8 | (u32)RD8(xorp + sy * xstride + 3 * x + 2) << 16;
            else {
                u32 bit = (u32)x * bpp, v = (RD8(xorp + sy * xstride + bit / 8) >> (8 - bpp - bit % 8)) & ((1u << bpp) - 1);
                rgb = RD32(pal + 4 * v) & 0xFFFFFF;
            }
            /* AND 1 + XOR 0: transparent; AND 1 + XOR white: inverted (shown black here) */
            row[x] = a ? (rgb ? 0xFF000000u : 0) : 0xFF000000u | rgb;
        }
    }
    return s;
}
static SDL_Cursor *cursor_for(CurRec *r) {
    if (r->is_sys) { if (!r->v[1]) r->v[1] = SDL_CreateSystemCursor(r->sys); return r->v[1]; }
    int s = cursor_scale();
    if (!r->v[s]) {
        SDL_Surface *big = SDL_CreateSurface(r->img->w * s, r->img->h * s, SDL_PIXELFORMAT_ARGB8888);
        SDL_BlitSurfaceScaled(r->img, NULL, big, NULL, SDL_SCALEMODE_NEAREST);
        r->v[s] = SDL_CreateColorCursor(big, r->hx * s, r->hy * s);
        SDL_DestroySurface(big);
        rt_log("cursor %X: scale %d", r->id, s);
    }
    return r->v[s];
}
static u32 load_cursor(u32 hi, u32 id) {
    for (int k = 0; k < g_ncur; k++) if (g_cur[k].hi == hi && g_cur[k].id == id) return 0x00C50000u + (u32)k;
    if (g_ncur >= 48) return 0;
    CurRec *r = &g_cur[g_ncur];
    memset(r, 0, sizeof *r);
    r->hi = hi; r->id = id;
    if (hi == GUEST_HINST) {
        u32 g = res_find(id, 12);   /* RT_GROUP_CURSOR -> first entry's RT_CURSOR id */
        if (!g) return 0;
        u32 gd = res_data(g, NULL);
        u32 cid = RD16(gd + 6 + 12);
        u32 sz, e = res_find(cid, 1);
        if (!e) return 0;
        u32 d = res_data(e, &sz);
        r->img = cursor_image(d, sz, &r->hx, &r->hy);
        if (!r->img) return 0;
    } else {
        r->is_sys = 1;
        switch (id) {
        case 32513: r->sys = SDL_SYSTEM_CURSOR_TEXT; break;
        case 32514: r->sys = SDL_SYSTEM_CURSOR_WAIT; break;
        case 32515: r->sys = SDL_SYSTEM_CURSOR_CROSSHAIR; break;
        case 32649: r->sys = SDL_SYSTEM_CURSOR_POINTER; break;
        case 32646: r->sys = SDL_SYSTEM_CURSOR_MOVE; break;
        case 32648: r->sys = SDL_SYSTEM_CURSOR_NOT_ALLOWED; break;
        case 32650: r->sys = SDL_SYSTEM_CURSOR_PROGRESS; break;
        default: r->sys = SDL_SYSTEM_CURSOR_DEFAULT;
        }
    }
    return 0x00C50000u + (u32)g_ncur++;
}
void HLE(user32, LoadCursorA) { HLE_RET(load_cursor(ARG(0), ARG(1)), 2); }
PAPI(LoadImageA) {
    u32 type = ARG(2);
    if (type == 2) RET(load_cursor(ARG(0), ARG(1)), 6);   /* IMAGE_CURSOR */
    if (type == 0 && (ARG(5) & 0x10)) RET(load_bmp_file(GSTR(ARG(1))), 6);   /* IMAGE_BITMAP, LR_LOADFROMFILE */
    ONCE_LOG("LoadImage of a resource bitmap/icon: placeholder");
    RET(g_gdi_next++, 6);
}
void port_cursor_refresh(void) {   /* after a resolution or layout change: the right size */
    u32 k = g_cur_set - 0x00C50000u;
    if (g_cur_set && k < (u32)g_ncur && g_show_count >= 0) SDL_SetCursor(cursor_for(&g_cur[k]));
}
void HLE(user32, SetCursor) {
    u32 old = g_cur_set, h = ARG(0), k = h - 0x00C50000u;
    g_cur_set = h;
    if (h && k < (u32)g_ncur) { SDL_Cursor *cu = cursor_for(&g_cur[k]); if (cu) SDL_SetCursor(cu); if (g_show_count >= 0) SDL_ShowCursor(); }
    else if (!h) SDL_HideCursor();
    HLE_RET(old, 1);
}
PAPI(GetCursor) { RET(g_cur_set, 0); }
PAPI(ShowCursor) {
    g_show_count += ARG(0) ? 1 : -1;
    if (g_show_count >= 0 && g_cur_set) SDL_ShowCursor(); else if (g_show_count < 0) SDL_HideCursor();
    RET((u32)g_show_count, 1);
}
PAPI(LoadIconA) { RET(g_gdi_next++, 2); }
PAPI(LoadBitmapA) { RET(g_gdi_next++, 2); }

/* ---------------------------------------------------------------- cursor position, clipping */
void HLE(user32, GetCursorPos) {
    WR32(ARG(0), (u32)g_mx); WR32(ARG(0) + 4, (u32)g_my);
    HLE_RET(1, 1);
}
void port_warp(s32 vx, s32 vy);       /* present_sdl.c */
void port_clip(int on);
void HLE(user32, SetCursorPos) {
    s32 x = (s32)ARG(0), y = (s32)ARG(1);
    g_mx = x; g_my = y;
    port_warp(x, y);
    HLE_RET(1, 2);
}
void HLE(user32, ClipCursor) { port_clip(ARG(0) != 0); HLE_RET(1, 1); }

/* ---------------------------------------------------------------- keyboard, text */
PAPI(GetKeyState) { u8 k = g_keys[ARG(0) & 0xFF]; RET((u32)(s32)(s16)((k & 0x80 ? 0x8000 : 0) | (k & 1)), 1); }
PAPI(IsCharAlphaA) { RET(isalpha((int)(ARG(0) & 0xFF)) != 0, 1); }
PAPI(IsCharAlphaNumericA) { RET(isalnum((int)(ARG(0) & 0xFF)) != 0, 1); }
PAPI(CharUpperA) {
    u32 a = ARG(0);
    if (!(a >> 16)) RET((u32)toupper((int)(a & 0xFF)), 1);
    for (u32 p = a; RD8(p); p++) WR8(p, (u8)toupper(RD8(p)));
    RET(a, 1);
}
PAPI(CharToOemA) { if (ARG(0) != ARG(1)) strcpy((char *)G2H(ARG(1)), GSTR(ARG(0))); RET(1, 2); }
PAPI(OemToCharA) { if (ARG(0) != ARG(1)) strcpy((char *)G2H(ARG(1)), GSTR(ARG(0))); RET(1, 2); }

/* wsprintfA / wvsprintfA with the arguments on the guest stack */
static u32 gprintf(u32 out, const char *f, u32 ap) {
    char buf[1100]; size_t o = 0;
    while (*f && o < 1024) {
        if (*f != '%') { buf[o++] = *f++; continue; }
        f++;
        if (*f == '%') { buf[o++] = '%'; f++; continue; }
        char spec[16] = "%"; int s = 1;
        while (*f && strchr("-+ #0", *f) && s < 8) spec[s++] = *f++;
        while (isdigit((unsigned char)*f) && s < 12) spec[s++] = *f++;
        if (*f == '.') { spec[s++] = *f++; while (isdigit((unsigned char)*f) && s < 14) spec[s++] = *f++; }
        while (*f == 'l' || *f == 'h') f++;
        char t = *f ? *f++ : 'd';
        spec[s++] = t == 'i' ? 'd' : t; spec[s] = 0;
        u32 v = RD32(ap); ap += 4;
        int n;
        if (t == 's') n = snprintf(buf + o, 1100 - o, spec, v ? GSTR(v) : "(null)");
        else if (t == 'c') n = snprintf(buf + o, 1100 - o, spec, (int)(v & 0xFF));
        else if (t == 'd' || t == 'i') n = snprintf(buf + o, 1100 - o, spec, (int)v);
        else n = snprintf(buf + o, 1100 - o, spec, (unsigned)v);
        if (n > 0) o += (size_t)n;
        if (o > 1024) o = 1024;
    }
    buf[o] = 0;
    memcpy(G2H(out), buf, o + 1);
    return (u32)o;
}
PAPI(wvsprintfA) { RET(gprintf(ARG(0), GSTR(ARG(1)), ARG(2)), 3); }
PAPI(wsprintfA) { RET(gprintf(ARG(0), GSTR(ARG(1)), c->esp + 12), 0); }   /* cdecl */

/* ---------------------------------------------------------------- menus, dialogs, misc */
PAPI(LoadMenuA) { RET(g_gdi_next++, 2); }
PAPI(GetMenu) { RET(0, 1); }
PAPI(SetMenu) { RET(1, 2); }
PAPI(DestroyMenu) { RET(1, 1); }
PAPI(GetSubMenu) { RET(0, 2); }
PAPI(GetMenuItemCount) { RET(0xFFFFFFFFu, 1); }
PAPI(GetMenuItemID) { RET(0xFFFFFFFFu, 2); }
PAPI(GetMenuState) { RET(0xFFFFFFFFu, 3); }
PAPI(GetMenuCheckMarkDimensions) { RET(0x000D000D, 0); }
PAPI(EnableMenuItem) { RET(0, 3); }
PAPI(CheckMenuItem) { RET(0, 3); }
PAPI(TrackPopupMenu) { RET(0, 7); }
PAPI(LoadAcceleratorsA) { RET(g_gdi_next++, 2); }
PAPI(TranslateAcceleratorA) { RET(0, 3); }
PAPI(DestroyAcceleratorTable) { RET(1, 1); }
PAPI(IsDialogMessageA) { RET(0, 2); }
PAPI(DialogBoxParamA) { rt_log("DialogBoxParamA(%X): dialogs are not available", ARG(1)); RET(0xFFFFFFFFu, 5); }
PAPI(CreateDialogIndirectParamA) { rt_log("CreateDialogIndirectParamA: dialogs are not available"); RET(0, 5); }
PAPI(EndDialog) { RET(1, 2); }
PAPI(GetDialogBaseUnits) { RET(0x00100008, 0); }
PAPI(WinHelpA) { RET(1, 4); }
PAPI(MessageBoxA) {
    const char *t = GSTR(ARG(1)), *cap = GSTR(ARG(2));
    rt_log("MessageBoxA(%s: %s)", cap ? cap : "", t ? t : "");
    u32 type = ARG(3) & 0xF;
    SDL_MessageBoxButtonData b[3];
    int n = 0;
    switch (type) {
    case 1: b[0] = (SDL_MessageBoxButtonData){SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 1, "OK"}; b[1] = (SDL_MessageBoxButtonData){SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 2, "Cancel"}; n = 2; break;
    case 4: b[0] = (SDL_MessageBoxButtonData){SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 6, "Yes"}; b[1] = (SDL_MessageBoxButtonData){SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 7, "No"}; n = 2; break;
    case 3: b[0] = (SDL_MessageBoxButtonData){SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT, 6, "Yes"}; b[1] = (SDL_MessageBoxButtonData){0, 7, "No"};
            b[2] = (SDL_MessageBoxButtonData){SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 2, "Cancel"}; n = 3; break;
    default: b[0] = (SDL_MessageBoxButtonData){SDL_MESSAGEBOX_BUTTON_RETURNKEY_DEFAULT | SDL_MESSAGEBOX_BUTTON_ESCAPEKEY_DEFAULT, 1, "OK"}; n = 1;
    }
    SDL_MessageBoxData d = {SDL_MESSAGEBOX_INFORMATION, NULL, cap ? cap : "Traffic Giant", t ? t : "", n, b, NULL};
    int hit = b[0].buttonID;
    if (!getenv("RECOMP_NOBOX")) SDL_ShowMessageBox(&d, &hit);
    RET((u32)hit, 4);
}
PAPI(ScrollWindow) { RET(1, 5); }
PAPI(ScrollWindowEx) { RET(0, 8); }
PAPI(GetScrollInfo) { RET(0, 3); }
PAPI(SetScrollInfo) { RET(0, 4); }
PAPI(GetScrollPos) { RET(0, 2); }
PAPI(SetScrollPos) { RET(0, 4); }
PAPI(GetScrollRange) { WR32(ARG(2), 0); WR32(ARG(3), 0); RET(1, 4); }
PAPI(SetScrollRange) { RET(1, 5); }
PAPI(ShowScrollBar) { RET(1, 3); }
PAPI(UnpackDDElParam) { if (ARG(2)) WR32(ARG(2), ARG(1) & 0xFFFF); if (ARG(3)) WR32(ARG(3), ARG(1) >> 16); RET(1, 4); }
PAPI(ReuseDDElParam) { RET((ARG(3) & 0xFFFF) | ARG(4) << 16, 5); }

const PortApi port_user32[] = {
    PENT(PostMessageA), PENT(PostQuitMessage), PENT(SendMessageA), PENT(DispatchMessageA), PENT(TranslateMessage),
    PENT(GetMessageTime), PENT(SetTimer), PENT(KillTimer), PENT(RegisterWindowMessageA), PENT(SetWindowsHookExA),
    PENT(UnhookWindowsHookEx), PENT(CallNextHookEx), PENT(CallWindowProcA), PENT(UnregisterClassA), PENT(GetClassNameA),
    PENT(CreateWindowExA), PENT(DestroyWindow), PENT(IsWindow), PENT(IsWindowVisible), PENT(IsWindowEnabled),
    PENT(EnableWindow), PENT(IsIconic), PENT(IsChild), PENT(GetParent), PENT(GetDesktopWindow), PENT(GetWindow),
    PENT(GetTopWindow), PENT(GetLastActivePopup), PENT(GetDlgItem), PENT(GetDlgCtrlID), PENT(GetNextDlgTabItem),
    PENT(SetWindowTextA), PENT(GetWindowTextA), PENT(GetWindowTextLengthA), PENT(SetPropA), PENT(GetPropA),
    PENT(RemovePropA), PENT(ShowWindow), PENT(UpdateWindow), PENT(InvalidateRect), PENT(ValidateRect),
    PENT(BringWindowToTop), PENT(ShowOwnedPopups), PENT(SetFocus), PENT(GetFocus), PENT(GetActiveWindow),
    PENT(SetActiveWindow), PENT(GetForegroundWindow), PENT(SetForegroundWindow), PENT(GetCapture), PENT(SetCapture),
    PENT(ReleaseCapture), PENT(BeginDeferWindowPos), PENT(DeferWindowPos), PENT(EndDeferWindowPos),
    PENT(AdjustWindowRectEx), PENT(GetWindowPlacement), PENT(SetWindowPlacement), PENT(SystemParametersInfoA),
    PENT(DefWindowProcA), PENT(GetDC), PENT(GetWindowDC), PENT(ReleaseDC), PENT(BeginPaint), PENT(EndPaint),
    PENT(GetDeviceCaps), PENT(GetStockObject), PENT(CreateCompatibleDC), PENT(SelectObject), PENT(DeleteDC),
    PENT(DeleteObject), PENT(CreateSolidBrush), PENT(CreatePen), PENT(CreateFontIndirectA), PENT(CreateBitmap),
    PENT(CreateRectRgn), PENT(SaveDC), PENT(RestoreDC), PENT(GetObjectA), PENT(GetTextMetricsA), PENT(GetSysColor),
    PENT(GetSysColorBrush), PENT(DrawTextA), PENT(TabbedTextOutA), PENT(GrayStringA), PENT(TextOutA), PENT(ExtTextOutA),
    PENT(SetRect), PENT(SetRectEmpty), PENT(CopyRect), PENT(OffsetRect), PENT(EqualRect), PENT(PtInRect),
    PENT(IntersectRect), PENT(LoadStringA), PENT(LoadImageA), PENT(GetCursor), PENT(ShowCursor), PENT(LoadIconA),
    PENT(LoadBitmapA), PENT(GetKeyState), PENT(IsCharAlphaA), PENT(IsCharAlphaNumericA), PENT(CharUpperA),
    PENT(CharToOemA), PENT(OemToCharA), PENT(wvsprintfA), PENT(wsprintfA), PENT(LoadMenuA), PENT(GetMenu),
    PENT(SetMenu), PENT(DestroyMenu), PENT(GetSubMenu), PENT(GetMenuItemCount), PENT(GetMenuItemID), PENT(GetMenuState),
    PENT(GetMenuCheckMarkDimensions), PENT(EnableMenuItem), PENT(CheckMenuItem), PENT(TrackPopupMenu),
    PENT(LoadAcceleratorsA), PENT(TranslateAcceleratorA), PENT(DestroyAcceleratorTable), PENT(IsDialogMessageA),
    PENT(DialogBoxParamA), PENT(CreateDialogIndirectParamA), PENT(EndDialog), PENT(GetDialogBaseUnits), PENT(WinHelpA),
    PENT(MessageBoxA), PENT(ScrollWindow), PENT(ScrollWindowEx), PENT(GetScrollInfo), PENT(SetScrollInfo),
    PENT(GetScrollPos), PENT(SetScrollPos), PENT(GetScrollRange), PENT(SetScrollRange), PENT(ShowScrollBar),
    PENT(UnpackDDElParam), PENT(ReuseDDElParam),
    {NULL, NULL}
};
