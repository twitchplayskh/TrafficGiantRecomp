/* The portable runtime (64-bit hosts: macOS on Apple Silicon, x86-64 Windows for testing).
 * Instead of passing the game's Win32 calls to Windows, it implements them here in C on
 * guest memory, on top of SDL3. See docs/PORTING.md. */
#pragma once
#include "winport.h"
#include "rt.h"
#include "display.h"
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- guest memory map */
#define GM_NULL_END  0x00010000u   /* never mapped: NULL dereferences fault */
#define GM_HEAP_LO   0x10000000u   /* guest heaps (HeapAlloc, GlobalAlloc, rt_galloc...) */
#define GM_HEAP_HI   0xB0000000u
#define GM_VIRT_LO   0xB0000000u   /* VirtualAlloc */
#define GM_VIRT_HI   0xC8000000u
#define GM_STACK_LO  0xC8000000u   /* thread stacks, 4 MB each */
#define GM_STACK_SZ  0x00400000u
#define GM_TEB_LO    0xCC000000u   /* thread environment blocks, 8 KB each */
#define GM_STATIC_LO 0xCD000000u   /* small runtime-owned data (strings, structs), never freed */
#define GM_STATIC_HI 0xD0000000u
#define GM_MARK_IMP  0xF0000000u   /* import entry points: 16 bytes apart, never dereferenced */
#define GM_MARK_NAT  0xF1000000u   /* native functions given to the game (vtables, callbacks) */
#define GM_MARK_NAT_N 0x10000u

void gmem_init(void);
void gmem_commit(u32 a, u32 n);                 /* make [a, a+n) usable (no-op where lazy) */
u32  gheap_alloc(u32 n, int zero);
void gheap_free(u32 a);
u32  gheap_size(u32 a);
u32  gheap_realloc(u32 a, u32 n);
int  gheap_owns(u32 a);
u32  gvirt_alloc(u32 n);
u32  gstatic(u32 n);                            /* zeroed, 16-aligned, kept for the run */
u32  rt_native_marker(GuestFn f);               /* a new guest address that runs f */
#define GSTR(a) ((const char *)GP(a))
#define GW(a)   ((u16 *)GP(a))

/* ---------------------------------------------------------------- handles */
enum { H_FREE, H_FILE, H_EVENT, H_THREAD, H_FIND, H_MAPPING, H_HEAP, H_STD, H_MODULE, H_KEY };
u32   h_new(int type, void *obj);
void *h_get(u32 h, int type);
int   h_type(u32 h);
void  h_close(u32 h);
#define INVALID_HANDLE 0xFFFFFFFFu

/* ---------------------------------------------------------------- paths
 * The game sees its folder as C:\TrafficGiant. Guest paths (absolute or relative to the
 * current directory) map to the host game folder, matched case-insensitively. */
#define VDIR "C:\\TrafficGiant"
extern char g_game_dir[1024];                   /* host path of the game folder */
extern char g_vcwd[MAX_PATH];                   /* the game's current directory (guest form) */
int  path_to_host(const char *guest, char *out, size_t n);   /* 0 if outside the game folder */
void path_full(const char *guest, char *out, size_t n);      /* absolute guest form */
FILE *host_fopen_ci(const char *host, const char *mode);

/* ---------------------------------------------------------------- threads */
u32  *t_lasterr(void);
#define SETERR(e) (*t_lasterr() = (e))

/* ---------------------------------------------------------------- imports
 * Each module lists the imports it implements. The functions read their arguments with
 * ARG(n) and return with HLE_RET(value, number of stdcall arguments). */
typedef struct { const char *name; GuestFn fn; } PortApi;
#define PAPI(name) static void LIFTED p_##name(CPU *c)
#define PENT(name) {#name, p_##name}
extern const PortApi port_k32[], port_user32[], port_misc[];
extern const PortApi port_d3d9[];
extern const PortApi port_dsound[];

/* image resources (PE resource directory of the guest image) */
u32 res_find(u32 name, u32 type);               /* -> resource data entry address, 0 if none */
u32 res_data(u32 entry, u32 *size);

void port_trap(const char *fmt, ...);
