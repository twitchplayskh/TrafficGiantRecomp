/* The Steam re-release's start-up wrapper (0x59a6xx) creates Direct3D 9 only to read the
 * desktop mode and the device caps before it calls the original game (0x507c27). This is
 * the small IDirect3D9 it needs: a guest object whose vtable holds native markers. */
#include "port.h"

#define RET(v, n) do { HLE_RET((v), (n)); return; } while (0)
#define D3DERR_NOTAVAILABLE 0x8876086Au

static void desktop_mode(int *w, int *h, int *hz) {
    const SDL_DisplayMode *m = SDL_GetDesktopDisplayMode(SDL_GetPrimaryDisplay());
    *w = m ? m->w : 1920; *h = m ? m->h : 1080;
    *hz = m && m->refresh_rate > 0 ? (int)(m->refresh_rate + 0.5f) : 60;
}

static u32 g_refs = 1;
PAPI(QueryInterface) { if (ARG(2)) WR32(ARG(2), 0); RET(0x80004002u, 3); }
PAPI(AddRef) { RET(++g_refs, 1); }
PAPI(Release) { RET(g_refs > 1 ? --g_refs : 0, 1); }
PAPI(RegisterSoftwareDevice) { RET(D3DERR_NOTAVAILABLE, 2); }
PAPI(GetAdapterCount) { RET(1, 1); }
PAPI(GetAdapterIdentifier) { memset(G2H(ARG(3)), 0, 1100); strcpy((char *)G2H(ARG(3)), "display"); RET(0, 4); }
PAPI(GetAdapterModeCount) { RET(0, 3); }
PAPI(EnumAdapterModes) { RET(D3DERR_NOTAVAILABLE, 5); }
PAPI(GetAdapterDisplayMode) {   /* {Width, Height, RefreshRate, Format} */
    int w, h, hz;
    desktop_mode(&w, &h, &hz);
    u32 m = ARG(2);
    WR32(m, (u32)w); WR32(m + 4, (u32)h); WR32(m + 8, (u32)hz); WR32(m + 12, 22 /* X8R8G8B8 */);
    RET(0, 3);
}
PAPI(CheckDeviceType) { RET(0, 6); }
PAPI(CheckDeviceFormat) { RET(0, 7); }
PAPI(CheckDeviceMultiSampleType) { RET(D3DERR_NOTAVAILABLE, 7); }
PAPI(CheckDepthStencilMatch) { RET(0, 6); }
PAPI(CheckDeviceFormatConversion) { RET(0, 4); }
PAPI(GetDeviceCaps) { memset(G2H(ARG(3)), 0, 304); WR32(ARG(3), ARG(2)); RET(0, 4); }
PAPI(GetAdapterMonitor) { RET(0x10001, 2); }
PAPI(CreateDevice) { if (ARG(6)) WR32(ARG(6), 0); RET(D3DERR_NOTAVAILABLE, 7); }

PAPI(Direct3DCreate9) {
    static u32 obj;
    if (!obj) {
        GuestFn vt[] = {p_QueryInterface, p_AddRef, p_Release, p_RegisterSoftwareDevice, p_GetAdapterCount,
                        p_GetAdapterIdentifier, p_GetAdapterModeCount, p_EnumAdapterModes, p_GetAdapterDisplayMode,
                        p_CheckDeviceType, p_CheckDeviceFormat, p_CheckDeviceMultiSampleType, p_CheckDepthStencilMatch,
                        p_CheckDeviceFormatConversion, p_GetDeviceCaps, p_GetAdapterMonitor, p_CreateDevice};
        u32 n = sizeof vt / sizeof vt[0], v = gstatic(4 * n);
        for (u32 k = 0; k < n; k++) WR32(v + 4 * k, rt_native_marker(vt[k]));
        obj = gstatic(16);
        WR32(obj, v);
    }
    g_refs++;
    HLE_RET(obj, 1);
}

const PortApi port_d3d9[] = {PENT(Direct3DCreate9), {NULL, NULL}};

/* the resolution table the Options screen offers: 640x480, 800x600, 1024x768 and the
 * monitor's own size (plus the UI strip's rows, as the Windows build does) */
void OVERRIDE(0x5985b0) {
    static const u32 base = 0x5b22d0;
    int mw, mh, w, h, hz;
    disp_game_mode(&mw, &mh);
    desktop_mode(&w, &h, &hz);
    const char *env = getenv("RECOMP_RES");
    if (env) { int a, b; if (sscanf(env, "%dx%d", &a, &b) == 2 && a >= 1024 && b >= 768) { mw = a; mh = b; } }
    int ent[4][3] = {{640, 480, 0}, {800, 600, 0}, {1024, 768, 0}, {mw, mh, (long long)mw * 3 != (long long)mh * 4}};
    for (int k = 0; k < 4; k++) {
        u32 e = base + 0x2c * k;
        memset(G2H(e), 0, 0x2c);
        WR32(e, ent[k][0]); WR32(e + 4, ent[k][1]); WR32(e + 8, ent[k][2]);
        snprintf((char *)G2H(e + 12), 32, "%d x %d", k == 3 ? w : ent[k][0], k == 3 ? h : ent[k][1]);
    }
    rt_log("resolution table: 640x480, 800x600, 1024x768, %dx%d", mw, mh);
    c->esp += 4;
}
