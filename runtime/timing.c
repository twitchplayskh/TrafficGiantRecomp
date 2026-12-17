/* Game timing: the main loop (0x4f85c0) and the single-player scheduler
 * (vtable 0x53d1fc, global [0x56e120]).
 *
 * Every main-loop pass is a "step" (frame). A simulation tick runs when the
 * game clock (0x44a570: base + (timeGetTime - start) * speed, global
 * [0x56c7f0]) has advanced 100 ms past the previous tick. */
#include "display.h"
#ifndef RT_PORTABLE
#include <mmsystem.h>
#endif
#include <math.h>

volatile LONG g_steps, g_simticks, g_scrollpx, g_scrollcalls, g_scrollsteps;

/* ---- the game's millisecond time base ----
 * The game clock starts from timeGetTime() (Windows uptime) and its
 * constructor counts it twice (now = t + (t - 0) * speed), so clock values
 * reach 2^31 after ~12.4 days of uptime. Vehicle interpolation (0x4d8650)
 * loads the clock as unsigned but the segment start time with fisub/fidiv
 * dword, i.e. signed: past 2^31 the start goes negative, the progress
 * fraction is huge and clamps to 1, and every vehicle snaps to its next tile
 * and waits there (cars moving at "1 fps"; a reboot cured it, hence the
 * graphics-driver-update folklore). The game only ever uses differences of
 * timeGetTime, so it gets a time base that starts at game launch. */
#define TIME_ORIGIN 0x10000u                 /* not 0: some code may treat 0 as "unset" */
static u32 g_t0;
__attribute__((constructor)) static void time_init(void) {
    /* RECOMP_UPTIMECLOCK=1 keeps the original uptime-based clock (for comparison) */
    g_t0 = getenv("RECOMP_UPTIMECLOCK") ? 0 : timeGetTime() - TIME_ORIGIN;
}
u32 game_time(void) { return timeGetTime() - g_t0; }

void HLE(winmm, timeGetTime) { HLE_RET(game_time(), 0); }

static u32 clock_now(CPU *c) {           /* the game clock's virtual now() (slot +0xc) */
    u32 clk = RD32(0x56c7f0), ecx = c->ecx;
    c->ecx = clk;                         /* thiscall */
    u32 r = rt_guest_call(c, RD32(RD32(clk) + 0xc), NULL, 0);
    c->ecx = ecx;
    return r;
}

/* scheduler::step_done (vtable +0xd4): ++steps; step_time = now */
void OVERRIDE(0x4d5f00) {
    u32 s = c->ecx;
    WR32(s + 0x1090, RD32(s + 0x1090) + 1);
    WR32(s + 0x90d8, clock_now(c));
    InterlockedIncrement(&g_steps);
    c->esp += 4;
}

/* scheduler::sim_done (vtable +0xe0): last_sim_time = now */
void OVERRIDE(0x4d5fa0) {
    u32 s = c->ecx;
    WR32(s + 0x90dc, clock_now(c));
    InterlockedIncrement(&g_simticks);
    c->esp += 4;
}

/* ---- game clock (vtable 0x53ac68, object [0x56c7f0]) ----
 * +0x10 now, +0x14 base, +0x18 timeGetTime at base, +0x1c speed (float).
 * now() = ftol(base + (timeGetTime() - t0) * speed). */
static int g_clockprof = -1;
#define PROF_N 4096
static u32 prof_key[PROF_N], prof_cnt[PROF_N], prof_a[PROF_N], prof_b[PROF_N];
static DWORD prof_last;

static void prof_hit(u32 a, u32 b) {
    u32 k = a ^ (b * 2654435761u), h = (k * 40503u) & (PROF_N - 1);
    for (int n = 0; n < PROF_N; n++, h = (h + 1) & (PROF_N - 1)) {
        if (prof_key[h] == k && prof_cnt[h]) { prof_cnt[h]++; return; }
        if (!prof_cnt[h]) { prof_key[h] = k; prof_a[h] = a; prof_b[h] = b; prof_cnt[h] = 1; return; }
    }
}

static u32 caller_of(CPU *c, u32 skip) {   /* first plausible return address on the guest stack */
    for (u32 a = c->esp + skip; a < c->esp + 0x200; a += 4) {
        u32 v = RD32(a);
        if (v > 0x401000 && v < 0x538000 && *(u8 *)G2H(v - 5) == 0xE8) return v;
    }
    return 0;
}

void OVERRIDE(0x44a570) {
    u32 o = c->ecx;
    u32 dt = game_time() - RD32(o + 0x18);
    float sp; u32 raw = RD32(o + 0x1c); memcpy(&sp, &raw, 4);
    long double v = (long double)dt * sp + (long double)(int32_t)RD32(o + 0x14);
    u32 r = (u32)(int64_t)v;                      /* _ftol truncates */
    WR32(o + 0x10, r);
    c->eax = r;
    if (g_clockprof < 0) g_clockprof = getenv("RECOMP_CLOCKPROF") != NULL;
    if (g_clockprof) {
        u32 ra = RD32(c->esp);
        if (ra == 0x435C1E) prof_hit(0xAA000000 | (RD32(c->ebx + 8) & 0xFFFFFF), c->ebx);
        else if (ra == 0x435C78) prof_hit(0xBB000000 | (RD32(c->ebp + 8) & 0xFFFFFF), c->ebp);
        else prof_hit(ra, caller_of(c, 4));
        DWORD t = GetTickCount();
        if (t - prof_last > 5000) {
            if (prof_last) {
                rt_log("clockprof (5 s):");
                for (int k = 0; k < PROF_N; k++) if (prof_cnt[k] > 50) rt_log("  %6u  %06X <- %06X", prof_cnt[k], prof_a[k], prof_b[k]);
            }
            memset(prof_cnt, 0, sizeof prof_cnt);
            prof_last = t;
        }
    }
    c->esp += 4;
}

/* ---- edge scrolling ----
 * 0x4f8a60 runs once per frame from the frame function (0x4f8730). If the
 * cursor (view+0x470/0x474) touches a screen edge it moves the view origin
 * (tile units, V+0x18 / V+0x1c, V = view+0x46c) by 2<<zoom tiles and shifts
 * the picture (0x4f8fb0) - one step per frame, so the speed was the frame
 * rate (hence the "cap at 30 fps" advice). Same logic here, transcribed from
 * the original, but driven by real time: steps accumulate at
 * RECOMP_SCROLLRATE per second (default 60) and each is
 * RECOMP_SCROLLSTEP/2 of the game's step (default 1, i.e. half: 1<<zoom
 * tiles = 44 px). The default is the original's speed at 30 fps, in half
 * the jump size. */
static double g_scroll_rate = 60, g_scroll_acc;
static int g_scroll_half = 1, g_scroll_init;
static LARGE_INTEGER g_scroll_last, g_qpf;

static int scroll_steps(void) {          /* whole steps due now (0 = not yet) */
    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    if (g_scroll_init && g_scroll_rate == 0) return 1;
    if (!g_scroll_init) {
        const char *r = getenv("RECOMP_SCROLLRATE"), *s = getenv("RECOMP_SCROLLSTEP");
        if (r && atof(r) > 0) g_scroll_rate = atof(r);
        if (r && !strcmp(r, "frame")) g_scroll_rate = 0;   /* the original: one step per frame */
        if (s && atoi(s) == 2) g_scroll_half = 0;
        QueryPerformanceFrequency(&g_qpf);
        g_scroll_init = 1;
        g_scroll_last.QuadPart = 0;
        if (g_scroll_rate == 0) { g_scroll_half = 0; return 1; }
    }
    double dt = g_scroll_last.QuadPart ? (double)(now.QuadPart - g_scroll_last.QuadPart) / g_qpf.QuadPart : 1.0;
    g_scroll_last = now;
    if (dt > 0.1) {                      /* first frame at the edge (or after a stall): step at once */
        g_scroll_acc = 0;
        return 1;
    }
    g_scroll_acc += dt * g_scroll_rate;
    int n = (int)g_scroll_acc;
    if (n > 4) n = 4;                    /* slow frames: catch up a little, not jump across the map */
    g_scroll_acc -= n;
    if (g_scroll_acc > 1) g_scroll_acc = 1;
    return n;
}

void OVERRIDE(0x4f8a60) {
    u32 S = c->ecx, map = RD32(0x5923e4);
    ws_frame(c);
    c->esp += 4;                         /* ret (thiscall, no args) */
    c->eax = 0;
    if (!RD32(0x592ad0) || !map) return;
    u32 V = RD32(S + 0x46c);
    int32_t W = (int32_t)RD32(map + 0x74) - 1, H = (int32_t)RD32(map + 0x78) - 1;
    int32_t vw = (int32_t)RD32(V), vh = (int32_t)RD32(V + 4), zoom = (int32_t)RD32(V + 0x38);
    int32_t ox = (int32_t)RD32(V + 0x18), oy = (int32_t)RD32(V + 0x1c);
    int32_t cx = (int32_t)RD32(S + 0x470), cy = (int32_t)RD32(S + 0x474);

    /* which edge (the original's regions); dirX/dirY: -1, 0, +1 per axis, or no scroll */
    int dX = 0, dY = 0, q = vh >> 2;
    if (cx < 2) {                                          /* left */
        if (cy < q) dX = -1;                               /* top-left: X- */
        else if (cy < vh - q) { dX = -1; dY = 1; }         /* left: X-, Y+ */
        else dY = 1;                                       /* bottom-left: Y+ */
    } else if (cx >= vw - 2 && cx < (int32_t)RD32(V + 0x10)) {   /* right */
        if (cy < q) dY = -1;                               /* top-right: Y- */
        else if (cy >= vh - q) dX = 1;                     /* bottom-right: X+ */
        else { dX = 1; dY = -1; }                          /* right: X+, Y- */
    } else if (cy < 2) { dX = -1; dY = -1; }               /* top: X-, Y- */
    else if ((cy >= vh - 2 && cy < (g_disp.mag > 1 ? vh : (int32_t)RD32(V + 0x14))) ||   /* extra zoom: the UI strip's rows are below */
             (g_disp.wide && vh == g_disp.game_h && cy >= vh - g_disp.ui_bar - 2 && cy < vh - g_disp.ui_bar)) {
        dX = 1; dY = 1;                                    /* bottom: X+, Y+ (wide UI: also the map's own bottom rows) */
    }
    if (!dX && !dY) { g_scroll_last.QuadPart = 0; return; }

    InterlockedIncrement(&g_scrollcalls);
    int n = scroll_steps();
    if (!n) return;
    InterlockedExchangeAdd(&g_scrollsteps, n);                                        /* not due yet: draw the frame normally */
    int32_t step = (g_scroll_half ? 1 : 2) << zoom;
    step *= n;
    int32_t maxX = W - step, maxY = H - step;

    /* per axis, as the original: towards 0 by min(step, o) (nothing if o <= 0);
     * towards the far side by step, or up to the bound; if an axis the edge asks
     * for cannot move at all, the original does not scroll */
    int32_t mx = 0, my = 0;
    if (dX < 0) { if (ox <= 0) return; mx = -(ox > step ? step : ox); }
    if (dX > 0) { if (ox < maxX) mx = step; else if (ox < W) mx = W - ox; else return; }
    if (dY < 0) { if (oy <= 0) return; my = -(oy > step ? step : oy); }
    if (dY > 0) { if (oy < maxY) my = step; else if (oy < H) my = H - oy; else return; }

    WR32(V + 0x18, ox + mx);
    WR32(V + 0x1c, oy + my);
    int32_t hw = (0x2c >> zoom) >> 1, hh = (0x1c >> zoom) >> 1;
    u32 args[2] = {(u32)((mx - my) * hw), (u32)((mx + my) * hh)};
    u32 ecx = c->ecx;
    c->ecx = S;
    rt_guest_call(c, 0x4f8fb0, args, 2);                  /* shift the picture, draw the new strips */
    InterlockedExchangeAdd(&g_scrollpx, abs((int)args[0]) + abs((int)args[1]));
    c->ecx = ecx;
    c->eax = 1;
}

/* ---- right-button drag scrolling ----
 * 0x4f8cd0 runs once per frame while the right button is held. The original
 * takes the cursor's offset from where the drag started, warps the cursor
 * back there, and moves the view by (offset % 10) tiles per axis: the
 * remainder, not the quotient, so every small movement became up to 9 tiles
 * (200-400 px) per frame - the faster the frame rate, the more frames see a
 * small offset, and the faster the camera ran away. Here the offset is
 * applied as distance: the picture moves RECOMP_DRAGSPEED (default 1) screen
 * pixels per pixel of mouse movement, in the original's direction, whatever
 * the frame rate; fractions of a tile carry over to the next frame. */
static double g_drag_fx, g_drag_fy, g_drag_k = -1;
static LARGE_INTEGER g_drag_last;

void OVERRIDE(0x4f8cd0) {
    u32 S = c->ecx, map = RD32(0x5923e4);
    c->esp += 4;                         /* ret (thiscall, no args) */
    c->eax = 0;
    if (!RD32(0x592ad0) || !map) return;
    if (g_drag_k < 0) { const char *e = getenv("RECOMP_DRAGSPEED"); g_drag_k = e && atof(e) > 0 ? atof(e) : 1; }
    int32_t ax = (int32_t)RD32(S + 0x478), ay = (int32_t)RD32(S + 0x47c);
    int32_t dx = (int32_t)RD32(S + 0x470) - ax, dy = (int32_t)RD32(S + 0x474) - ay;
    u32 ecx = c->ecx;
    u32 args[2] = {(u32)ax, (u32)ay};
    rt_guest_call(c, RD32(0x5385f0), args, 2);           /* SetCursorPos(anchor), as the original */
    WR32(S + 0x470, ax);
    WR32(S + 0x474, ay);

    LARGE_INTEGER now, f;
    QueryPerformanceCounter(&now); QueryPerformanceFrequency(&f);
    if (!g_drag_last.QuadPart || (double)(now.QuadPart - g_drag_last.QuadPart) / f.QuadPart > 0.25)
        g_drag_fx = g_drag_fy = 0;                       /* a new drag */
    g_drag_last = now;
    g_drag_fx += dx * g_drag_k;
    g_drag_fy += dy * g_drag_k;

    u32 V = RD32(S + 0x46c);
    int32_t zoom = (int32_t)RD32(V + 0x38);
    int32_t hw = (0x2c >> zoom) >> 1, hh = (0x1c >> zoom) >> 1;
    if (hw <= 0 || hh <= 0) { c->ecx = ecx; return; }
    /* screen offset (fx, fy) = ((mx - my) * hw, (mx + my) * hh), solved for whole tiles */
    double tx = g_drag_fx / (2.0 * hw), ty = g_drag_fy / (2.0 * hh);
    int32_t mx = (int32_t)(tx + ty), my = (int32_t)(ty - tx);
    int32_t W = (int32_t)RD32(map + 0x74) - 1, H = (int32_t)RD32(map + 0x78) - 1;
    int32_t ox = (int32_t)RD32(V + 0x18), oy = (int32_t)RD32(V + 0x1c);
    if (ox + mx < 0) mx = -ox;
    if (ox + mx > W) mx = W - ox;
    if (oy + my < 0) my = -oy;
    if (oy + my > H) my = H - oy;
    g_drag_fx -= (double)(mx - my) * hw;
    g_drag_fy -= (double)(mx + my) * hh;
    /* at a map bound, drop what pushes further out (no build-up to unwind) */
    if (fabs(g_drag_fx) > 2.0 * hw) g_drag_fx = 0;
    if (fabs(g_drag_fy) > 2.0 * hh) g_drag_fy = 0;
    if (!mx && !my) { c->ecx = ecx; return; }
    WR32(V + 0x18, ox + mx);
    WR32(V + 0x1c, oy + my);
    u32 a2[2] = {(u32)((mx - my) * hw), (u32)((mx + my) * hh)};
    c->ecx = S;
    rt_guest_call(c, 0x4f8fb0, a2, 2);                    /* shift the picture, draw the new strips */
    c->ecx = ecx;
    c->eax = 1;
}


/* ---- depth-buffer runs ----
 * The renderer's depth buffer (renderer+0xd0: pixels at +8, pitch +0xc, height
 * +0x10, origin +0x14/+0x18; 4 bytes a pixel) keeps, in each entry's low 6 bits,
 * how many pixels from there on share its depth, counting down to 1 at the end
 * of a run. The sprite drawers skip ahead by that count; an entry of 0 made them
 * skip by nothing, for ever (the game froze while right-dragging the map at the
 * closest zoom: the entry at the edge of a scrolled strip). Before each redraw
 * pass (0x4a0020: thiscall renderer, clip rect by value, 2 more args) a 0 count
 * inside the clip becomes 1 - "this pixel alone", which never draws wrongly.
 * RECOMP_ZLOG=1 logs each repair. */
void LIFTED ORIG(004A0020)(CPU *c);
void OVERRIDE(0x4a0020) {
    static int logz = -1;
    if (logz < 0) logz = getenv("RECOMP_ZLOG") != NULL;
    u32 z = RD32(c->ecx + 0xd0);
    if (z && RD32(z + 8)) {
        u32 *px = (u32 *)G2H(RD32(z + 8));
        int pitch = (int)RD32(z + 0xc), h = (int)RD32(z + 0x10), ox = (int)RD32(z + 0x14), oy = (int)RD32(z + 0x18);
        int l = (int)ARG(0) - ox, t = (int)ARG(1) - oy, r = (int)ARG(2) - ox, b = (int)ARG(3) - oy;
        if (l < 0) l = 0;
        if (t < 0) t = 0;
        if (r > pitch) r = pitch;
        if (b > h) b = h;
        int fixed = 0;
        for (int y = t; y < b; y++)
            for (int x = l; x < r; x++) {
                u32 *e = px + (size_t)y * pitch + x;
                if (!(*e & 0x3f)) { *e |= 1; fixed++; }
            }
        if (fixed && logz) rt_log("zbuf: %d zero run(s) in %d,%d-%d,%d", fixed, l + ox, t + oy, r + ox, b + oy);
    }
    ORIG(004A0020)(c);
}
