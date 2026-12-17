#pragma once
#include "cpu.h"

typedef struct { u32 addr; GuestFn fn; u32 flags; } FEntry;
typedef struct { u32 va, vsize, chars; } SecInfo;
typedef struct {
    u32 iat;
    const char *dll;
    const char *name;
    u32 ordinal;
    GuestFn fn;          /* HLE implementation */
    u32 nargs;           /* stdcall argument count (dwords) */
    u32 stdcall;
    void *real;          /* resolved host address */
    u32 hinst_mask;      /* args that carry the guest HINSTANCE */
    u32 cb_mask;         /* args that are guest callbacks */
} ImportEntry;

extern const FEntry g_ftable[];
extern const int g_ftable_n;
extern const u32 g_owner_pairs[][2];
extern const int g_owner_n;
extern const u32 g_image_base, g_image_size, g_entry;
extern const SecInfo g_sections[];
extern const int g_nsections;
extern ImportEntry g_imports[];
extern const int g_nimports;
extern const unsigned char g_image_data[];

#define GUEST_HINST 0x00400000u
#define MAGIC_RET   0xFFFFFFF0u

/* runtime services used by HLE code */
CPU *rt_cpu(void);
GuestFn rt_lookup(u32 addr);
u32 rt_wrap(u32 v);          /* guest value -> host value (import markers only) */
u32 rt_wrap_cb(u32 v);       /* guest callback pointer -> host-callable thunk */
u32 rt_unwrap(u32 v);        /* host value  -> guest value */
u32 rt_thunk_for(u32 guest);
u32 rt_host_hinst(void);
u64 rt_native_call(void *fn, const u32 *args, int n, u32 ecx_val, u32 *popped);
u32 rt_guest_call(CPU *c, u32 target, const u32 *args, int n);
int rt_register_fn(u32 a, GuestFn f);
/* memory the game can address (on 64-bit hosts only guest memory is): */
u32 rt_galloc(u32 n);               /* zeroed, kept for the whole run */
u32 rt_gstr(const char *s);         /* a guest copy of a host string (one per host buffer, refreshed when its text changed) */
void LIFTED rt_passthrough(CPU *c, int idx, int nargs, int stdcall);
void rt_log(const char *fmt, ...);
int rt_import_index(const char *name);

#define ARG(n) RD32(c->esp + 4 + 4 * (n))
#define HLE_RET(v, n) do { c->eax = (u32)(v); c->esp += 4 + 4 * (n); } while (0)
/* Marker used by the generator to find hand-written HLE functions */
#define HLE(dll, name) LIFTED hle_##dll##_##name(CPU *c)
/* Replace a whole guest function with native code: void OVERRIDE(0x59a220) { ... }.
 * The generator turns F_<addr> into a call to it. The override must pop its
 * own return address and stdcall arguments (HLE_RET). */
#define OVERRIDE(addr) LIFTED ovr_##addr(CPU *c)
/* The original lifted body of an overridden function: ORIG(0059A220)(c) (8 upper-case hex digits). */
#define ORIG(hex8) ORIG_##hex8
