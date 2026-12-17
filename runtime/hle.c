/* Hand-written HLE for imports whose semantics must be emulated rather than
 * forwarded. Every other import gets an auto-generated pass-through thunk
 * (gen/imports.c) that marshals stdcall arguments from the guest stack and
 * translates callbacks/handles in both directions (rt_wrap / rt_unwrap). */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <commdlg.h>
#include <stdio.h>
#include "rt.h"


/* imports that take our HINSTANCE: arg-index bitmask; 0x400000 there is
 * translated to the recompiled exe's module handle (which carries the
 * original resources). */
static const struct { const char *name; u32 mask; } k_hinst[] = {
    {"LoadStringA", 1}, {"LoadMenuA", 1}, {"LoadIconA", 1}, {"LoadCursorA", 1}, {"LoadBitmapA", 1},
    {"LoadAcceleratorsA", 1}, {"LoadImageA", 1}, {"DialogBoxParamA", 1}, {"CreateDialogIndirectParamA", 1},
    {"CreateWindowExA", 1u << 10}, {"UnregisterClassA", 2}, {"FindResourceA", 1}, {"LoadResource", 1},
    {"SizeofResource", 1}, {"GetModuleFileNameA", 1}, {"SetWindowsHookExA", 4}, {"WinHelpA", 0},
};

static int hinst_mask_of(const char *n) {
    for (unsigned k = 0; k < sizeof k_hinst / sizeof k_hinst[0]; k++)
        if (!strcmp(k_hinst[k].name, n)) return (int)k_hinst[k].mask;
    return 0;
}

/* imports with guest callback parameters: arg-index bitmask */
static const struct { const char *name; u32 mask; } k_cb[] = {
    {"SetWindowsHookExA", 2}, {"CallWindowProcA", 1}, {"DialogBoxParamA", 8}, {"CreateDialogIndirectParamA", 8},
    {"SetTimer", 8}, {"GrayStringA", 4}, {"CreateThread", 4}, {"SetConsoleCtrlHandler", 1},
    {"EnumSystemLocalesA", 1}, {"EnumMetaFile", 8},
};

void hle_init(void) {
    for (int k = 0; k < g_nimports; k++) {
        g_imports[k].hinst_mask = (u32)hinst_mask_of(g_imports[k].name);
        for (unsigned j = 0; j < sizeof k_cb / sizeof k_cb[0]; j++)
            if (!strcmp(k_cb[j].name, g_imports[k].name)) g_imports[k].cb_mask = k_cb[j].mask;
    }
}

/* =============================================================== KERNEL32 */
void HLE(kernel32, GetModuleHandleA) {
    u32 name = ARG(0);
    u32 r;
    if (!name) r = GUEST_HINST;
    else {
        r = (u32)(uintptr_t)GetModuleHandleA((const char *)(uintptr_t)name);
        r = rt_unwrap(r);
    }
    HLE_RET(r, 1);
}

void HLE(kernel32, GetProcAddress) {
    u32 hmod = ARG(0), name = ARG(1);
    u32 r = 0;
    if (hmod == GUEST_HINST) r = 0;                       /* the game exports nothing */
    else if (name >> 16) {
        const char *n = (const char *)(uintptr_t)name;
        for (int k = 0; k < g_nimports; k++) {
            if (!strcmp(g_imports[k].name, n) && GetModuleHandleA(g_imports[k].dll) == (HMODULE)(uintptr_t)hmod) {
                extern u32 rt_marker_for(int);
                r = rt_marker_for(k);
                break;
            }
        }
        if (!r) r = (u32)(uintptr_t)GetProcAddress((HMODULE)(uintptr_t)hmod, n);
    } else {
        r = (u32)(uintptr_t)GetProcAddress((HMODULE)(uintptr_t)hmod, (LPCSTR)(uintptr_t)name);
    }
    HLE_RET(r, 2);
}

void HLE(kernel32, ExitProcess) {
    rt_log("ExitProcess(%u)", ARG(0));
    ExitProcess(ARG(0));
}

/* ================================================================= USER32 */
void HLE(user32, RegisterClassA) {
    WNDCLASSA wc;
    memcpy(&wc, (void *)(uintptr_t)ARG(0), sizeof wc);
    wc.lpfnWndProc = (WNDPROC)(uintptr_t)rt_wrap_cb((u32)(uintptr_t)wc.lpfnWndProc);
    if ((u32)(uintptr_t)wc.hInstance == GUEST_HINST) wc.hInstance = (HINSTANCE)(uintptr_t)rt_host_hinst();
    ATOM a = RegisterClassA(&wc);
    extern int g_trace;
    if (g_trace) rt_log("RegisterClassA(%s, proc=%p hinst=%p) -> %u err %lu", wc.lpszClassName, wc.lpfnWndProc, wc.hInstance, a, GetLastError());
    HLE_RET(a, 1);
}

void HLE(user32, GetClassInfoA) {
    HINSTANCE h = (HINSTANCE)(uintptr_t)ARG(0);
    if ((u32)(uintptr_t)h == GUEST_HINST) h = (HINSTANCE)(uintptr_t)rt_host_hinst();
    WNDCLASSA *out = (WNDCLASSA *)(uintptr_t)ARG(2);
    BOOL r = GetClassInfoA(h, (LPCSTR)(uintptr_t)ARG(1), out);
    extern int g_trace;
    if (g_trace) rt_log("GetClassInfoA(%p, %s) -> %d", h, (ARG(1) >> 16) ? (const char *)(uintptr_t)ARG(1) : "#atom", r);
    if (r) {
        out->lpfnWndProc = (WNDPROC)(uintptr_t)rt_unwrap((u32)(uintptr_t)out->lpfnWndProc);
        out->hInstance = (HINSTANCE)(uintptr_t)rt_unwrap((u32)(uintptr_t)out->hInstance);
    }
    HLE_RET(r, 3);
}

void HLE(user32, GetWindowLongA) {
    HLE_RET(rt_unwrap((u32)GetWindowLongA((HWND)(uintptr_t)ARG(0), (int)ARG(1))), 2);
}

void HLE(user32, SetWindowLongA) {
    int idx = (int)ARG(1);
    u32 v = (idx == GWL_WNDPROC || idx == 4 /* DWL_DLGPROC */) ? rt_wrap_cb(ARG(2)) : rt_wrap(ARG(2));
    HLE_RET(rt_unwrap((u32)SetWindowLongA((HWND)(uintptr_t)ARG(0), idx, (LONG)v)), 3);
}

void HLE(user32, GetClassLongA) {
    HLE_RET(rt_unwrap((u32)GetClassLongA((HWND)(uintptr_t)ARG(0), (int)ARG(1))), 2);
}

/* ================================================================ COMDLG32 */
static void ofn_call(CPU *c, BOOL (WINAPI *fn)(LPOPENFILENAMEA)) {
    OPENFILENAMEA *g = (OPENFILENAMEA *)(uintptr_t)ARG(0);
    OPENFILENAMEA o;
    DWORD sz = g->lStructSize < sizeof o ? g->lStructSize : sizeof o;
    memset(&o, 0, sizeof o);
    memcpy(&o, g, sz);
    o.lStructSize = sz;
    if ((u32)(uintptr_t)o.hInstance == GUEST_HINST) o.hInstance = (HINSTANCE)(uintptr_t)rt_host_hinst();
    if (o.lpfnHook) o.lpfnHook = (LPOFNHOOKPROC)(uintptr_t)rt_wrap_cb((u32)(uintptr_t)o.lpfnHook);
    BOOL r = fn(&o);
    g->nFilterIndex = o.nFilterIndex;
    g->nFileOffset = o.nFileOffset;
    g->nFileExtension = o.nFileExtension;
    g->Flags = o.Flags;
    HLE_RET(r, 1);
}
void HLE(comdlg32, GetOpenFileNameA) { ofn_call(c, GetOpenFileNameA); }
void HLE(comdlg32, GetSaveFileNameA) { ofn_call(c, GetSaveFileNameA); }
