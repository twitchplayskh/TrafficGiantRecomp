/* Display options added to the game: "Widescreen split UI", the 1920x1080 /
 * 2560x1440 resolutions, the extra (closest) zoom level and mouse-wheel zoom.
 *
 * Layout. In the native mode the game renders at the render size plus 160
 * rows (present.c, disp_layout): the map fills the render size's rows and the
 * 1280x160 UI strip - which the game places at "height - 160" - gets rows of
 * its own below them, where the map never draws. The presenter then either
 * shows the strip enlarged under the map (split UI off), or shows the whole
 * map and cuts the strip between the green information panel and the
 * minimap, drawing the left piece in the bottom-left corner and the right
 * piece (minimap, three camera views) in the bottom-right corner. The game
 * mode is the same either way, so the option switches on the fly.
 *
 * Resolutions. The game's options have three resolution slots (800x600,
 * 1024x768 and slot 3, the monitor's size). 1920x1080 and 2560x1440 are slot 3
 * too, with another size: choosing one rewrites slot 3 in both copies of the
 * resolution table, and the game sets the new mode when it leaves the menu
 * (it carries the UI strip across mode changes itself). The presenter scales
 * the picture to the monitor; the UI scale is the render height / 1080.
 *
 * Settings screen. It is built from a UI script (fe_grafik.ifc in the game's
 * archive). While it loads, its slot-3 checkbox is moved to make room, lines
 * for the new checkboxes and their labels are appended, and the screen's
 * name->handler table gets entries bound to native handlers registered at
 * spare guest addresses. The screen's constructor is followed by setting the
 * new controls' labels and states; OK commits them with the other options.
 * Saved in recomp.ini next to the recompiled exe.
 *
 * Extra zoom. Zoom level 0 is the game's closest. One step closer, the game's
 * map view is made 1.5x (RECOMP_ZOOMX) smaller than the screen area and the
 * presenter enlarges it to fill that area; the mouse mapping follows. */
#include "rt.h"
#include "display.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* spare guest addresses for the native handlers */
#define H_SPLIT     0x53fff0u
#define H_TSPLIT    0x53fff4u
#define H_VSYNC     0x53fff8u
#define H_TVSYNC    0x53fffcu
#define H_R1        0x53ffe0u   /* 1920x1080 */
#define H_TR1       0x53ffe4u
#define H_R2        0x53ffe8u   /* 2560x1440 */
#define H_TR2       0x53ffecu

#define H_SNDMENU   0x53ffd0u   /* Settings: the Sound entry */
#define H_TVOL      0x53ffd4u   /* Sound screen: the "Volume" heading */
#define H_SND(g, k) (0x53ff80u + 16u * (u32)(g) + 4u * (u32)(k))   /* volume row g: 0 label, 1 value, 2 down, 3 up */

#define RES_TABLE   0x5b22d0u   /* Steam's resolution table, 0x2c per slot (see ddraw.c) */
#define G_SCREEN    0x591fbcu   /* the game's screen object: resolution table copy, view at +0x46c */
#define G_RES       0x56c97cu   /* chosen resolution slot */
#define G_RES_PEND  0x552ce8u   /* slot ticked on the settings screen (byte) */
#define G_LANG      0x563944u   /* text language: 0x20 = the German originals */
#define G_SOUND     0x591f1cu   /* the game's sound object */

static const int k_res[3][2] = {{0, 0}, {1920, 1080}, {2560, 1440}};   /* 0: the monitor's size */
static int g_res;               /* index into k_res (saved) */
static int g_pend_split, g_pend_res, g_pend_vsync;   /* while the settings screen is open */
static u32 g_ctl_res[3];        /* our resolution checkboxes on the open screen ([0] unused) */
static const char *g_script;    /* UI script being loaded */
static u32 g_add_buf, g_add_len; /* script buffer that was extended */
static int g_have[3];           /* which resolution options this monitor gets */
static int g_mag;               /* extra zoom level on */
static double g_magx = 1.5;
static int g_resized, g_old_w, g_old_h;   /* slot 3 changed size while in game */
static int g_sound_mode;        /* the graphics screen is being opened as the Sound screen */
static u32 g_snd_scr;           /* the open Sound screen */
static u32 g_ctl_val[SND_GROUPS];        /* its value fields */
static int g_saved_level[SND_GROUPS];    /* levels when it opened (Cancel) */
static u32 g_hidden[40], g_hidden_scr;   /* controls taken off a screen's list, and that screen */
static int g_nhidden;

/* our texts: English, or German when the game shows its German originals */
static const char *tx(const char *en, const char *de) { return (RD32(G_LANG) & 0xff) == 0x20 ? de : en; }

/* ------------------------------------------------------------ settings */
static void ini_path(char *p) {
    DWORD n = GetModuleFileNameA(NULL, p, MAX_PATH);
    while (n && p[n - 1] != '\\' && p[n - 1] != '/') n--;
    strcpy(p + n, "recomp.ini");
}

void ws_load_settings(void) {
    char p[MAX_PATH];
    ini_path(p);
    const char *e = getenv("RECOMP_WIDEUI");
    g_disp.wide = e ? atoi(e) != 0 : GetPrivateProfileIntA("display", "WidescreenSplitUI", 1, p) != 0;
    int r = GetPrivateProfileIntA("display", "Resolution", 0, p);
    g_res = r == 1080 ? 1 : r == 1440 ? 2 : 0;
    g_disp.res_w = k_res[g_res][0];
    g_disp.res_h = k_res[g_res][1];
    const char *z = getenv("RECOMP_ZOOMX");
    if (z && atof(z) >= 1.1 && atof(z) <= 3) g_magx = atof(z);
}

static void save_settings(void) {
    char p[MAX_PATH];
    ini_path(p);
    WritePrivateProfileStringA("display", "WidescreenSplitUI", g_disp.wide ? "1" : "0", p);
    WritePrivateProfileStringA("display", "Resolution", g_res == 1 ? "1080" : g_res == 2 ? "1440" : "0", p);
}

/* resolution options: those smaller than the monitor (the monitor's own is slot 3's label) */
static void res_options(void) {
    int mw = g_disp.mon.right - g_disp.mon.left, mh = g_disp.mon.bottom - g_disp.mon.top;
    for (int k = 1; k < 3; k++) g_have[k] = k_res[k][0] < mw && k_res[k][1] <= mh;
}

/* New native mode size into both copies of the resolution table; the game
 * sets it when it next enters the game screen. */
static void apply_layout(void) {
    g_disp.res_w = k_res[g_res][0];
    g_disp.res_h = k_res[g_res][1];
    disp_layout();
    int w, h;
    disp_game_mode(&w, &h);
    WR32(RES_TABLE + 0x2c * 3, w);
    WR32(RES_TABLE + 0x2c * 3 + 4, h);
    u32 s = RD32(G_SCREEN);
    u32 app = RD32(0x589588);
    if (s && RD32(0x591f24) == 3 && app && RD32(app + 0x1fc)) {   /* in game at slot 3: the move below */
        g_old_w = RD16(s + 0x3a); g_old_h = RD16(s + 0x3c);
        g_resized = g_old_w != w || g_old_h != h;
    }
    if (s) {
        WR16(s + 0x3a, w);
        WR16(s + 0x3c, h);
        WR32(s + 0x40, h - 600);
    }
    disp_set_mode(g_disp.vw, g_disp.vh, g_disp.vbpp);   /* current (menu) mode: refresh the flags */
    save_settings();
    rt_log("display options: split UI %s, render %dx%d, game mode %dx%d, UI scale %d", g_disp.wide ? "on" : "off",
           g_disp.rend_w, g_disp.rend_h, w, h, g_disp.ui_scale);
}

/* ------------------------------------------------------------ controls */
static void set_state(CPU *c, u32 ctl, int on) {       /* checkbox: vtable +0x40 (0 / 2) */
    if (!ctl) return;
    u32 a = on ? 2 : 0, ecx = c->ecx;
    c->ecx = ctl;
    rt_guest_call(c, RD32(RD32(ctl) + 0x40), &a, 1);
    c->ecx = ecx;
}

static void set_text(CPU *c, u32 ctl, const char *t) {
    if (!ctl) return;
    u32 a = (u32)(uintptr_t)t, ecx = c->ecx;
    c->ecx = ctl;
    rt_guest_call(c, 0x4aa5f0, &a, 1);
    c->ecx = ecx;
}

/* handlers: cdecl, the screen as argument; the checkbox toggles itself first */
static void LIFTED h_split(CPU *c) { g_pend_split = !g_pend_split; c->esp += 4; }
static void LIFTED h_vsync(CPU *c) { g_pend_vsync = !g_pend_vsync; c->esp += 4; }
static void LIFTED h_text(CPU *c) { c->esp += 4; }

static void pick_res(CPU *c, int k) {
    u32 scr = ARG(0);
    WR8(G_RES_PEND, 3);
    g_pend_res = k;
    set_state(c, RD32(scr + 0x80), 0);         /* the game's 800x600, 1024x768, monitor-size boxes */
    set_state(c, RD32(scr + 0x84), 0);
    set_state(c, RD32(scr + 0x88), 0);
    for (int j = 1; j < 3; j++) set_state(c, g_ctl_res[j], j == k);
    c->esp += 4;
}
static void LIFTED h_r1(CPU *c) { pick_res(c, 1); }
static void LIFTED h_r2(CPU *c) { pick_res(c, 2); }

/* Settings, "Sound": the graphics screen (as "Graphics" does), as the Sound screen */
static void LIFTED h_sndmenu(CPU *c) { g_sound_mode = 1; WR32(RD32(G_SCREEN) + 0x488, 3); c->esp += 4; }

/* "Graphics" */
void LIFTED ORIG(00425A10)(CPU *c);
void OVERRIDE(0x425a10) { g_sound_mode = 0; ORIG(00425A10)(c); }

static void show_level(CPU *c, int g) {
    static char t[SND_GROUPS][8];
    sprintf(t[g], "%d", snd_level(g));
    set_text(c, g_ctl_val[g], t[g]);
}

/* a sound of the group, at its new level */
static void preview(CPU *c, int g) {
    static const u32 k_snd[SND_GROUPS][2] = {{2, 0}, {2, 0}, {7, 1}, {37, 5}, {33, 4}};   /* sound, channel */
    u32 obj = RD32(G_SOUND);
    if (!obj) return;
    u32 a[4] = {k_snd[g][0], k_snd[g][1], 0, 0}, ecx = c->ecx;
    c->ecx = obj;
    rt_guest_call(c, 0x4fbda0, a, 4);
    c->ecx = ecx;
}

static void vol_step(CPU *c, int g, int d) {
    u32 scr = ARG(0), ecx = c->ecx;
    snd_set_level(g, snd_level(g) + 10 * d);
    show_level(c, g);
    c->ecx = scr;
    rt_guest_call(c, 0x4a6f90, NULL, 0);   /* redraw changed controls, as the game's arrows do */
    c->ecx = ecx;
    preview(c, g);
    c->esp += 4;
}
#define VOLFN(g) \
    static void LIFTED h_dn##g(CPU *c) { vol_step(c, g, -1); } \
    static void LIFTED h_up##g(CPU *c) { vol_step(c, g, +1); }
VOLFN(0) VOLFN(1) VOLFN(2) VOLFN(3) VOLFN(4)
static const GuestFn k_dn[SND_GROUPS] = {h_dn0, h_dn1, h_dn2, h_dn3, h_dn4};
static const GuestFn k_up[SND_GROUPS] = {h_up0, h_up1, h_up2, h_up3, h_up4};

static const char *vol_label(int g) {
    switch (g) {
    case SND_MASTER:    return tx("Master volume", "Gesamtlautst\xe4" "rke");
    case SND_INTERFACE: return tx("Interface", "Oberfl\xe4" "che");
    case SND_TRAFFIC:   return tx("Traffic noise", "Verkehrsl\xe4" "rm");
    case SND_VEHICLES:  return tx("Vehicles", "Fahrzeuge");
    default:            return tx("Ambience", "Umgebung");
    }
}

/* Controls taken off a screen's control list (a singly linked list at +0x34:
 * next, control) are neither drawn nor clicked; the game's own code still has
 * them and reads them. They are put back before the screen is destroyed, whose
 * destructor frees the list. */
static int keep_ctl(u32 scr, u32 ctl) {   /* everything else stays: the background is one of them */
    if (!g_sound_mode) return ctl != RD32(scr + 0x9c) && ctl != RD32(scr + 0x70);   /* graphics: not the Sound box */
    /* the Sound screen: none of the graphics options (the game's, by its slots, and ours) */
    static const u32 slots[] = {0x80, 0x84, 0x88, 0x8c, 0x90, 0x94, 0x98, 0xa0,
                                0x50, 0x54, 0x58, 0x5c, 0x60, 0x64, 0x68, 0x6c, 0x74};
    for (int k = 0; k < (int)(sizeof slots / sizeof *slots); k++) if (ctl == RD32(scr + slots[k])) return 0;
    u32 h = RD32(ctl + 0x14);
    return h != H_R1 && h != H_R2 && h != H_TR1 && h != H_TR2 && h != H_SPLIT && h != H_TSPLIT &&
           h != H_VSYNC && h != H_TVSYNC;
}
static void hide_controls(u32 scr) {
    g_nhidden = 0;
    g_hidden_scr = scr;
    u32 pp = scr + 0x34, node;
    while ((node = RD32(pp)) != 0) {
        u32 ctl = RD32(node + 4);
        if (ctl && !keep_ctl(scr, ctl) && g_nhidden < 40) {
            WR32(pp, RD32(node));
            g_hidden[g_nhidden++] = node;
        } else pp = node;
    }
}

/* screen destructor (base class; thiscall): the hidden controls back first */
void LIFTED ORIG(004A4820)(CPU *c);
void OVERRIDE(0x4a4820) {
    u32 scr = c->ecx;
    if (scr && scr == g_hidden_scr) {
        for (int k = 0; k < g_nhidden; k++) { WR32(g_hidden[k], RD32(scr + 0x34)); WR32(scr + 0x34, g_hidden[k]); }
        g_nhidden = 0;
        g_hidden_scr = 0;
    }
    if (scr && scr == g_snd_scr) { g_snd_scr = 0; g_sound_mode = 0; }
    ORIG(004A4820)(c);
}

/* the game's texts (cdecl, German original -> this language) */
void LIFTED ORIG(00504420)(CPU *c);
void OVERRIDE(0x504420) {
    const char *k = (const char *)(uintptr_t)ARG(0), *r = NULL;
    if (k && k[0] == 'G' && !strcmp(k, "Grafik/Sound")) r = tx("Graphics", "Grafik");
    else if (k && k[0] == 'G' && !strcmp(k, "Grafik - Sound")) r = g_sound_mode ? "Sound" : tx("Graphics", "Grafik");
    if (r) { HLE_RET((u32)(uintptr_t)r, 0); return; }
    ORIG(00504420)(c);
}

/* the game's own resolution handlers: untick ours */
static void after_game_res(CPU *c) {           /* 800x600 / 1024x768 picked */
    if (RD8(G_RES_PEND) != 3)
        for (int j = 1; j < 3; j++) set_state(c, g_ctl_res[j], 0);
}
void LIFTED ORIG(004275A0)(CPU *c);
void OVERRIDE(0x4275a0) { ORIG(004275A0)(c); after_game_res(c); }
void LIFTED ORIG(00427600)(CPU *c);
void OVERRIDE(0x427600) { ORIG(00427600)(c); after_game_res(c); }
void LIFTED ORIG(00427660)(CPU *c);
void OVERRIDE(0x427660) {
    ORIG(00427660)(c);
    if (RD8(G_RES_PEND) == 3) { g_pend_res = 0; for (int j = 1; j < 3; j++) set_state(c, g_ctl_res[j], 0); }
}

/* ------------------------------------------------------------ the script */
typedef struct { const char *name; u32 h; } Entry;
static Entry g_ent[48];
static int g_nent;
static char g_lines[4096];
static const char *g_dumpname;  /* RECOMP_DUMPIFC: script being loaded */

static void build_lines(void) {
    res_options();
    /* places for the resolution boxes: the slot-3 box's own, then a second column */
    static const int pos[3][2] = {{36, 216}, {176, 160}, {176, 188}};
    int n = 0;
    char *o = g_lines;
    o += sprintf(o, "\r\n");
    g_nent = 0;
    for (int k = 1; k < 3; k++) {
        if (!g_have[k]) continue;
        o += sprintf(o, "CheckButton= %d,%d,16,16,Res%d,fe_checkbox.bmp,,Res%d\r\n", pos[n][0], pos[n][1], k, k);
        o += sprintf(o, "TextField= %d,%d,%d,24,3,0,,TextRes%d\r\n", pos[n][0] + 24, pos[n][1] - 4, pos[n][0] < 100 ? 110 : 256, k);
        g_ent[g_nent].name = k == 1 ? "Res1" : "Res2";       g_ent[g_nent++].h = k == 1 ? H_R1 : H_R2;
        g_ent[g_nent].name = k == 1 ? "TextRes1" : "TextRes2"; g_ent[g_nent++].h = k == 1 ? H_TR1 : H_TR2;
        n++;
    }
    o += sprintf(o, "CheckButton= 36,484,16,16,SplitUI,fe_checkbox.bmp,,SplitUI\r\n");
    o += sprintf(o, "TextField= 60,484,256,24,3,0,,TextSplitUI\r\n");
    g_ent[g_nent].name = "SplitUI";     g_ent[g_nent++].h = H_SPLIT;
    g_ent[g_nent].name = "TextSplitUI"; g_ent[g_nent++].h = H_TSPLIT;
    /* V-Sync, beside "Left-hand traffic" */
    o += sprintf(o, "CheckButton= 320,456,16,16,VSync,fe_checkbox.bmp,,VSync\r\n");
    o += sprintf(o, "TextField= 344,452,160,24,3,0,,TextVSync\r\n");
    g_ent[g_nent].name = "VSync";       g_ent[g_nent++].h = H_VSYNC;
    g_ent[g_nent].name = "TextVSync";   g_ent[g_nent++].h = H_TVSYNC;
    if (!g_sound_mode) return;
    /* the Sound screen: a row per group, "label   < 80 % >" */
    static char names[SND_GROUPS][4][16];
    static const char *const kind[4] = {"VolLabel", "VolValue", "VolDown", "VolUp"};
    o += sprintf(o, "TextField= 8,104,300,24,3,0,,TextVolume\r\n");
    g_ent[g_nent].name = "TextVolume"; g_ent[g_nent++].h = H_TVOL;
    for (int g = 0; g < SND_GROUPS; g++) {
        int y = 144 + 50 * g;
        for (int k = 0; k < 4; k++) {
            sprintf(names[g][k], "%s%d", kind[k], g);
            g_ent[g_nent].name = names[g][k]; g_ent[g_nent++].h = H_SND(g, k);
        }
        o += sprintf(o, "TextField= 36,%d,250,24,3,0,,%s\r\n", y - 4, names[g][0]);
        o += sprintf(o, "ScrollButton= 296,%d,20,18,fahrz_2_linksb.bmp,,%s\r\n", y - 1, names[g][2]);
        o += sprintf(o, "TextField= 324,%d,64,24,3,0,,%s\r\n", y - 4, names[g][1]);
        o += sprintf(o, "ScrollButton= 392,%d,20,18,fahrz_2_rechtsb.bmp,,%s\r\n", y - 1, names[g][3]);
    }
}

/* the Settings menu: the Sound entry under Graphics */
static void build_menu_lines(void) {
    sprintf(g_lines, "\r\nDialogTextButton= 92,402,380,35,Sound,,Sound,SoundMenu\r\n");
    g_nent = 0;
    g_ent[g_nent].name = "SoundMenu"; g_ent[g_nent++].h = H_SNDMENU;
}

static void replace_once(char *t, u32 *n, const char *from, const char *to) {
    char *p = strstr(t, from);
    if (!p) return;
    size_t fl = strlen(from), tl = strlen(to);
    memmove(p + tl, p + fl, *n - (size_t)(p - t) - fl + 1);
    memcpy(p, to, tl);
    *n = *n - (u32)fl + (u32)tl;
}

/* where the slot-3 box goes when ours take its place */
static void move_native(char *t, u32 *n) {
    if (g_sound_mode) {   /* the Sound box goes under the volume rows */
        replace_once(t, n, "CheckButton= 168,432,16,16,", "CheckButton= 36,420,16,16,");
        replace_once(t, n, "TextField= 192,428,256,24,", "TextField= 60,416,300,24,");
    }
    int k = g_have[1] + g_have[2];
    if (!k) return;
    static const int pos[3][2] = {{36, 216}, {176, 160}, {176, 188}};
    char from1[] = "CheckButton= 36,216,16,16,", from2[] = "TextField= 60,212,256,24,";
    char to1[64], to2[64];
    sprintf(to1, "CheckButton= %d,%d,16,16,", pos[k][0], pos[k][1]);
    sprintf(to2, "TextField= %d,%d,%d,24,", pos[k][0] + 24, pos[k][1] - 4, pos[k][0] < 100 ? 110 : 256);
    /* labels in the first column are 256 wide and would paint over the second: 110 */
    const char *from[4] = {from1, from2, "TextField= 60,156,256,24,", "TextField= 60,184,256,24,"};
    const char *to[4] = {to1, to2, "TextField= 60,156,110,24,", "TextField= 60,184,110,24,"};
    for (int j = 0; j < 4; j++) {
        char *p = strstr(t, from[j]);
        if (!p) continue;
        size_t fl = strlen(from[j]), tl = strlen(to[j]);
        memmove(p + tl, p + fl, *n - (size_t)(p - t) - fl + 1);
        memcpy(p, to[j], tl);
        *n = *n - (u32)fl + (u32)tl;
    }
}

static void register_handlers(void) {
    static int reg;
    if (reg) return;
    reg = 1;
    if (!rt_register_fn(H_SPLIT, h_split) || !rt_register_fn(H_TSPLIT, h_text) ||
        !rt_register_fn(H_VSYNC, h_vsync) || !rt_register_fn(H_TVSYNC, h_text) ||
        !rt_register_fn(H_R1, h_r1) || !rt_register_fn(H_TR1, h_text) ||
        !rt_register_fn(H_R2, h_r2) || !rt_register_fn(H_TR2, h_text) ||
        !rt_register_fn(H_SNDMENU, h_sndmenu) || !rt_register_fn(H_TVOL, h_text))
        rt_log("display options: handler addresses in use");
    for (int g = 0; g < SND_GROUPS; g++)
        if (!rt_register_fn(H_SND(g, 0), h_text) || !rt_register_fn(H_SND(g, 1), h_text) ||
            !rt_register_fn(H_SND(g, 2), k_dn[g]) || !rt_register_fn(H_SND(g, 3), k_up[g]))
            rt_log("sound options: handler addresses in use");
}

/* UI script loader (thiscall screen, name, archive; ret 8). For the settings
 * screen: more name->handler table entries while its script loads. */
void LIFTED ORIG(004A6970)(CPU *c);
void OVERRIDE(0x4a6970) {
    const char *name = (const char *)(uintptr_t)ARG(0);
    u32 scr = c->ecx;
    int menu = name && !_stricmp(name, "main_einstellungen.ifc");
    if (!name || (!menu && _stricmp(name, "fe_grafik.ifc") != 0)) {
        g_dumpname = getenv("RECOMP_DUMPIFC") ? name : NULL;   /* testing aid: every script */
        ORIG(004A6970)(c);
        g_dumpname = NULL;
        return;
    }
    register_handlers();
    if (menu) build_menu_lines(); else build_lines();
    static u8 tab[64 * 0x68];
    u32 old = RD32(scr + 0x28);
    u8 n = RD8(scr + 0x2c);
    int ok = n + g_nent <= 64 && old;
    if (ok) {
        memcpy(tab, (void *)(uintptr_t)old, n * 0x68);
        for (int k = 0; k < g_nent; k++) {
            u8 *e = tab + (n + k) * 0x68;
            memset(e, 0, 0x68);
            strcpy((char *)e, g_ent[k].name);
            WR32((u32)(uintptr_t)e + 0x64, g_ent[k].h);
        }
        WR32(scr + 0x28, (u32)(uintptr_t)tab);
        WR8(scr + 0x2c, n + g_nent);
    }
    g_script = ok ? name : NULL;     /* no lines without handlers for them */
    ORIG(004A6970)(c);
    g_script = NULL;
    g_add_buf = 0;
    if (!ok) return;
    WR32(scr + 0x28, old);           /* the constructor walks the table by count */
    WR8(scr + 0x2c, n);
}

/* The Settings menu's background (512x600, 8 bit, bottom-up) has the bracket
 * and lines of each entry painted in. For the Sound entry, 100 rows under
 * Graphics, they are copied from the Graphics entry's: its bracket, its line
 * along the bottom (turning down 10 px inside the right-hand line it joins)
 * and its line in from the left, which here comes down the left edge at x 6,
 * outside the other entries' lines. Thin strips, so little of the map moves. */
static void menu_art(u8 *px) {
    static u8 s[512 * 600];
    memcpy(s, px, sizeof s);
#define S(x, y) s[(599 - (y)) * 512 + (x)]
#define P(x, y) px[(599 - (y)) * 512 + (x)]
    for (int y = 0; y < 406; y++)            /* the new line down the left edge (from x 14's) */
        for (int x = 2; x < 12; x++) P(x, y) = S(x + 8, y % 300);
    for (int y = 306; y < 326; y++)          /* its corner */
        for (int x = 2; x < 12; x++) P(x, y + 100) = S(x + 8, y);
    for (int y = 318; y < 326; y++)          /* in from the left to the bracket */
        for (int x = 12; x < 76; x++) P(x, y + 100) = S(x < 20 ? x + 16 : x, y);
    for (int y = 296; y < 345; y++)          /* the bracket */
        for (int x = 70; x < 100; x++) P(x, y + 100) = S(x, y);
    for (int y = 339; y < 347; y++)          /* along the bottom */
        for (int x = 100; x < 467; x++) P(x, y + 100) = S(x, y);
    for (int y = 330; y < 356; y++)          /* the corner down */
        for (int x = 460; x < 482; x++) P(x, y + 100) = S(x + 10, y);
    for (int y = 456; y < 600; y++)          /* down to the bottom */
        for (int x = 470; x < 482; x++) P(x, y) = S(x + 10, y);
#undef S
#undef P
}

/* The graphics screen's background (512x600, 8 bit, bottom-up) has a white
 * square painted under each of the game's checkboxes, which the boxes cover.
 * Under a box that is hidden (the Sound box on Graphics, all of them but the
 * Sound box on the Sound screen, which moves) the square is painted over. */
static u8 g_gpal[1024];      /* its palette (B, G, R, 0), read just before */

static int g_gused[256];     /* palette entries the picture uses (others may be special) */

static int nearest(int r, int g, int b) {
    int best = 0, bd = 1 << 30;
    for (int i = 0; i < 256; i++) {
        if (g_gused[i] < 64) continue;
        int dr = g_gpal[i * 4 + 2] - r, dg = g_gpal[i * 4 + 1] - g, db = g_gpal[i * 4] - b;
        int d = dr * dr + dg * dg + db * db;
        if (d < bd) bd = d, best = i;
    }
    return best;
}

static void grafik_art(u8 *px) {
    static const int box[8][2] = {{36, 160}, {36, 188}, {36, 216}, {108, 280}, {108, 308},
                                  {108, 336}, {108, 364}, {168, 432}};
    memset(g_gused, 0, sizeof g_gused);
    for (int i = 0; i < 512 * 600; i++) g_gused[px[i]]++;
    for (int k = 0; k < 8; k++) {
        if (!g_sound_mode && k != 7) continue;
        /* the square with its bevel: x-2..x+18, y-2..y+18; each row is blended
         * from the pixels left and right of it, so map lines run on through */
        int x0 = box[k][0] - 2, x1 = box[k][0] + 19;
        for (int y = box[k][1] - 2; y < box[k][1] + 19; y++) {
            u8 *row = px + (599 - y) * 512;
            const u8 *l = g_gpal + row[x0 - 1] * 4, *r = g_gpal + row[x1] * 4;
            for (int x = x0; x < x1; x++) {
                int t = x - x0 + 1, n = x1 - x0 + 1;
                row[x] = (u8)nearest((l[2] * (n - t) + r[2] * t) / n, (l[1] * (n - t) + r[1] * t) / n,
                                     (l[0] * (n - t) + r[0] * t) / n);
            }
        }
    }
}

/* archive entry read (thiscall archive, entry, buf, size; ret 0xc): edit the
 * settings script in its buffer (a 4.9 KB stack array; the script is 1.3 KB).
 * The loader then makes a CString of the buffer with the entry's size; that
 * length is changed in the CString constructor below. */
void LIFTED ORIG(00430F50)(CPU *c);
void OVERRIDE(0x430f50) {
    u32 buf = ARG(1), n = ARG(2), h = ARG(0);
    ORIG(00430F50)(c);
    if (n == 512 * 600 && h && RD32(h + 0x10) &&
        !_stricmp((const char *)(uintptr_t)(RD32(h + 0x10) + 0x10), "main_einstellungen.bmp"))
        menu_art((u8 *)(uintptr_t)buf);
    if ((n == 512 * 600 || n == 1024) && h && RD32(h + 0x10) &&
        !_stricmp((const char *)(uintptr_t)(RD32(h + 0x10) + 0x10), "main_grafik.bmp")) {
        if (n == 1024) memcpy(g_gpal, (void *)(uintptr_t)buf, 1024);
        else grafik_art((u8 *)(uintptr_t)buf);
    }
    /* only the script itself: the bitmaps the script names are read while it
     * is parsed, and their headers must stay as they are */
    if (g_script && !g_add_buf && n < 3000 && h && RD32(h + 0x10) &&
        !_stricmp((const char *)(uintptr_t)(RD32(h + 0x10) + 0x10), g_script)) {
        static char t[4096];
        memcpy(t, (void *)(uintptr_t)buf, n);
        t[n] = 0;
        u32 len = n;
        if (!_stricmp(g_script, "fe_grafik.ifc")) move_native(t, &len);
        size_t ll = strlen(g_lines);
        memcpy(t + len, g_lines, ll);
        len += (u32)ll;
        memcpy((void *)(uintptr_t)buf, t, len);
        g_add_buf = buf;
        g_add_len = len - n;          /* lines are only added: len > n */
    }
    if ((g_script || g_dumpname) && getenv("RECOMP_DUMPIFC")) {
        static int k; char p[MAX_PATH]; sprintf(p, "%s\\ifc_%03d_%s.txt", getenv("RECOMP_DUMPIFC"), k++, g_script ? g_script : g_dumpname);
        FILE *f = fopen(p, "wb"); if (f) { fwrite((void *)(uintptr_t)buf, 1, n + (g_add_buf == buf ? g_add_len : 0), f); fclose(f); }
    }
}

/* CString(const char *, int) (thiscall; ret 8) */
void LIFTED ORIG(0051CBF0)(CPU *c);
void OVERRIDE(0x51cbf0) {
    if (g_add_buf && ARG(0) == g_add_buf) {
        WR32(c->esp + 8, ARG(1) + g_add_len);
        g_add_buf = 0;
    }
    ORIG(0051CBF0)(c);
}

/* settings screen constructor (thiscall screen, arg; ret 4): label and set our controls */
void LIFTED ORIG(00427780)(CPU *c);
void OVERRIDE(0x427780) {
    u32 scr = c->ecx;
    g_ctl_res[1] = g_ctl_res[2] = 0;
    memset(g_ctl_val, 0, sizeof g_ctl_val);
    ORIG(00427780)(c);
    u32 eax = c->eax;
    static char lab[3][16] = {"", "1920 x 1080", "2560 x 1440"};
    static char lsplit[] = "Widescreen split UI";
    static char lvsync[] = "V-Sync";
    u32 split = 0, vsync = 0;
    for (u32 node = RD32(scr + 0x34); node; node = RD32(node)) {
        u32 ctl = RD32(node + 4);
        if (!ctl) continue;
        u32 h = RD32(ctl + 0x14);
        if (h == H_SPLIT) split = ctl;
        else if (h == H_TSPLIT) set_text(c, ctl, lsplit);
        else if (h == H_VSYNC) vsync = ctl;
        else if (h == H_TVSYNC) set_text(c, ctl, lvsync);
        else if (h == H_R1) g_ctl_res[1] = ctl;
        else if (h == H_R2) g_ctl_res[2] = ctl;
        else if (h == H_TR1) set_text(c, ctl, lab[1]);
        else if (h == H_TR2) set_text(c, ctl, lab[2]);
        else if (h == H_TVOL) set_text(c, ctl, tx("Volume", "Lautst\xe4" "rke"));
        else if (h >= H_SND(0, 0) && h < H_SND(SND_GROUPS, 0) && (h - H_SND(0, 0)) % 16 == 0)
            set_text(c, ctl, vol_label((int)((h - H_SND(0, 0)) / 16)));
        else if (h >= H_SND(0, 0) && h < H_SND(SND_GROUPS, 0) && (h - H_SND(0, 0)) % 16 == 4)
            g_ctl_val[(h - H_SND(0, 0)) / 16] = ctl;
    }
    if (g_sound_mode) {
        g_snd_scr = scr;
        for (int g = 0; g < SND_GROUPS; g++) { g_saved_level[g] = snd_level(g); show_level(c, g); }
        set_text(c, RD32(scr + 0x70), tx("Sound effects on", "Soundeffekte an"));
    }
    hide_controls(scr);
    g_pend_split = g_disp.wide;
    set_state(c, split, g_pend_split);
    g_pend_vsync = present_vsync();
    set_state(c, vsync, g_pend_vsync);
    g_pend_res = g_res;
    for (int j = 1; j < 3; j++) set_state(c, g_ctl_res[j], 0);
    if (RD32(G_RES) == 3 && g_res && g_ctl_res[g_res]) {   /* slot 3 at one of our sizes */
        set_state(c, RD32(scr + 0x88), 0);
        set_state(c, g_ctl_res[g_res], 1);
    }
    c->eax = eax;
}

/* settings OK (handler): commit ours too */
void LIFTED ORIG(00427430)(CPU *c);
void OVERRIDE(0x427430) {
    ORIG(00427430)(c);
    if (g_sound_mode) snd_save();
    else if (g_pend_vsync != present_vsync()) present_set_vsync(g_pend_vsync);
    int res = RD32(G_RES) == 3 ? g_pend_res : g_res;
    if (g_pend_split != g_disp.wide || res != g_res) {
        g_disp.wide = g_pend_split;
        g_res = res;
        apply_layout();
    }
}

/* settings Cancel (handler): the Sound screen's levels back */
void LIFTED ORIG(00427420)(CPU *c);
void OVERRIDE(0x427420) {
    if (g_sound_mode) for (int g = 0; g < SND_GROUPS; g++) snd_set_level(g, g_saved_level[g]);
    ORIG(00427420)(c);
}

/* The game carries its UI across mode changes by the difference between the
 * old slot's size and the new one's (the strip, the panels on it, the saved
 * strip picture). Our sizes are all slot 3, so between two of them it saw no
 * change and left the UI at the old height (drawn outside a smaller frame).
 * For that one return to the game, slot 0 (640x480, used only by the intro)
 * holds the old size and is made the old slot. */
static u16 g_s0w, g_s0h;
static u32 g_s0t;

/* bar placement (thiscall S, slot; ret 4). It takes the old slot from the
 * window's width (800 -> 1, 1024 -> 2, >= 1280 -> 3) unless that is some
 * other width; it then sets the window to the new size itself. */
void LIFTED ORIG(004F1DC0)(CPU *c);
void OVERRIDE(0x4f1dc0) {
    u32 s = c->ecx, app = RD32(0x589588), wr = app ? RD32(app + 0x204) : 0;
    if (!g_resized || ARG(0) != 3 || RD32(0x591f24) != 3 || !wr || !RD32(app + 0x1fc)) { ORIG(004F1DC0)(c); return; }
    g_s0w = RD16(s + 0x16); g_s0h = RD16(s + 0x18); g_s0t = RD32(s + 0x1c);
    WR16(s + 0x16, g_old_w); WR16(s + 0x18, g_old_h); WR32(s + 0x1c, g_old_h - 600);
    WR32(0x591f24, 0);
    WR32(wr + 0xc, RD32(wr + 4) + 1);          /* no slot's width */
    ORIG(004F1DC0)(c);
    rt_log("display options: UI carried from %dx%d to %dx%d", g_old_w, g_old_h, RD16(s + 0x3a), RD16(s + 0x3c));
}

/* strip copy (thiscall S, slot; ret 4): from the saved picture, old slot
 * [0x591f24] to the new; then slot 0 gets its own size back */
void LIFTED ORIG(004F9B30)(CPU *c);
void OVERRIDE(0x4f9b30) {
    u32 s = c->ecx;
    int ours = g_resized && RD32(0x591f24) == 0;
    ORIG(004F9B30)(c);
    if (ours) { WR16(s + 0x16, g_s0w); WR16(s + 0x18, g_s0h); WR32(s + 0x1c, g_s0t); }
    g_resized = 0;
}

/* ------------------------------------------------------------ the view */
/* V = [S+0x46c]: +0/+4 view size, +0x20/+0x24 pixel position of the centre
 * tile (+0x18/+0x1c), +0x28 map clip rect (its bottom is height - 160: the
 * map fills the render size's rows), +0x38 zoom (0 closest .. 2).
 * Normal: the view is the full mode (the game redraws the strip's background
 * only while it is inside the view); its centre is the middle of the map
 * that is visible. Extra zoom: the view and clip are the visible map / g_magx. */
static int g_mag_pending;        /* magnify on the next frame */
static int g_in_modeset;

static void set_view(u32 v, int magnify) {
    if (!v || RD32(v) == 0) return;
    int W = g_disp.game_w, vis = disp_map_vis(), z = (int)RD32(v + 0x38);
    if (g_mag && z != 0) g_mag = 0;
    int on = g_mag && magnify;
    double m = on ? g_magx : 1;
    int sw = (int)(W / m), sh = (int)(vis / m);
    WR32(v + 0, on ? sw : W);
    WR32(v + 4, on ? sh : g_disp.game_h);
    WR32(v + 0x30, sw);
    WR32(v + 0x34, on ? sh : g_disp.game_h - g_disp.ui_bar);
    WR32(v + 0x20, sw / 2 - (0x16 >> z));
    WR32(v + 0x24, sh / 2 - (0xe >> z));
    g_disp.mag = (float)m;
}

/* map view setup (thiscall S, slot, ?; ret 8) */
void LIFTED ORIG(004F19B0)(CPU *c);
void OVERRIDE(0x4f19b0) {
    u32 s = c->ecx;
    ORIG(004F19B0)(c);
    u32 v = RD32(s + 0x46c);
    int game = v && g_disp.split && g_disp.vw == g_disp.game_w && g_disp.vh == g_disp.game_h;   /* the game mode is set */
    if (game && !g_in_modeset) { set_view(v, 1); return; }
    /* a mode change: the game sets up its renderer from this view next, so the
     * full one; the extra zoom comes back on the next game frame */
    if (game) set_view(v, 0);
    g_disp.mag = 1;
    g_mag_pending = g_mag;
}

/* mode set (thiscall S, slot, ?; ret 8) */
void LIFTED ORIG(004F1BE0)(CPU *c);
void OVERRIDE(0x4f1be0) {
    g_in_modeset++;
    ORIG(004F1BE0)(c);
    g_in_modeset--;
}

static void redraw(CPU *c) {           /* as the zoom buttons do */
    u32 ecx = c->ecx, a = 0x40;
    c->ecx = RD32(G_SCREEN);
    rt_guest_call(c, 0x4f6570, &a, 1);
    if (RD32(0x58b20c)) { c->ecx = RD32(0x58b20c); rt_guest_call(c, 0x4c1f40, NULL, 0); }
    c->ecx = ecx;
}

static u32 game_view(void) {           /* the in-game map view, or 0 */
    u32 s = RD32(G_SCREEN);
    if (!RD32(0x5923e4) || !s || !g_disp.split) return 0;
    return RD32(s + 0x46c);
}

/* once per frame (from the edge-scroll check) */
void ws_frame(CPU *c) {
    if (!g_mag_pending) return;
    u32 v = game_view();
    if (!v) return;
    g_mag_pending = 0;
    if (!g_mag || RD32(v + 0x38) != 0) { g_mag = 0; return; }
    set_view(v, 1);
    redraw(c);
}

/* zoom in (minimap "+"): from level 0, the extra level; nothing closer */
void LIFTED ORIG(004BC0A0)(CPU *c);
void OVERRIDE(0x4bc0a0) {
    u32 v = game_view();
    if (v && g_mag) { c->esp += 4; return; }
    if (v && RD32(v + 0x38) == 0 && !g_mag) {
        g_mag = 1;
        set_view(v, 1);
        redraw(c);
        c->esp += 4;
        return;
    }
    ORIG(004BC0A0)(c);
}

/* zoom out (minimap "-"): leave the extra level first */
void LIFTED ORIG(004BC060)(CPU *c);
void OVERRIDE(0x4bc060) {
    u32 v = game_view();
    if (v && g_mag) {
        g_mag = 0;
        set_view(v, 0);
        redraw(c);
        c->esp += 4;
        return;
    }
    ORIG(004BC060)(c);
}

/* mouse wheel (from the message pump, between frames): one zoom step per notch */
void ws_wheel(CPU *c, int delta) {
    static int acc;
    if (!game_view()) { acc = 0; return; }
    acc += delta;
    while (acc >= WHEEL_DELTA) { acc -= WHEEL_DELTA; rt_guest_call(c, 0x4bc0a0, NULL, 0); }
    while (acc <= -WHEEL_DELTA) { acc += WHEEL_DELTA; rt_guest_call(c, 0x4bc060, NULL, 0); }
}


