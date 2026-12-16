/* Display virtualisation + D3D11 presenter for the native DirectDraw layer.
 * See display.h for the model. The presenter uploads the game's 16-bit frame
 * as an integer texture and a pixel shader unpacks RGB565 and scales it with
 * "sharp bilinear" filtering: crisp pixels, with only a one-pixel blend at
 * texel edges for non-integer scale factors (800x600 -> 2880x2160 is 3.6x). */
#define COBJMACROS
#include <d3d11.h>
#include <dxgi1_5.h>
#include <d3dcompiler.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include "display.h"

Display g_disp;
volatile LONG g_presents;

/* ------------------------------------------------------------- monitors */
typedef struct { RECT r; char dev[32]; } MonInfo;
static MonInfo g_mons[16];
static int g_nmons;

static BOOL CALLBACK mon_cb(HMONITOR m, HDC dc, LPRECT rc, LPARAM lp) {
    (void)dc; (void)rc; (void)lp;
    MONITORINFOEXA mi;
    mi.cbSize = sizeof mi;
    if (g_nmons < 16 && GetMonitorInfoA(m, (MONITORINFO *)&mi)) {
        g_mons[g_nmons].r = mi.rcMonitor;
        lstrcpynA(g_mons[g_nmons].dev, mi.szDevice, 32);
        g_nmons++;
    }
    return TRUE;
}

void disp_init(void) {
    /* physical pixels everywhere: without this Windows would hand us a
     * DPI-scaled (e.g. 2560x1440) view of a 4K monitor and blur the output */
    typedef BOOL(WINAPI * SetCtx)(HANDLE);
    SetCtx set = (SetCtx)(void *)GetProcAddress(GetModuleHandleA("user32.dll"), "SetProcessDpiAwarenessContext");
    if (!set || !set((HANDLE)(intptr_t)-4 /* PER_MONITOR_AWARE_V2 */)) SetProcessDPIAware();

    g_nmons = 0;
    EnumDisplayMonitors(NULL, NULL, mon_cb, 0);
    int pick = -1;
    const char *want = getenv("RECOMP_MONITOR");      /* e.g. RECOMP_MONITOR=2 -> \\.\DISPLAY2 */
    for (int k = 0; want && k < g_nmons; k++) {
        const char *d = strstr(g_mons[k].dev, "DISPLAY");
        if (d && atoi(d + 7) == atoi(want)) pick = k;
    }
    if (pick < 0) {                                    /* default: the largest monitor */
        long best = -1;
        for (int k = 0; k < g_nmons; k++) {
            long a = (long)(g_mons[k].r.right - g_mons[k].r.left) * (g_mons[k].r.bottom - g_mons[k].r.top);
            if (a > best) { best = a; pick = k; }
        }
    }
    if (pick < 0) { SetRect(&g_disp.mon, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN)); }
    else g_disp.mon = g_mons[pick].r;
    int mw = g_disp.mon.right - g_disp.mon.left, mh = g_disp.mon.bottom - g_disp.mon.top;
    g_disp.mag = 1;
    ws_load_settings();
    disp_layout();
    disp_set_mode(g_disp.mon.right - g_disp.mon.left, g_disp.mon.bottom - g_disp.mon.top, 16);
    g_disp.active = 0;
    rt_log("display: %d monitor(s), using %s %ldx%ld at %ld,%ld; game %dx%d, UI scale %d", g_nmons,
           pick >= 0 ? g_mons[pick].dev : "?", g_disp.mon.right - g_disp.mon.left, g_disp.mon.bottom - g_disp.mon.top,
           g_disp.mon.left, g_disp.mon.top, g_disp.game_w, g_disp.game_h, g_disp.ui_scale);
}

/* UI scale and the native game mode, from the monitor size and the layout. */
void disp_layout(void) {
    int mw = g_disp.mon.right - g_disp.mon.left, mh = g_disp.mon.bottom - g_disp.mon.top;
    /* render size: the chosen resolution (if it fits the monitor), else the monitor's */
    if (g_disp.res_w > 0 && g_disp.res_h > 0 && g_disp.res_w <= mw && g_disp.res_h <= mh) { mw = g_disp.res_w; mh = g_disp.res_h; }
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

void disp_attach_window(HWND h) {
    if (!h) return;
    g_disp.hwnd = h;
    g_disp.active = 1;
    LONG st = GetWindowLongA(h, GWL_STYLE), ex = GetWindowLongA(h, GWL_EXSTYLE);
    st = (st & ~(WS_CAPTION | WS_THICKFRAME | WS_BORDER | WS_DLGFRAME | WS_SYSMENU | WS_MAXIMIZEBOX | WS_MINIMIZEBOX)) | WS_POPUP | WS_VISIBLE;
    ex &= ~(WS_EX_CLIENTEDGE | WS_EX_WINDOWEDGE | WS_EX_DLGMODALFRAME | WS_EX_STATICEDGE);
    SetWindowLongA(h, GWL_STYLE, st);
    SetWindowLongA(h, GWL_EXSTYLE, ex);
    SetWindowPos(h, HWND_TOP, g_disp.mon.left, g_disp.mon.top, g_disp.mon.right - g_disp.mon.left,
                 g_disp.mon.bottom - g_disp.mon.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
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

void disp_translate_msg(MSG *m) {
    if (!disp_is_game_window(m->hwnd)) return;
    LONG px = m->pt.x, py = m->pt.y;
    disp_real_to_virt(&px, &py);
    m->pt.x = px; m->pt.y = py;
    UINT k = m->message;
    if (k >= WM_MOUSEFIRST && k <= 0x20E) {
        LONG x = (short)LOWORD(m->lParam), y = (short)HIWORD(m->lParam);
        if (k != WM_MOUSEWHEEL && k != 0x20E) {            /* client coords -> screen */
            POINT o = {0, 0};
            ClientToScreen(m->hwnd, &o);
            x += o.x; y += o.y;
        }
        disp_real_to_virt(&x, &y);                         /* virtual client == virtual screen */
        m->lParam = MAKELPARAM((WORD)(short)x, (WORD)(short)y);
    }
}

/* ------------------------------------------------------------ presenter */
static const char k_hlsl[] =
    "cbuffer P : register(b0) { float2 src; float2 scale; float2 org; uint fmt; uint pad; };\n"
    "Texture2D<uint> T : register(t0);\n"
    "struct V { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
    "V vs_main(uint id : SV_VertexID) {\n"
    "  V o; float2 t = float2((id << 1) & 2, id & 2);\n"
    "  o.uv = t; o.pos = float4(t * float2(2, -2) + float2(-1, 1), 0, 1); return o; }\n"
    "float3 texel(int2 p) {\n"
    "  p = clamp(p, int2(org), int2(org + src) - 1);\n"
    "  uint v = T.Load(int3(p, 0));\n"
    "  if (fmt == 16) return float3((v >> 11) & 31, (v >> 5) & 63, v & 31) / float3(31, 63, 31);\n"
    "  return float3((v >> 16) & 255, (v >> 8) & 255, v & 255) / 255.0; }\n"
    "float4 ps_main(V i) : SV_Target {\n"
    "  float2 t = org + i.uv * src;\n"
    "  float2 tf = floor(t), d = (t - tf) - 0.5;\n"
    "  float2 region = 0.5 - 0.5 / scale;\n"
    "  float2 f = (d - clamp(d, -region, region)) * scale + 0.5;\n"
    "  float2 p = tf + f - 0.5;\n"
    "  float2 fl = floor(p), w = p - fl; int2 i0 = int2(fl);\n"
    "  float3 a = lerp(texel(i0), texel(i0 + int2(1, 0)), w.x);\n"
    "  float3 b = lerp(texel(i0 + int2(0, 1)), texel(i0 + int2(1, 1)), w.x);\n"
    "  return float4(lerp(a, b, w.y), 1); }\n";

typedef struct { float src[2], scale[2], org[2]; UINT fmt, pad; } Consts;

static ID3D11Device *g_dev;
static ID3D11DeviceContext *g_ctx;
static IDXGISwapChain1 *g_sc;
static ID3D11RenderTargetView *g_rtv;
static ID3D11Texture2D *g_tex;
static ID3D11ShaderResourceView *g_srv;
static ID3D11VertexShader *g_vs;
static ID3D11PixelShader *g_ps;
static ID3D11Buffer *g_cb;
static IDXGIOutput *g_out;
static UINT g_sc_flags;           /* DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING when the system has it */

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
static HWND g_sc_hwnd;
static int g_tex_w, g_tex_h, g_tex_bpp, g_sc_w, g_sc_h;
static int g_d3d_failed;
static CRITICAL_SECTION g_plock;
static int g_plock_init;

typedef HRESULT(WINAPI *PFN_Compile)(LPCVOID, SIZE_T, LPCSTR, const D3D_SHADER_MACRO *, ID3DInclude *, LPCSTR, LPCSTR, UINT,
                                     UINT, ID3DBlob **, ID3DBlob **);

static ID3DBlob *compile(PFN_Compile fn, const char *entry, const char *target) {
    ID3DBlob *code = NULL, *err = NULL;
    HRESULT hr = fn(k_hlsl, sizeof k_hlsl - 1, "present", NULL, NULL, entry, target, 0, 0, &code, &err);
    if (FAILED(hr)) {
        rt_log("present: shader %s failed %08lX %s", entry, hr, err ? (const char *)ID3D10Blob_GetBufferPointer(err) : "");
        return NULL;
    }
    if (err) ID3D10Blob_Release(err);
    return code;
}

static void release_targets(void) {
    if (g_rtv) { ID3D11RenderTargetView_Release(g_rtv); g_rtv = NULL; }
}

static int make_rtv(void) {
    ID3D11Texture2D *bb = NULL;
    if (FAILED(IDXGISwapChain1_GetBuffer(g_sc, 0, &IID_ID3D11Texture2D, (void **)&bb))) return 0;
    HRESULT hr = ID3D11Device_CreateRenderTargetView(g_dev, (ID3D11Resource *)bb, NULL, &g_rtv);
    ID3D11Texture2D_Release(bb);
    return SUCCEEDED(hr);
}

static int d3d_init(HWND hwnd, int w, int h) {
    D3D_FEATURE_LEVEL fl[] = {D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0};
    HRESULT hr = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, D3D11_CREATE_DEVICE_BGRA_SUPPORT, fl, 3,
                                   D3D11_SDK_VERSION, &g_dev, NULL, &g_ctx);
    if (FAILED(hr)) { rt_log("present: D3D11CreateDevice failed %08lX", hr); return 0; }
    IDXGIDevice *dxdev = NULL; IDXGIAdapter *ad = NULL; IDXGIFactory2 *fac = NULL;
    ID3D11Device_QueryInterface(g_dev, &IID_IDXGIDevice, (void **)&dxdev);
    IDXGIDevice_GetAdapter(dxdev, &ad);
    IDXGIAdapter_GetParent(ad, &IID_IDXGIFactory2, (void **)&fac);
    if (!fac) { rt_log("present: no IDXGIFactory2"); return 0; }
    DXGI_SWAP_CHAIN_DESC1 sd;
    memset(&sd, 0, sizeof sd);
    sd.Width = w; sd.Height = h;
    sd.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    sd.SampleDesc.Count = 1;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.BufferCount = 2;
    sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    sd.Scaling = DXGI_SCALING_STRETCH;
    sd.AlphaMode = DXGI_ALPHA_MODE_IGNORE;
    IDXGIFactory5 *f5 = NULL;
    BOOL tear = FALSE;
    if (SUCCEEDED(IDXGIFactory2_QueryInterface(fac, &IID_IDXGIFactory5, (void **)&f5)) && f5) {
        if (FAILED(IDXGIFactory5_CheckFeatureSupport(f5, DXGI_FEATURE_PRESENT_ALLOW_TEARING, &tear, sizeof tear))) tear = FALSE;
        IDXGIFactory5_Release(f5);
    }
    g_sc_flags = tear ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0;
    sd.Flags = g_sc_flags;
    hr = IDXGIFactory2_CreateSwapChainForHwnd(fac, (IUnknown *)g_dev, hwnd, &sd, NULL, NULL, &g_sc);
    if (FAILED(hr)) {
        sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL;  /* pre-Windows 10 fallback */
        sd.Flags = g_sc_flags = 0;
        hr = IDXGIFactory2_CreateSwapChainForHwnd(fac, (IUnknown *)g_dev, hwnd, &sd, NULL, NULL, &g_sc);
    }
    if (FAILED(hr)) { rt_log("present: CreateSwapChainForHwnd failed %08lX", hr); return 0; }
    rt_log("present: tearing (V-Sync off) %ssupported", g_sc_flags ? "" : "not ");
    IDXGIFactory2_MakeWindowAssociation(fac, hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    IDXGIAdapter_EnumOutputs(ad, 0, &g_out);
    IDXGIFactory2_Release(fac); IDXGIAdapter_Release(ad); IDXGIDevice_Release(dxdev);
    if (!make_rtv()) return 0;

    HMODULE dc = LoadLibraryA("d3dcompiler_47.dll");
    PFN_Compile comp = dc ? (PFN_Compile)(void *)GetProcAddress(dc, "D3DCompile") : NULL;
    if (!comp) { rt_log("present: d3dcompiler_47.dll unavailable"); return 0; }
    ID3DBlob *vsb = compile(comp, "vs_main", "vs_4_0"), *psb = compile(comp, "ps_main", "ps_4_0");
    if (!vsb || !psb) return 0;
    ID3D11Device_CreateVertexShader(g_dev, ID3D10Blob_GetBufferPointer(vsb), ID3D10Blob_GetBufferSize(vsb), NULL, &g_vs);
    ID3D11Device_CreatePixelShader(g_dev, ID3D10Blob_GetBufferPointer(psb), ID3D10Blob_GetBufferSize(psb), NULL, &g_ps);
    ID3D10Blob_Release(vsb); ID3D10Blob_Release(psb);
    D3D11_BUFFER_DESC bd = {sizeof(Consts), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
    ID3D11Device_CreateBuffer(g_dev, &bd, NULL, &g_cb);
    g_sc_hwnd = hwnd; g_sc_w = w; g_sc_h = h;
    rt_log("present: D3D11 swap chain %dx%d ready", w, h);
    return g_vs && g_ps && g_cb;
}

static int ensure_texture(int w, int h, int bpp) {
    if (g_tex && g_tex_w == w && g_tex_h == h && g_tex_bpp == bpp) return 1;
    if (g_srv) { ID3D11ShaderResourceView_Release(g_srv); g_srv = NULL; }
    if (g_tex) { ID3D11Texture2D_Release(g_tex); g_tex = NULL; }
    D3D11_TEXTURE2D_DESC td;
    memset(&td, 0, sizeof td);
    td.Width = w; td.Height = h; td.MipLevels = 1; td.ArraySize = 1;
    td.Format = bpp == 16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DYNAMIC;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    if (FAILED(ID3D11Device_CreateTexture2D(g_dev, &td, NULL, &g_tex))) return 0;
    if (FAILED(ID3D11Device_CreateShaderResourceView(g_dev, (ID3D11Resource *)g_tex, NULL, &g_srv))) return 0;
    g_tex_w = w; g_tex_h = h; g_tex_bpp = bpp;
    return 1;
}

static void present_gdi(HWND hwnd, const void *pixels, int pitch, int w, int h, int bpp, RECT vp) {
    struct { BITMAPINFOHEADER h; DWORD masks[3]; } bi;
    memset(&bi, 0, sizeof bi);
    bi.h.biSize = sizeof bi.h; bi.h.biWidth = pitch / (bpp / 8); bi.h.biHeight = -h; bi.h.biPlanes = 1;
    bi.h.biBitCount = (WORD)bpp; bi.h.biCompression = bpp == 16 ? BI_BITFIELDS : BI_RGB;
    bi.masks[0] = 0xF800; bi.masks[1] = 0x07E0; bi.masks[2] = 0x001F;
    HDC dc = GetDC(hwnd);
    RECT cr; GetClientRect(hwnd, &cr);
    HBRUSH bl = (HBRUSH)GetStockObject(BLACK_BRUSH);
    RECT r;
    SetRect(&r, 0, 0, vp.left, cr.bottom); FillRect(dc, &r, bl);
    SetRect(&r, vp.right, 0, cr.right, cr.bottom); FillRect(dc, &r, bl);
    SetRect(&r, 0, 0, cr.right, vp.top); FillRect(dc, &r, bl);
    SetRect(&r, 0, vp.bottom, cr.right, cr.bottom); FillRect(dc, &r, bl);
    SetStretchBltMode(dc, COLORONCOLOR);
    StretchDIBits(dc, vp.left, vp.top, vp.right - vp.left, vp.bottom - vp.top, 0, 0, w, h, pixels, (BITMAPINFO *)&bi,
                  DIB_RGB_COLORS, SRCCOPY);
    ReleaseDC(hwnd, dc);
}

/* draw texture rect (sx, sy, sw, sh) into the client-space rect (dx, dy, dw, dh) */
static void draw_region(int bpp, int sx, int sy, int sw, int sh, float dx, float dy, float dw, float dh) {
    if (sw <= 0 || sh <= 0 || dw <= 0 || dh <= 0) return;
    Consts k;
    memset(&k, 0, sizeof k);
    k.src[0] = (float)sw; k.src[1] = (float)sh;
    k.org[0] = (float)sx; k.org[1] = (float)sy;
    k.scale[0] = dw / sw; k.scale[1] = dh / sh;
    if (k.scale[0] < 1) k.scale[0] = 1;
    if (k.scale[1] < 1) k.scale[1] = 1;
    k.fmt = bpp;
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)g_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        memcpy(m.pData, &k, sizeof k);
        ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)g_cb, 0);
    }
    D3D11_VIEWPORT v = {dx, dy, dw, dh, 0, 1};
    ID3D11DeviceContext_RSSetViewports(g_ctx, 1, &v);
    ID3D11DeviceContext_Draw(g_ctx, 3, 0);
}

void present_frame(const void *pixels, int pitch, int w, int h, int bpp) {
    HWND hwnd = g_disp.hwnd;
    if (!hwnd || !pixels || w <= 0 || h <= 0 || (bpp != 16 && bpp != 32)) return;
    if (!g_plock_init) { InitializeCriticalSection(&g_plock); g_plock_init = 1; }
    EnterCriticalSection(&g_plock);
    RECT cr;
    GetClientRect(hwnd, &cr);
    int cw = cr.right, ch = cr.bottom;
    if (cw <= 0 || ch <= 0) { LeaveCriticalSection(&g_plock); return; }   /* minimised */
    /* viewport in client coordinates: aspect-correct fit of the frame */
    POINT o = {0, 0};
    ClientToScreen(hwnd, &o);
    RECT vp = g_disp.vp;
    if (w != g_disp.vw || h != g_disp.vh) {              /* frame of another size: fit it on its own */
        Display save = g_disp;
        disp_set_mode(w, h, bpp);
        vp = g_disp.vp;
        g_disp = save;
    }
    OffsetRect(&vp, -o.x, -o.y);

    if (!g_dev && !g_d3d_failed && !d3d_init(hwnd, cw, ch)) g_d3d_failed = 1;
    if (g_d3d_failed) { present_gdi(hwnd, pixels, pitch, w, h, bpp, vp); LeaveCriticalSection(&g_plock); return; }

    if (cw != g_sc_w || ch != g_sc_h) {
        release_targets();
        IDXGISwapChain1_ResizeBuffers(g_sc, 0, cw, ch, DXGI_FORMAT_UNKNOWN, g_sc_flags);
        make_rtv();
        g_sc_w = cw; g_sc_h = ch;
    }
    if (!ensure_texture(w, h, bpp)) { LeaveCriticalSection(&g_plock); return; }
    D3D11_MAPPED_SUBRESOURCE m;
    if (SUCCEEDED(ID3D11DeviceContext_Map(g_ctx, (ID3D11Resource *)g_tex, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
        size_t row = (size_t)w * (bpp / 8);
        for (int y = 0; y < h; y++)
            memcpy((char *)m.pData + (size_t)y * m.RowPitch, (const char *)pixels + (size_t)y * pitch, row);
        ID3D11DeviceContext_Unmap(g_ctx, (ID3D11Resource *)g_tex, 0);
    }
    static const float black[4] = {0, 0, 0, 1};
    ID3D11DeviceContext_OMSetRenderTargets(g_ctx, 1, &g_rtv, NULL);
    ID3D11DeviceContext_ClearRenderTargetView(g_ctx, g_rtv, black);
    ID3D11DeviceContext_IASetPrimitiveTopology(g_ctx, D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D11DeviceContext_IASetInputLayout(g_ctx, NULL);
    ID3D11DeviceContext_VSSetShader(g_ctx, g_vs, NULL, 0);
    ID3D11DeviceContext_PSSetShader(g_ctx, g_ps, NULL, 0);
    ID3D11DeviceContext_PSSetConstantBuffers(g_ctx, 0, 1, &g_cb);
    ID3D11DeviceContext_PSSetShaderResources(g_ctx, 0, 1, &g_srv);
    float vx = (float)vp.left, vy = (float)vp.top, vw = (float)(vp.right - vp.left), vh = (float)(vp.bottom - vp.top);
    static int raw = -1;
    if (raw < 0) raw = getenv("RECOMP_RAWFRAME") != NULL;      /* debug: the game's frame as is */
    if (raw) draw_region(bpp, 0, 0, w, h, vx, vy, vw, vh);
    else if (g_disp.split && !g_disp.wide && w == g_disp.vw && h == g_disp.vh) {
        /* map rows 1:1, UI strip (the rows below the map) ui_scale times larger under them */
        int sc = g_disp.ui_scale, sy = g_disp.split_y, b = g_disp.ui_bar, ty = g_disp.out_h - b * sc;
        float ys = vh / g_disp.out_h;
        draw_region(bpp, 0, 0, (int)(w / g_disp.mag), (int)(ty / g_disp.mag), vx, vy, vw, ty * ys);
        draw_region(bpp, 0, sy, w / sc, b, vx, vy + ty * ys, vw, b * sc * ys);
    } else if (g_disp.split && g_disp.wide && w == g_disp.vw && h == g_disp.vh) {
        /* map 1:1 over the whole screen, the strip (rows below it) cut in two
         * and drawn ui_scale times larger over its bottom-left/right corners */
        int s = g_disp.ui_scale, sy = g_disp.split_y, b = g_disp.ui_bar, cut = g_disp.ui_cut, rw = g_disp.ui_w - cut;
        float xs = vw / g_disp.out_w, ys = vh / g_disp.out_h, ty = (float)(g_disp.out_h - b * s);
        draw_region(bpp, 0, 0, (int)(w / g_disp.mag), (int)(sy / g_disp.mag), vx, vy, vw, sy * ys);
        draw_region(bpp, 0, sy, cut, b, vx, vy + ty * ys, cut * s * xs, b * s * ys);
        draw_region(bpp, cut, sy, rw, b, vx + (g_disp.out_w - rw * s) * xs, vy + ty * ys, rw * s * xs, b * s * ys);
    } else
        draw_region(bpp, 0, 0, w, h, vx, vy, vw, vh);
    int vs = present_vsync();
    HRESULT hr = IDXGISwapChain1_Present(g_sc, vs ? 1 : 0, !vs && g_sc_flags ? DXGI_PRESENT_ALLOW_TEARING : 0);
    g_presents++;
    if (FAILED(hr)) rt_log("present: Present failed %08lX", hr);
    LeaveCriticalSection(&g_plock);
}

void present_wait_vblank(void) {
    if (!present_vsync()) Sleep(0);       /* V-Sync off: no waiting for the refresh */
    else if (g_out) IDXGIOutput_WaitForVBlank(g_out);
    else Sleep(1);
}
