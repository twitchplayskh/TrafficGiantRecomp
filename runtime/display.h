/* Native display layer: the game's DirectDraw "fullscreen" is virtualised.
 *
 * The game believes it switched the display to W x H (640x480 for videos,
 * 800x600 for menus, the monitor's native size in game). In reality the
 * desktop mode never changes: the game window covers the chosen monitor and
 * the presenter scales the game's frame into an aspect-correct viewport
 * (pillar/letterbox for 4:3 screens, 1:1 for the native widescreen mode).
 * Mouse and window coordinates are translated between the two spaces. */
#pragma once
#ifdef RT_PORTABLE
#include "port/winport.h"
#else
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif
#include "rt.h"

typedef struct {
    HWND hwnd;        /* game window (from SetCooperativeLevel) */
    RECT mon;         /* target monitor, physical pixels */
    int vw, vh, vbpp; /* virtual display mode the game set */
    int active;       /* coordinate virtualisation on */
    RECT vp;          /* viewport of the virtual screen, absolute screen coords */
    /* UI scaling. The game's in-game screen is the map with a fixed-height UI
     * strip at the bottom. In the native mode the game renders at
     * game_w x game_h, where the strip is ui_bar rows; the presenter shows
     * the map rows 1:1 and the strip ui_scale times larger, which together
     * fill the monitor exactly. */
    int ui_scale, ui_bar;
    int game_w, game_h;   /* the native (split) game mode */
    int split;            /* current mode is the split one */
    int split_y;          /* first UI row in the game frame */
    int out_w, out_h;     /* size of the composed picture, in output pixels */
    /* Widescreen split UI (settings checkbox): the game mode is the monitor
     * plus ui_bar rows; the map fills the monitor and the strip, ui_w wide in
     * the extra rows, is cut at ui_cut and shown in the bottom-left and
     * bottom-right corners. */
    int wide;
    int ui_w, ui_cut;
    /* render size of the native mode (settings: 1920x1080 / 2560x1440 / the
     * monitor); 0 = the monitor's size. The presenter scales it to fit. */
    int res_w, res_h;
    int rend_w, rend_h;   /* the size in use */
    /* extra zoom level: the game's map view is mag times smaller than the
     * screen and the presenter enlarges it (1 = off) */
    float mag;
} Display;

extern Display g_disp;

void disp_init(void);                       /* pick monitor (largest, or RECOMP_MONITOR=n) */
void disp_set_mode(int w, int h, int bpp);
void disp_game_mode(int *w, int *h);
void disp_layout(void);                     /* recompute UI scale + game mode (after a layout change) */
void ws_load_settings(void);                /* widescreen.c: saved display options -> g_disp */
int  disp_map_vis(void);
void ws_wheel(CPU *c, int delta);
void ws_frame(CPU *c);                      /* once per game frame */           /* mouse wheel over the game: zoom */                    /* rows of the map visible on screen (game pixels) */         /* the native in-game mode (resolution slot 3) */
void disp_attach_window(HWND h);
void disp_real_to_virt(LONG *x, LONG *y);   /* absolute screen -> virtual screen */
void disp_virt_to_real(LONG *x, LONG *y);
int  disp_is_game_window(HWND h);
void disp_cursor_lock(void);
int present_vsync(void);            /* V-Sync on (recomp.ini [display] VSync) */
void present_set_vsync(int on);     /* set and save */
void disp_translate_msg(MSG *m);

/* sound.c: volume levels (0-100 %) for groups of sound effects */
enum { SND_MASTER, SND_INTERFACE, SND_TRAFFIC, SND_VEHICLES, SND_AMBIENCE, SND_GROUPS };
int  snd_level(int group);
void snd_set_level(int group, int level);   /* takes effect with the next sound played */
void snd_save(void);

/* presenter */
void present_frame(const void *pixels, int pitch, int w, int h, int bpp);
void present_wait_vblank(void);
