/* The portable presenter and input: an SDL window covering the chosen display (borderless
 * fullscreen, never a mode change), the game's frame drawn into it as display.c lays it out
 * (the same split UI, widescreen and zoom as on Windows), and SDL's mouse and keyboard turned
 * into the game's window messages (user32.c). */
#include "port.h"

static SDL_Window *g_win;
static SDL_Renderer *g_ren;
static SDL_Texture *g_tex;
static int g_tex_w, g_tex_h, g_tex_bpp, g_vsync_set = -1;
static float g_density = 1;
static int g_focused = 1;
static SDL_Mutex *g_plock;
static float g_refresh = 60;

/* frames handed over by threads other than the main one wait here for the main loop */
static void *g_pend; static size_t g_pend_cap; static int g_pend_w, g_pend_h, g_pend_bpp, g_pend_pitch, g_pend_on;

static void mon_update(void) {
    int pw = 0, ph = 0, ww = 1, wh = 1;
    SDL_GetWindowSizeInPixels(g_win, &pw, &ph);
    SDL_GetWindowSize(g_win, &ww, &wh);
    g_density = ww ? (float)pw / ww : 1;
    if (pw > 0 && ph > 0 && (pw != g_disp.mon.right || ph != g_disp.mon.bottom)) {
        SetRect(&g_disp.mon, 0, 0, pw, ph);
        rt_log("display: window %dx%d pixels (density %.2f)", pw, ph, g_density);
    }
}

void disp_init(void) {
    SDL_SetHint(SDL_HINT_VIDEO_MAC_FULLSCREEN_SPACES, "0");
    SDL_SetHint(SDL_HINT_MOUSE_FOCUS_CLICKTHROUGH, "1");
    int n = 0;
    SDL_DisplayID *ids = SDL_GetDisplays(&n), pick = 0;
    const char *want = getenv("RECOMP_MONITOR");
    long best = -1;
    for (int k = 0; k < n; k++) {
        const SDL_DisplayMode *m = SDL_GetDesktopDisplayMode(ids[k]);
        if (!m) continue;
        if (want && atoi(want) == k + 1) { pick = ids[k]; break; }
        long a = (long)(m->w * m->pixel_density) * (long)(m->h * m->pixel_density);
        if (a > best) { best = a; pick = ids[k]; }
    }
    SDL_free(ids);
    if (!pick) pick = SDL_GetPrimaryDisplay();
    const SDL_DisplayMode *m = SDL_GetDesktopDisplayMode(pick);
    if (m && m->refresh_rate > 0) g_refresh = m->refresh_rate;
    SDL_Rect b = {0, 0, 1920, 1080};
    SDL_GetDisplayBounds(pick, &b);
    SDL_PropertiesID p = SDL_CreateProperties();
    SDL_SetStringProperty(p, SDL_PROP_WINDOW_CREATE_TITLE_STRING, "Traffic Giant");
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_X_NUMBER, b.x);
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_Y_NUMBER, b.y);
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_WIDTH_NUMBER, b.w);
    SDL_SetNumberProperty(p, SDL_PROP_WINDOW_CREATE_HEIGHT_NUMBER, b.h);
    SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_FULLSCREEN_BOOLEAN, true);
    SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_HIGH_PIXEL_DENSITY_BOOLEAN, true);
    SDL_SetBooleanProperty(p, SDL_PROP_WINDOW_CREATE_HIDDEN_BOOLEAN, true);
    g_win = SDL_CreateWindowWithProperties(p);
    SDL_DestroyProperties(p);
    if (!g_win) port_trap("Could not open the game window: %s", SDL_GetError());
    g_ren = SDL_CreateRenderer(g_win, NULL);
    if (!g_ren) port_trap("Could not start drawing: %s", SDL_GetError());
    rt_log("present: SDL renderer %s", SDL_GetRendererName(g_ren));
    SetRect(&g_disp.mon, 0, 0, (LONG)(b.w * (m ? m->pixel_density : 1)), (LONG)(b.h * (m ? m->pixel_density : 1)));
    mon_update();
    g_disp.mag = 1;
    ws_load_settings();
    disp_layout();
    disp_set_mode(g_disp.mon.right, g_disp.mon.bottom, 16);
    g_disp.active = 0;
    g_plock = SDL_CreateMutex();
    rt_log("display: %d display(s), using %ldx%ld; game %dx%d, UI scale %d, %.0f Hz", n, g_disp.mon.right,
           g_disp.mon.bottom, g_disp.game_w, g_disp.game_h, g_disp.ui_scale, g_refresh);
}

void disp_attach_window(HWND h) {
    if (!h) return;
    g_disp.hwnd = h;
    g_disp.active = 1;
    if (g_win && (SDL_GetWindowFlags(g_win) & SDL_WINDOW_HIDDEN)) {
        SDL_ShowWindow(g_win);
        SDL_RaiseWindow(g_win);
        SDL_SyncWindow(g_win);
        mon_update();
        disp_set_mode(g_disp.vw, g_disp.vh, g_disp.vbpp);
    }
    void port_game_window_fit(void);
    port_game_window_fit();
}
void disp_translate_msg(MSG *m) { (void)m; }   /* messages are made in virtual coordinates already */

/* the cursor stays in the window while the game is in front (recomp.ini [input] LockCursor) */
static int g_guest_clip;
static int lock_wanted(void) {
    static int on = -1;
    if (on < 0) {
        char p[MAX_PATH + 16];
        GetModuleFileNameA(NULL, p, MAX_PATH);
        char *s = strrchr(p, '/'), *b = strrchr(p, '\\');
        if (b > s) s = b;
        strcpy(s ? s + 1 : p, "recomp.ini");
        const char *e = getenv("RECOMP_LOCKCURSOR");
        on = e ? atoi(e) != 0 : GetPrivateProfileIntA("input", "LockCursor", 1, p) != 0;
    }
    return on;
}
void disp_cursor_lock(void) {
    if (!g_win) return;
    bool want = (lock_wanted() || g_guest_clip) && g_focused && g_disp.active;
    if (SDL_GetWindowMouseGrab(g_win) != want) SDL_SetWindowMouseGrab(g_win, want);
}
void port_clip(int on) { g_guest_clip = on; disp_cursor_lock(); }
void port_warp(s32 vx, s32 vy) {
    LONG x = vx, y = vy;
    disp_virt_to_real(&x, &y);
    if (g_win) SDL_WarpMouseInWindow(g_win, x / g_density, y / g_density);
}

/* ------------------------------------------------------------------ input */
void port_input_mouse_move(s32 x, s32 y);
void port_input_mouse_button(int button, int down, int clicks);
void port_input_wheel(int delta);
void port_input_key(int vk, int scancode, int down, int repeat, int ch, int alt);
void port_input_focus(int on);
void port_input_quit(void);
void port_cursor_refresh(void);

static int vk_of(SDL_Keycode k, SDL_Scancode sc) {
    if (k >= 'a' && k <= 'z') return (int)(k - 'a' + 'A');
    if (k >= '0' && k <= '9') return (int)k;
    if (sc >= SDL_SCANCODE_F1 && sc <= SDL_SCANCODE_F12) return 0x70 + (sc - SDL_SCANCODE_F1);
    if (sc >= SDL_SCANCODE_KP_1 && sc <= SDL_SCANCODE_KP_9) return 0x61 + (sc - SDL_SCANCODE_KP_1);
    switch (sc) {
    case SDL_SCANCODE_KP_0: return 0x60;
    case SDL_SCANCODE_KP_PLUS: return 0x6B;
    case SDL_SCANCODE_KP_MINUS: return 0x6D;
    case SDL_SCANCODE_KP_MULTIPLY: return 0x6A;
    case SDL_SCANCODE_KP_DIVIDE: return 0x6F;
    case SDL_SCANCODE_KP_PERIOD: return 0x6E;
    case SDL_SCANCODE_KP_ENTER: return 0x0D;
    default: break;
    }
    switch (k) {
    case SDLK_RETURN: return 0x0D; case SDLK_ESCAPE: return 0x1B; case SDLK_BACKSPACE: return 0x08;
    case SDLK_TAB: return 0x09; case SDLK_SPACE: return 0x20; case SDLK_PAGEUP: return 0x21;
    case SDLK_PAGEDOWN: return 0x22; case SDLK_END: return 0x23; case SDLK_HOME: return 0x24;
    case SDLK_LEFT: return 0x25; case SDLK_UP: return 0x26; case SDLK_RIGHT: return 0x27; case SDLK_DOWN: return 0x28;
    case SDLK_INSERT: return 0x2D; case SDLK_DELETE: return 0x2E; case SDLK_PAUSE: return 0x13;
    case SDLK_LSHIFT: return 0xA0; case SDLK_RSHIFT: return 0xA1; case SDLK_LCTRL: return 0xA2;
    case SDLK_RCTRL: return 0xA3; case SDLK_LALT: return 0xA4; case SDLK_RALT: return 0xA5;
    case SDLK_CAPSLOCK: return 0x14; case SDLK_PRINTSCREEN: return 0x2C; case SDLK_SCROLLLOCK: return 0x91;
    case SDLK_SEMICOLON: return 0xBA; case SDLK_EQUALS: return 0xBB; case SDLK_COMMA: return 0xBC;
    case SDLK_MINUS: return 0xBD; case SDLK_PERIOD: return 0xBE; case SDLK_SLASH: return 0xBF;
    case SDLK_GRAVE: return 0xC0; case SDLK_LEFTBRACKET: return 0xDB; case SDLK_BACKSLASH: return 0xDC;
    case SDLK_RIGHTBRACKET: return 0xDD; case SDLK_APOSTROPHE: return 0xDE;
    default: return 0;
    }
}
static int char_of(SDL_Keycode k, SDL_Keymod mod) {
    if (mod & (SDL_KMOD_CTRL | SDL_KMOD_GUI)) return 0;
    if (k == SDLK_RETURN) return '\r';
    if (k == SDLK_BACKSPACE) return 8;
    if (k == SDLK_ESCAPE) return 27;
    if (k == SDLK_TAB) return 9;
    if (k < 32 || k > 126) return 0;
    if (!(mod & (SDL_KMOD_SHIFT | SDL_KMOD_CAPS))) return (int)k;
    if (k >= 'a' && k <= 'z') return (int)(k - 32);
    if (!(mod & SDL_KMOD_SHIFT)) return (int)k;
    static const char from[] = "1234567890-=[]\\;',./`", to[] = "!@#$%^&*()_+{}|:\"<>?~";
    const char *p = strchr(from, (int)k);
    return p ? to[p - from] : (int)k;
}

static void to_virtual(float wx, float wy, s32 *vx, s32 *vy) {
    LONG x = (LONG)(wx * g_density), y = (LONG)(wy * g_density);
    disp_real_to_virt(&x, &y);
    *vx = x; *vy = y;
}

static void present_pending(void);
/* RECOMP_AUTOINPUT="ms:x,y;ms:x,y;..." for testing: left clicks at game coordinates, each at its
 * time since the first pump (also "ms:key:VK" for a key press) */
static void auto_input(void) {
    static const char *spec; static int init; static u64 t0;
    if (!init) { init = 1; spec = getenv("RECOMP_AUTOINPUT"); t0 = SDL_GetTicks(); }
    while (spec && *spec) {
        char *e;
        unsigned long at = strtoul(spec, &e, 10);
        if (*e != ':' || SDL_GetTicks() - t0 < at) return;
        spec = e + 1;
        if (!strncmp(spec, "key:", 4)) {
            int vk = (int)strtol(spec + 4, &e, 0);
            port_input_key(vk, 0, 1, 0, 0, 0); port_input_key(vk, 0, 0, 0, 0, 0);
            rt_log("autoinput: key %d", vk);
        } else {
            long x = strtol(spec, &e, 10), y = *e == ',' ? strtol(e + 1, &e, 10) : 0;
            port_input_mouse_move((s32)x, (s32)y);
            port_input_mouse_button(1, 1, 1); port_input_mouse_button(1, 0, 1);
            rt_log("autoinput: click %ld,%ld", x, y);
        }
        spec = strchr(spec, ';');
        if (spec) spec++;
    }
}
void port_pump(void) {
    if (!SDL_IsMainThread()) return;
    auto_input();
    disp_cursor_lock();
    SDL_Event e;
    while (SDL_PollEvent(&e)) {
        switch (e.type) {
        case SDL_EVENT_QUIT: case SDL_EVENT_WINDOW_CLOSE_REQUESTED: port_input_quit(); break;
        case SDL_EVENT_WINDOW_FOCUS_GAINED: g_focused = 1; port_input_focus(1); break;
        case SDL_EVENT_WINDOW_FOCUS_LOST: g_focused = 0; port_input_focus(0); break;
        case SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED: case SDL_EVENT_WINDOW_DISPLAY_CHANGED: {
            RECT o = g_disp.mon;
            mon_update();
            if (!EqualRect(&o, &g_disp.mon)) { disp_set_mode(g_disp.vw, g_disp.vh, g_disp.vbpp); port_cursor_refresh(); }
            break;
        }
        case SDL_EVENT_MOUSE_MOTION: {
            if (!g_focused) break;
            s32 x, y;
            to_virtual(e.motion.x, e.motion.y, &x, &y);
            port_input_mouse_move(x, y);
            break;
        }
        case SDL_EVENT_MOUSE_BUTTON_DOWN: case SDL_EVENT_MOUSE_BUTTON_UP: {
            int b = e.button.button == SDL_BUTTON_LEFT ? 1 : e.button.button == SDL_BUTTON_RIGHT ? 2 : e.button.button == SDL_BUTTON_MIDDLE ? 3 : 0;
            s32 x, y;
            to_virtual(e.button.x, e.button.y, &x, &y);
            port_input_mouse_move(x, y);
            port_input_mouse_button(b, e.type == SDL_EVENT_MOUSE_BUTTON_DOWN, e.button.clicks);
            break;
        }
        case SDL_EVENT_MOUSE_WHEEL: {
            static float acc;   /* trackpads send fractions of a notch */
            acc += e.wheel.y * (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1 : 1);
            int notches = (int)acc;
            if (notches) { acc -= notches; port_input_wheel(notches * 120); }
            break;
        }
        case SDL_EVENT_KEY_DOWN: case SDL_EVENT_KEY_UP: {
            int down = e.type == SDL_EVENT_KEY_DOWN;
            if (down && e.key.key == SDLK_Q && (e.key.mod & SDL_KMOD_GUI)) { port_input_quit(); break; }   /* Cmd+Q */
            if (down && e.key.key == SDLK_RETURN && (e.key.mod & SDL_KMOD_ALT)) break;
            int vk = vk_of(e.key.key, e.key.scancode);
            int alt = (e.key.mod & SDL_KMOD_ALT) != 0 && vk != 0xA4 && vk != 0xA5;
            port_input_key(vk, (int)e.key.scancode, down, e.key.repeat, down ? char_of(e.key.key, e.key.mod) : 0, alt);
            break;
        }
        default: break;
        }
    }
    present_pending();
}

/* ------------------------------------------------------------------ drawing */
static void draw_region(int sx, int sy, int sw, int sh, float dx, float dy, float dw, float dh) {
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    SDL_FRect s = {(float)sx, (float)sy, (float)sw, (float)sh}, d = {dx, dy, dw, dh};
    SDL_RenderTexture(g_ren, g_tex, &s, &d);
}

static void shot_check(void) {
    static const char *dir; static int init, n;
    if (!init) { init = 1; dir = getenv("RECOMP_SHOTDIR"); }
    if (!dir) return;
    char p[1024];
    snprintf(p, sizeof p, "%s/take", dir);
    FILE *f = fopen(p, "rb");
    if (!f) return;
    fclose(f);
    remove(p);
    SDL_Surface *s = SDL_RenderReadPixels(g_ren, NULL);
    if (!s) return;
    snprintf(p, sizeof p, "%s/shot_%d.bmp", dir, n++);
    SDL_SaveBMP(s, p);
    SDL_DestroySurface(s);
}

static void draw(const void *pixels, int pitch, int w, int h, int bpp) {
    if (!g_tex || g_tex_w != w || g_tex_h != h || g_tex_bpp != bpp) {
        if (g_tex) SDL_DestroyTexture(g_tex);
        g_tex = SDL_CreateTexture(g_ren, bpp == 16 ? SDL_PIXELFORMAT_RGB565 : SDL_PIXELFORMAT_XRGB8888, SDL_TEXTUREACCESS_STREAMING, w, h);
        if (!g_tex) { rt_log("present: texture %dx%d failed: %s", w, h, SDL_GetError()); return; }
        SDL_SetTextureScaleMode(g_tex, SDL_SCALEMODE_PIXELART);
        g_tex_w = w; g_tex_h = h; g_tex_bpp = bpp;
    }
    SDL_UpdateTexture(g_tex, NULL, pixels, pitch);
    int vs = present_vsync();
    if (vs != g_vsync_set) { SDL_SetRenderVSync(g_ren, vs ? 1 : SDL_RENDERER_VSYNC_DISABLED); g_vsync_set = vs; }
    RECT vp = g_disp.vp;
    if (w != g_disp.vw || h != g_disp.vh) {              /* a frame of another size: fit it on its own */
        Display save = g_disp;
        disp_set_mode(w, h, bpp);
        vp = g_disp.vp;
        g_disp = save;
    }
    SDL_SetRenderDrawColor(g_ren, 0, 0, 0, 255);
    SDL_RenderClear(g_ren);
    float vx = (float)vp.left, vy = (float)vp.top, vw = (float)(vp.right - vp.left), vh = (float)(vp.bottom - vp.top);
    if (g_disp.split && !g_disp.wide && w == g_disp.vw && h == g_disp.vh) {
        int sc = g_disp.ui_scale, sy = g_disp.split_y, b = g_disp.ui_bar, ty = g_disp.out_h - b * sc;
        float ys = vh / g_disp.out_h;
        draw_region(0, 0, (int)(w / g_disp.mag), (int)(ty / g_disp.mag), vx, vy, vw, ty * ys);
        draw_region(0, sy, w / sc, b, vx, vy + ty * ys, vw, b * sc * ys);
    } else if (g_disp.split && g_disp.wide && w == g_disp.vw && h == g_disp.vh) {
        int s = g_disp.ui_scale, sy = g_disp.split_y, b = g_disp.ui_bar, cut = g_disp.ui_cut, rw = g_disp.ui_w - cut;
        float xs = vw / g_disp.out_w, ys = vh / g_disp.out_h, ty = (float)(g_disp.out_h - b * s);
        draw_region(0, 0, (int)(w / g_disp.mag), (int)(sy / g_disp.mag), vx, vy, vw, sy * ys);
        draw_region(0, sy, cut, b, vx, vy + ty * ys, cut * s * xs, b * s * ys);
        draw_region(cut, sy, rw, b, vx + (g_disp.out_w - rw * s) * xs, vy + ty * ys, rw * s * xs, b * s * ys);
    } else
        draw_region(0, 0, w, h, vx, vy, vw, vh);
    shot_check();
    SDL_RenderPresent(g_ren);
}

volatile int g_presents;
void present_frame(const void *pixels, int pitch, int w, int h, int bpp) {
    if (!g_ren || !pixels || w <= 0 || h <= 0 || (bpp != 16 && bpp != 32)) return;
    SDL_LockMutex(g_plock);
    if (SDL_IsMainThread()) { g_pend_on = 0; draw(pixels, pitch, w, h, bpp); }
    else {   /* SDL draws on the main thread only: keep the frame for its next pump */
        size_t need = (size_t)pitch * h;
        if (need > g_pend_cap) { free(g_pend); g_pend = malloc(need); g_pend_cap = need; }
        memcpy(g_pend, pixels, need);
        g_pend_w = w; g_pend_h = h; g_pend_bpp = bpp; g_pend_pitch = pitch; g_pend_on = 1;
    }
    g_presents++;
    SDL_UnlockMutex(g_plock);
}
static void present_pending(void) {
    if (!g_pend_on) return;
    SDL_LockMutex(g_plock);
    if (g_pend_on) { g_pend_on = 0; draw(g_pend, g_pend_pitch, g_pend_w, g_pend_h, g_pend_bpp); }
    SDL_UnlockMutex(g_plock);
}

void present_wait_vblank(void) {
    if (!present_vsync()) return;
    u64 period = (u64)(1e9 / (g_refresh > 0 ? g_refresh : 60));
    u64 now = SDL_GetTicksNS();
    SDL_DelayPrecise(period - now % period);
}
