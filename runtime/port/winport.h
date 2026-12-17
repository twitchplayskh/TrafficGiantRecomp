/* The few Windows types and host calls the shared runtime files (widescreen.c, timing.c,
 * sound.c, display.h) use, for builds without windows.h. Implemented in port/host.c on top
 * of SDL3 and the C library. This is the host side only: the game's own Win32 calls go
 * through the emulated imports (port/k32.c, port/user32.c). */
#pragma once
#include <stdint.h>
#include <stddef.h>

typedef int32_t LONG;
typedef uint32_t DWORD, UINT;
typedef int BOOL;
typedef void *HWND, *HANDLE;
typedef struct { LONG left, top, right, bottom; } RECT;
typedef struct { LONG x, y; } POINT;
typedef union { struct { DWORD LowPart; LONG HighPart; }; int64_t QuadPart; } LARGE_INTEGER;
typedef struct tagMSG { HWND hwnd; UINT message; uintptr_t wParam; intptr_t lParam; DWORD time; POINT pt; } MSG;

#ifndef TRUE
#define TRUE 1
#define FALSE 0
#endif
#define MAX_PATH 260
#define WHEEL_DELTA 120

/* the host's own versions; renamed so they never meet the real KERNEL32 in a Windows build */
#define GetModuleFileNameA port_GetModuleFileNameA
#define GetPrivateProfileIntA port_GetPrivateProfileIntA
#define GetPrivateProfileStringA port_GetPrivateProfileStringA
#define WritePrivateProfileStringA port_WritePrivateProfileStringA
#define GetTickCount port_GetTickCount
#define QueryPerformanceCounter port_QueryPerformanceCounter
#define QueryPerformanceFrequency port_QueryPerformanceFrequency
#define timeGetTime port_timeGetTime
#define SetCursorPos port_SetCursorPos
#define Sleep port_Sleep
DWORD GetModuleFileNameA(void *mod, char *out, DWORD n);   /* the recompiled exe's path */
UINT GetPrivateProfileIntA(const char *sec, const char *key, int def, const char *file);
DWORD GetPrivateProfileStringA(const char *sec, const char *key, const char *def, char *out, DWORD n, const char *file);
BOOL WritePrivateProfileStringA(const char *sec, const char *key, const char *val, const char *file);
DWORD GetTickCount(void);
BOOL QueryPerformanceCounter(LARGE_INTEGER *v);
BOOL QueryPerformanceFrequency(LARGE_INTEGER *v);
DWORD timeGetTime(void);
BOOL SetCursorPos(int x, int y);
void Sleep(DWORD ms);
#define InterlockedIncrement(p) __atomic_add_fetch((p), 1, __ATOMIC_SEQ_CST)
#define InterlockedDecrement(p) __atomic_sub_fetch((p), 1, __ATOMIC_SEQ_CST)
#define InterlockedExchangeAdd(p, v) __atomic_fetch_add((p), (v), __ATOMIC_SEQ_CST)
int _stricmp(const char *a, const char *b);
static inline BOOL SetRect(RECT *r, LONG l, LONG t, LONG rr, LONG b) { r->left = l; r->top = t; r->right = rr; r->bottom = b; return 1; }
static inline BOOL OffsetRect(RECT *r, LONG dx, LONG dy) { r->left += dx; r->right += dx; r->top += dy; r->bottom += dy; return 1; }
static inline BOOL EqualRect(const RECT *a, const RECT *b) { return a->left == b->left && a->top == b->top && a->right == b->right && a->bottom == b->bottom; }
