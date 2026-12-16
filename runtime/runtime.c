/* Recompiled-program runtime: image loader, dispatch, host<->guest bridges,
 * guest SEH plumbing and diagnostics. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include "rt.h"

static GuestFn *g_fmap;              /* direct map: guest address -> lifted fn */
static u8 *g_finterior;              /* 1 if the entry is an interior (landing) entry */
static u32 g_mark_base;              /* marker region for import entry points */
#define MARK_STRIDE 16u
static u8 *g_thunk_base;             /* executable host->guest thunks */
static u32 g_thunk_n, g_thunk_cap = 65536;
static u32 *g_thunk_target;
static u32 *g_thunk_of;              /* guest address -> thunk index + 1 */
static CRITICAL_SECTION g_thunk_lock;
static HMODULE g_host_hinst;
static FILE *g_log;
static __thread CPU *t_cpu;
/* perf counters (RECOMP_STATS=1) */
volatile LONG st_api, st_cb, st_lazy, st_icall, st_native, st_land;

extern void rt_h2g_entry(void);

/* ------------------------------------------------------------- logging */
void rt_log(const char *fmt, ...) {
    if (!g_log) {
        char p[MAX_PATH];
        DWORD n = GetModuleFileNameA(NULL, p, MAX_PATH);
        while (n && p[n - 1] != '\\' && p[n - 1] != '/') n--;
        strcpy(p + n, getenv("RECOMP_CHILD") ? "recomp.log" : "recomp_parent.log");
        g_log = fopen(p, "w");
        if (!g_log) g_log = stderr;
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
}

void LIFTED rt_trap(CPU *c, u32 addr, const char *why) {
    char buf[512];
    snprintf(buf, sizeof buf, "Recompiled code trap at %08X: %s\n"
             "eax=%08X ecx=%08X edx=%08X ebx=%08X\nesp=%08X ebp=%08X esi=%08X edi=%08X\nret=%08X",
             addr, why, c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi, RD32(c->esp));
    rt_log("%s", buf);
    ClipCursor(NULL);
    if (!getenv("RECOMP_NOBOX")) MessageBoxA(NULL, buf, "trafficgiant recomp", MB_ICONERROR);
    ExitProcess(3);
}

/* ------------------------------------------------------ CPU per thread */
CPU *rt_cpu(void) {
    CPU *c = t_cpu;
    if (c) return c;
    c = _aligned_malloc(sizeof(CPU), 64);
    memset(c, 0, sizeof *c);
    const u32 stack_size = 4u << 20;
    u8 *stk = VirtualAlloc(NULL, stack_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    c->stack_lo = (u32)(uintptr_t)stk;
    c->stack_hi = c->stack_lo + stack_size;
    c->esp = c->stack_hi - 64;
    c->fcw = 0x27F;              /* MSVC default: 53-bit precision, all masked */
    c->ftw = 0xFFFF;
    c->mxcsr = 0x1F80;
    c->eflags = 0x202;
    /* fake TEB: copy the real one so PEB/TLS pointers stay valid, then
     * redirect the SEH chain and stack bounds to the guest stack */
    u8 *teb = VirtualAlloc(NULL, 0x2000, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    memcpy(teb, (void *)NtCurrentTeb(), 0x1000);
    c->fs_base = (u32)(uintptr_t)teb;
    WR32(c->fs_base + 0x00, 0xFFFFFFFFu);
    WR32(c->fs_base + 0x04, c->stack_hi);
    WR32(c->fs_base + 0x08, c->stack_lo);
    WR32(c->fs_base + 0x18, c->fs_base);
    t_cpu = c;
    return c;
}

/* ----------------------------------------------------------- lookup */
/* Make native code callable at an otherwise unused guest address (e.g. as a
 * handler pointer stored in a guest object). Returns 0 if the address is taken. */
int rt_register_fn(u32 a, GuestFn f) {
    u32 o = a - g_image_base;
    if (!g_fmap || o >= g_image_size || g_fmap[o]) return 0;
    g_fmap[o] = f;
    return 1;
}

GuestFn rt_lookup(u32 a) {
    u32 o = a - g_image_base;
    if (o >= g_image_size) return NULL;
    return g_fmap[o];
}

static int import_of_marker(u32 t) {
    u32 o = t - g_mark_base;
    if (o < (u32)g_nimports * MARK_STRIDE && o % MARK_STRIDE == 0) return (int)(o / MARK_STRIDE);
    return -1;
}

static int is_thunk(u32 t) {
    u32 o = t - (u32)(uintptr_t)g_thunk_base;
    return o < g_thunk_n * 16u && o % 16u == 0;
}

int rt_import_index(const char *name) {
    for (int k = 0; k < g_nimports; k++)
        if (!strcmp(g_imports[k].name, name)) return k;
    return -1;
}

u32 rt_marker_for(int k) { return g_mark_base + MARK_STRIDE * (u32)k; }

u32 rt_host_hinst(void) { return (u32)(uintptr_t)g_host_hinst; }

/* ------------------------------------------------ host -> guest thunks */
u32 rt_thunk_for(u32 guest) {
    u32 slot = guest - g_image_base;
    if (slot < g_image_size && g_thunk_of[slot]) return (u32)(uintptr_t)(g_thunk_base + 16 * (g_thunk_of[slot] - 1));
    EnterCriticalSection(&g_thunk_lock);
    if (slot < g_image_size && g_thunk_of[slot]) { LeaveCriticalSection(&g_thunk_lock); return (u32)(uintptr_t)(g_thunk_base + 16 * (g_thunk_of[slot] - 1)); }
    if (g_thunk_n >= g_thunk_cap) rt_trap(rt_cpu(), guest, "out of callback thunks");
    u8 *p = g_thunk_base + 16 * g_thunk_n;
    p[0] = 0xB8; memcpy(p + 1, &guest, 4);                       /* mov eax, guest */
    s32 rel = (s32)((u8 *)rt_h2g_entry - (p + 10));
    p[5] = 0xE9; memcpy(p + 6, &rel, 4);                         /* jmp rt_h2g_entry */
    g_thunk_target[g_thunk_n] = guest;
    if (slot < g_image_size) g_thunk_of[slot] = g_thunk_n + 1;
    g_thunk_n++;
    LeaveCriticalSection(&g_thunk_lock);
    return (u32)(uintptr_t)p;
}

u32 rt_wrap_cb(u32 v) {
    if (v - g_image_base < g_image_size && rt_lookup(v)) return rt_thunk_for(v);
    return rt_wrap(v);
}

u32 rt_wrap(u32 v) {
    int k = import_of_marker(v);
    if (k >= 0) return (u32)(uintptr_t)g_imports[k].real;
    if (v == GUEST_HINST) return v;
    return v;
}

u32 rt_unwrap(u32 v) {
    if (is_thunk(v)) return g_thunk_target[(v - (u32)(uintptr_t)g_thunk_base) / 16];
    if (v == (u32)(uintptr_t)g_host_hinst && v) return GUEST_HINST;
    return v;
}

extern int g_trace;
/* Called from rt_h2g_entry (bridge.S) when host code invokes a guest callback. */
u64 rt_guest_callback(u32 guest, const u32 *hostargs, u32 *popped) {
    CPU *c = rt_cpu();
    InterlockedIncrement(&st_cb);
    if (g_trace) rt_log("callback %08X(%08X, %08X, %08X, %08X)", guest, hostargs[0], hostargs[1], hostargs[2], hostargs[3]);
    u32 save[8];
    memcpy(save, &c->eax, sizeof save);
    u32 df = c->df;
    LandingRec *landing = c->landing;
    u32 sp = (c->esp - 256) & ~15u;
    sp -= 64;
    memcpy((void *)(uintptr_t)sp, hostargs, 64);
    sp -= 4;
    WR32(sp, MAGIC_RET);
    c->esp = sp;
    c->df = 0;
    rt_call_indirect(c, guest);
    u32 p = c->esp - (sp + 4);
    if (g_trace) rt_log("callback %08X done eax=%08X popped=%u esp=%08X ebp=%08X sp=%08X", guest, c->eax, p, c->esp, c->ebp, sp);
    if (p > 64) p = 0;
    *popped = p;
    u64 r = ((u64)c->edx << 32) | c->eax;
    memcpy(&c->eax, save, sizeof save);
    c->df = df;
    c->landing = landing;
    return r;
}

/* Call guest code from HLE code (cdecl/stdcall agnostic). */
u32 rt_guest_call(CPU *c, u32 target, const u32 *args, int n) {
    u32 save[8];
    memcpy(save, &c->eax, sizeof save);
    u32 sp = c->esp;
    for (int k = n - 1; k >= 0; k--) { sp -= 4; WR32(sp, args[k]); }
    sp -= 4;
    WR32(sp, MAGIC_RET);
    c->esp = sp;
    rt_call_indirect(c, target);
    u32 r = c->eax;
    memcpy(&c->eax, save, sizeof save);
    return r;
}

/* ---------------------------------------------------- guest -> host */
static void native_tail(CPU *c, void *fn, int is_call) {
    u32 args[24];
    for (int k = 0; k < 24; k++) args[k] = rt_wrap(RD32(c->esp + 4 + 4 * k));
    u32 popped = 0;
    u64 r = rt_native_call(fn, args, 24, c->ecx, &popped);
    if (popped > 96) popped = 0;
    c->eax = rt_unwrap((u32)r);
    c->edx = (u32)(r >> 32);
    c->esp += 4 + popped;
    (void)is_call;
}

int g_trace;
static const char *g_tracef;   /* RECOMP_TRACEAPI=Name1,Name2: trace only these imports */
void LIFTED rt_passthrough(CPU *c, int idx, int nargs, int stdcall) {
    ImportEntry *e = &g_imports[idx];
    st_api++;
    int tr = g_trace;
    if (g_tracef && e->name) {
        const char *p = strstr(g_tracef, e->name);
        size_t n = strlen(e->name);
        if (p && (p == g_tracef || p[-1] == ',') && (p[n] == ',' || !p[n])) tr = 1;
    }
    if (tr) rt_log("API %s(%08X, %08X, %08X, %08X, %08X, %08X, %08X, %08X) ret=%08X", e->name, RD32(c->esp + 4), RD32(c->esp + 8), RD32(c->esp + 12), RD32(c->esp + 16), RD32(c->esp + 20), RD32(c->esp + 24), RD32(c->esp + 28), RD32(c->esp + 32), RD32(c->esp));
    u32 args[32];
    if (nargs > 32) nargs = 32;
    for (int k = 0; k < nargs; k++) {
        u32 v = RD32(c->esp + 4 + 4 * k);
        args[k] = ((e->hinst_mask >> k) & 1) && v == GUEST_HINST ? (u32)(uintptr_t)g_host_hinst : ((e->cb_mask >> k) & 1) ? rt_wrap_cb(v) : rt_wrap(v);
    }
    u64 r = rt_native_call(e->real, args, nargs, c->ecx, NULL);
    c->eax = rt_unwrap((u32)r);
    c->edx = (u32)(r >> 32);
    c->esp += 4 + (stdcall ? 4u * nargs : 0);
    if (tr) rt_log("  -> %08X (err %lu)", c->eax, GetLastError());
}

int g_tracew;
static u32 g_wseen[4096][2]; static int g_nwseen;
void LIFTED rt_call_indirect(CPU *c, u32 t) {
    st_icall++;
    if (g_tracew && t >= 0x598000 && t < 0x5B1000) {
        u32 ret = RD32(c->esp);
        if (ret < 0x598000) {   /* call from game code into wrapper */
            int seen = 0;
            for (int k = 0; k < g_nwseen; k++) if (g_wseen[k][0] == t && g_wseen[k][1] == ret) { seen = 1; break; }
            if (!seen && g_nwseen < 4096) {
                g_wseen[g_nwseen][0] = t; g_wseen[g_nwseen][1] = ret; g_nwseen++;
                u32 obj = RD32(c->esp + 4), vt = obj ? RD32(obj) : 0, slot = 0xFFFF;
                if (vt) for (u32 k = 0; k < 64; k++) if (RD32(vt + 4 * k) == t) { slot = k; break; }
                rt_log("WCALL %08X from %08X this=%08X vtbl=%08X slot=%u args %08X %08X %08X %08X", t, ret, obj, vt, slot,
                       RD32(c->esp + 8), RD32(c->esp + 12), RD32(c->esp + 16), RD32(c->esp + 20));
            }
        }
    }
    GuestFn f = rt_lookup(t);
    if (f) { f(c); return; }
    int k = import_of_marker(t);
    if (k >= 0) { if (g_trace) rt_log("API* %s via pointer", g_imports[k].name); g_imports[k].fn(c); return; }
    if (is_thunk(t)) { rt_call_indirect(c, rt_unwrap(t)); return; }
    if (t - g_image_base < g_image_size) {
        char why[64];
        snprintf(why, sizeof why, "call to unlifted guest code %08X", t);
        rt_trap(c, t, why);
    }
    if (t == 0) rt_trap(c, RD32(c->esp), "call to NULL");
    st_native++;
    if (g_trace) rt_log("native call %08X ret=%08X", t, RD32(c->esp));
    native_tail(c, (void *)(uintptr_t)t, 1);
}

/* Non-local jumps: exception continuations land in the frame that owns them. */
static int owns(u32 func, u32 t) {
    int lo = 0, hi = g_owner_n - 1;
    while (lo <= hi) {
        int m = (lo + hi) / 2;
        if (g_owner_pairs[m][0] < t) lo = m + 1;
        else if (g_owner_pairs[m][0] > t) hi = m - 1;
        else {
            int a = m, b = m;
            while (a > 0 && g_owner_pairs[a - 1][0] == t) a--;
            while (b + 1 < g_owner_n && g_owner_pairs[b + 1][0] == t) b++;
            for (int k = a; k <= b; k++) if (g_owner_pairs[k][1] == func) return 1;
            return 0;
        }
    }
    return 0;
}

void LIFTED rt_jump_indirect(CPU *c, u32 t) {
    GuestFn f = rt_lookup(t);
    if (f) {
        if (g_finterior[t - g_image_base]) {
            for (LandingRec *r = c->landing; r; r = r->prev) {
                if (r->entry_esp >= c->esp && owns(r->func, t)) {
                    if (g_trace) rt_log("landing: jump %08X -> frame of %08X (entry esp %08X, esp %08X)", t, r->func, r->entry_esp, c->esp);
                    st_land++;
                    c->land_target = t;
                    c->landing = r;
                    __builtin_longjmp(r->jb, 1);
                }
            }
        }
        f(c);
        return;
    }
    int k = import_of_marker(t);
    if (k >= 0) { g_imports[k].fn(c); return; }
    if (is_thunk(t)) { rt_jump_indirect(c, rt_unwrap(t)); return; }
    if (t - g_image_base < g_image_size) {
        char why[64];
        snprintf(why, sizeof why, "jump to unlifted guest code %08X", t);
        rt_trap(c, t, why);
    }
    native_tail(c, (void *)(uintptr_t)t, 0);
}

void LIFTED rt_land_resume(CPU *c) {
    GuestFn f = rt_lookup(c->land_target);
    f(c);
}

/* ------------------------------------------------------------ misc ops */
void rt_cpuid(u32 *a, u32 *b, u32 *c_, u32 *d) {
    u32 leaf = *a, sub = *c_;
    u32 r[4];
    __asm__ volatile("cpuid" : "=a"(r[0]), "=b"(r[1]), "=c"(r[2]), "=d"(r[3]) : "a"(leaf), "c"(sub));
    if (leaf == 0 && r[0] > 7) r[0] = 7;
    if (leaf == 1) {
        /* advertise only what the translator implements: x87, MMX regs, SSE, SSE2,
         * SSE3, SSSE3, SSE4.1, SSE4.2; no AVX/OSXSAVE/FMA */
        r[2] &= (1u << 0) | (1u << 9) | (1u << 19) | (1u << 20) | (1u << 23);
    }
    if (leaf == 7) { r[1] &= (1u << 9); r[2] = 0; r[3] = 0; }
    *a = r[0]; *b = r[1]; *c_ = r[2]; *d = r[3];
}

void LIFTED rt_int(CPU *c, u32 addr, u32 vec) {
    if (vec == 0x29) { rt_log("__fastfail(%u) at %08X", c->ecx, addr); ExitProcess(0xC0000409); }
    if (vec == 3) return;
    char why[48];
    snprintf(why, sizeof why, "int 0x%x", vec);
    rt_trap(c, addr, why);
}

double rt_ld80(u32 a) {
    u64 m = RD64(a);
    u16 se = RD16(a + 8);
    int e = se & 0x7FFF;
    double v;
    if (e == 0 && m == 0) v = 0.0;
    else if (e == 0x7FFF) v = (m << 1) ? NAN : INFINITY;
    else v = ldexp((double)m, e - 16383 - 63);
    return (se & 0x8000) ? -v : v;
}

void rt_st80(u32 a, double v) {
    u16 se = signbit(v) ? 0x8000 : 0;
    v = fabs(v);
    u64 m = 0;
    if (v == 0) {}
    else if (isinf(v)) { se |= 0x7FFF; m = 0x8000000000000000ull; }
    else if (v != v) { se |= 0x7FFF; m = 0xC000000000000000ull; }
    else { int e; double f = frexp(v, &e); m = (u64)ldexp(f, 64); se |= (u16)(e - 1 + 16383); }
    WR64(a, m);
    WR16(a + 8, se);
}

void rt_fbstp(u32 a, double v) {
    long long x = llrint(v);
    int neg = x < 0;
    if (neg) x = -x;
    for (int k = 0; k < 9; k++) { int lo = x % 10; x /= 10; int hi = x % 10; x /= 10; WR8(a + k, lo | hi << 4); }
    WR8(a + 9, neg ? 0x80 : 0);
}

void rt_fnsave(CPU *c, u32 a) {
    WR32(a, c->fcw); WR32(a + 4, fstsw(c)); WR32(a + 8, c->ftw);
    for (int k = 12; k < 28; k += 4) WR32(a + k, 0);
    for (int k = 0; k < 8; k++) rt_st80(a + 28 + 10 * k, ST(k));
    c->fcw = 0x37F; c->fsw = 0; c->top = 0; c->ftw = 0xFFFF;
}

void rt_frstor(CPU *c, u32 a) {
    c->fcw = RD16(a); c->fsw = RD16(a + 4); c->top = (c->fsw >> 11) & 7; c->ftw = RD16(a + 8);
    for (int k = 0; k < 8; k++) ST(k) = rt_ld80(a + 28 + 10 * k);
}

/* ------------------------------------------------------------- crashes */
static volatile LONG g_lazy_binds;
static int cmp_host(const void *a, const void *b) {
    u32 x = ((const u32 *)a)[0], y = ((const u32 *)b)[0];
    return x < y ? -1 : x > y;
}
/* host PC -> guest function that contains it (diagnostics only) */
static u32 guest_of_host_pc(u32 pc) {
    static u32 (*tab)[2];
    if (!tab) {
        tab = malloc(sizeof *tab * g_ftable_n);
        for (int k = 0; k < g_ftable_n; k++) { tab[k][0] = (u32)(uintptr_t)g_ftable[k].fn; tab[k][1] = g_ftable[k].addr; }
        qsort(tab, g_ftable_n, sizeof *tab, cmp_host);
    }
    int lo = 0, hi = g_ftable_n - 1, best = -1;
    while (lo <= hi) { int m = (lo + hi) / 2; if (tab[m][0] <= pc) { best = m; lo = m + 1; } else hi = m - 1; }
    return best >= 0 && pc - tab[best][0] < 0x40000 ? tab[best][1] : 0;
}
static LONG CALLBACK veh(EXCEPTION_POINTERS *ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    /* Lazy callback binding: host code (COM runtimes, DirectShow, user32...)
     * called a guest function pointer directly. The guest image is mapped
     * non-executable, so this is a DEP fault at the guest address with a normal
     * call frame on the stack; resume in the host->guest thunk instead. */
    if (code == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->ExceptionInformation[0] == 8) {
        u32 a = (u32)ep->ContextRecord->Eip;
        if (a - g_image_base < g_image_size && rt_lookup(a)) {
            if (g_trace || InterlockedIncrement(&g_lazy_binds) <= 16)
                rt_log("lazy bind: host called guest %08X (from host ret %08X)", a, *(u32 *)(uintptr_t)ep->ContextRecord->Esp);
            InterlockedIncrement(&st_lazy);
            ep->ContextRecord->Eip = rt_thunk_for(a);
            return EXCEPTION_CONTINUE_EXECUTION;
        }
    }
    if (code == DBG_PRINTEXCEPTION_C || code == 0x406D1388 /* thread name */ || code == 0xE06D7363)
        return EXCEPTION_CONTINUE_SEARCH;
    if (code < 0xC0000000u) return EXCEPTION_CONTINUE_SEARCH;
    CPU *c = t_cpu;
    rt_log("host exception %08lX at %p [in guest fn %08X] (addr %p) guest esp=%08X eax=%08X ecx=%08X ret=%08X",
           code, ep->ExceptionRecord->ExceptionAddress, guest_of_host_pc((u32)(uintptr_t)ep->ExceptionRecord->ExceptionAddress),
           (void *)ep->ExceptionRecord->ExceptionInformation[1],
           c ? c->esp : 0, c ? c->eax : 0, c ? c->ecx : 0, c ? RD32(c->esp) : 0);
    {   /* host return addresses on the stack, as guest functions */
        u8 *base = (u8 *)GetModuleHandleA(NULL);
        IMAGE_NT_HEADERS *nt = (IMAGE_NT_HEADERS *)(base + ((IMAGE_DOS_HEADER *)base)->e_lfanew);
        u32 lo = (u32)(uintptr_t)base, hi = lo + nt->OptionalHeader.SizeOfImage;
        u32 *sp = (u32 *)(uintptr_t)ep->ContextRecord->Esp;
        char buf[512]; int n = 0;
        for (int k = 0; k < 256 && n < 480; k++) {
            u32 v = sp[k];
            if (v >= lo && v < hi && guest_of_host_pc(v)) n += snprintf(buf + n, sizeof buf - n, " %08X(%08X)", guest_of_host_pc(v), v - lo);
        }
        rt_log("  host stack:%s", n ? buf : " -");
    }
    ClipCursor(NULL);   /* never leave the mouse locked behind a crash */
    return EXCEPTION_CONTINUE_SEARCH;
}

/* ------------------------------------------------------------- loader */
/* The process heap usually lands on 0x400000 once ntdll initialises, so the
 * guest range is reserved from a parent process while we are still suspended. */
static void relaunch_with_reservation(void) {
    char path[MAX_PATH];
    GetModuleFileNameA(NULL, path, sizeof path);
    SetEnvironmentVariableA("RECOMP_CHILD", "1");
    STARTUPINFOA si = {sizeof si};
    PROCESS_INFORMATION pi;
    if (!CreateProcessA(path, GetCommandLineA(), NULL, NULL, TRUE, CREATE_SUSPENDED, NULL, NULL, &si, &pi)) {
        rt_log("relaunch failed: %lu", GetLastError());
        ExitProcess(2);
    }
    void *p = VirtualAllocEx(pi.hProcess, (void *)(uintptr_t)g_image_base, g_image_size, MEM_RESERVE, PAGE_READWRITE);
    if (!p) rt_log("parent: reservation in child failed: %lu", GetLastError());
    ResumeThread(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    ExitProcess(code);
}

static void load_image(void) {
    void *p = VirtualAlloc((void *)(uintptr_t)g_image_base, g_image_size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
    if (!p) p = VirtualAlloc((void *)(uintptr_t)g_image_base, g_image_size, MEM_COMMIT, PAGE_READWRITE);
    if (p != (void *)(uintptr_t)g_image_base) {
        if (!getenv("RECOMP_CHILD")) relaunch_with_reservation();
        char msg[128];
        snprintf(msg, sizeof msg, "guest image range %08X-%08X is not free (err %lu)", g_image_base, g_image_base + g_image_size, GetLastError());
        rt_log("%s", msg);
        if (!getenv("RECOMP_NOBOX")) MessageBoxA(NULL, msg, "trafficgiant recomp", MB_ICONERROR);
        ExitProcess(2);
    }
    memcpy(p, g_image_data, g_image_size);
    /* Guest code is never executed natively: keep everything non-executable so
     * a stray native jump into guest code faults loudly. */
}

static void init_imports(void) {
    g_mark_base = (u32)(uintptr_t)VirtualAlloc(NULL, 0x10000, MEM_RESERVE, PAGE_NOACCESS);
    for (int k = 0; k < g_nimports; k++) {
        ImportEntry *e = &g_imports[k];
        HMODULE h = LoadLibraryA(e->dll);
        if (h) e->real = e->ordinal ? (void *)GetProcAddress(h, (LPCSTR)(uintptr_t)e->ordinal)
                                    : (void *)GetProcAddress(h, e->name);
        if (!e->real) rt_log("warning: could not resolve %s!%s", e->dll, e->name);
        WR32(e->iat, g_mark_base + MARK_STRIDE * (u32)k);
    }
}

static void init_tables(void) {
    g_fmap = calloc(g_image_size, sizeof(GuestFn));
    g_finterior = calloc(g_image_size, 1);
    for (int k = 0; k < g_ftable_n; k++) {
        g_fmap[g_ftable[k].addr - g_image_base] = g_ftable[k].fn;
        g_finterior[g_ftable[k].addr - g_image_base] = (u8)g_ftable[k].flags;
    }
    InitializeCriticalSection(&g_thunk_lock);
    g_thunk_base = VirtualAlloc(NULL, g_thunk_cap * 16, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE);
    g_thunk_target = calloc(g_thunk_cap, sizeof(u32));
    g_thunk_of = calloc(g_image_size, sizeof(u32));
}

void hle_init(void);
void disp_init(void);

extern volatile LONG g_presents, g_steps, g_simticks, g_scrollpx, g_scrollcalls, g_scrollsteps;
static DWORD WINAPI stats_thread(void *p) {
    (void)p;
    LONG a0 = 0, b0 = 0, l0 = 0, i0 = 0, n0 = 0, d0 = 0, f0 = 0, s0 = 0, t0 = 0, x0 = 0, y0 = 0, z0 = 0;
    for (;;) {
        Sleep(1000);
        LONG a = st_api, b = st_cb, l = st_lazy, i = st_icall, n = st_native, d = st_land;
        LONG f = g_presents, s = g_steps, t = g_simticks, x = g_scrollpx, y = g_scrollcalls, z = g_scrollsteps;
        rt_log("stats/s: api=%ld callbacks=%ld lazy_binds(VEH)=%ld icalls=%ld native=%ld landings=%ld presents=%ld"
               " steps=%ld simticks=%ld scroll_px=%ld scroll_calls=%ld scroll_steps=%ld",
               a - a0, b - b0, l - l0, i - i0, n - n0, d - d0, f - f0, s - s0, t - t0, x - x0, y - y0, z - z0);
        a0 = a; b0 = b; l0 = l; i0 = i; n0 = n; d0 = d; f0 = f; s0 = s; t0 = t; x0 = x; y0 = y; z0 = z;
    }
    return 0;
}

/* ------------------------------------------------------------- game folder */
/* The game reads its data relative to the working folder. Started any other way
 * than from the game folder (a double-click on the exe in build\ or game\), it
 * would crash loading its first file, so the folder is found here: recomp.ini
 * [paths] GameDir (the launcher writes it), the exe's own folder, then Traffic
 * Giant in each Steam library. The folder found is kept in recomp.ini. */
static int is_game_dir(const char *d) {
    char p[MAX_PATH + 32];
    snprintf(p, sizeof p, "%s\\trafficgiant.exe", d);
    if (GetFileAttributesA(p) == INVALID_FILE_ATTRIBUTES) return 0;
    snprintf(p, sizeof p, "%s\\Libs", d);
    DWORD a = GetFileAttributesA(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

static int steam_lib_game(const char *lib, char *out) {
    char p[MAX_PATH + 64], dir[MAX_PATH] = "Traffic Giant";
    snprintf(p, sizeof p, "%s\\steamapps\\appmanifest_672710.acf", lib);
    FILE *f = fopen(p, "r");
    if (f) {   /* "installdir"  "Traffic Giant" */
        char line[512];
        while (fgets(line, sizeof line, f)) {
            char *k = strstr(line, "\"installdir\"");
            if (!k) continue;
            char *a = strchr(k + 12, '"'), *b = a ? strchr(a + 1, '"') : NULL;
            if (a && b && b - a - 1 < MAX_PATH) { memcpy(dir, a + 1, b - a - 1); dir[b - a - 1] = 0; }
            break;
        }
        fclose(f);
    }
    snprintf(out, MAX_PATH, "%s\\steamapps\\common\\%s", lib, dir);
    for (char *q = out; *q; q++) if (*q == '/') *q = '\\';
    return is_game_dir(out);
}

static int steam_find_game(char *out) {
    char steam[MAX_PATH]; DWORD n = sizeof steam;
    if (RegGetValueA(HKEY_CURRENT_USER, "Software\\Valve\\Steam", "SteamPath", RRF_RT_REG_SZ, NULL, steam, &n) != ERROR_SUCCESS) {
        n = sizeof steam;
        if (RegGetValueA(HKEY_LOCAL_MACHINE, "SOFTWARE\\WOW6432Node\\Valve\\Steam", "InstallPath", RRF_RT_REG_SZ, NULL, steam, &n) != ERROR_SUCCESS)
            return 0;
    }
    if (steam_lib_game(steam, out)) return 1;
    char p[MAX_PATH + 64];
    snprintf(p, sizeof p, "%s\\steamapps\\libraryfolders.vdf", steam);
    FILE *f = fopen(p, "r");
    if (!f) return 0;
    char line[1024]; int ok = 0;
    while (!ok && fgets(line, sizeof line, f)) {   /* "path"  "E:\\steam" */
        char *k = strstr(line, "\"path\"");
        if (!k) continue;
        char *a = strchr(k + 6, '"'), *b = a ? strrchr(a + 1, '"') : NULL;
        if (!a || !b || b <= a + 1) continue;
        char lib[MAX_PATH]; int m = 0;
        for (char *q = a + 1; q < b && m < MAX_PATH - 1; q++) {
            if (q[0] == '\\' && q[1] == '\\') q++;
            lib[m++] = *q;
        }
        lib[m] = 0;
        ok = steam_lib_game(lib, out);
    }
    fclose(f);
    return ok;
}

static void find_game_dir(void) {
    char cwd[MAX_PATH], ini[MAX_PATH], d[MAX_PATH];
    GetCurrentDirectoryA(sizeof cwd, cwd);
    if (is_game_dir(cwd)) return;
    DWORD n = GetModuleFileNameA(NULL, ini, MAX_PATH);
    while (n && ini[n - 1] != '\\' && ini[n - 1] != '/') n--;
    ini[n] = 0;
    char exedir[MAX_PATH];
    snprintf(exedir, sizeof exedir, "%.*s", n ? (int)n - 1 : 0, ini);
    strcat(ini, "recomp.ini");
    int ok = GetPrivateProfileStringA("paths", "GameDir", "", d, sizeof d, ini) && is_game_dir(d);
    if (!ok && is_game_dir(exedir)) { strcpy(d, exedir); ok = 1; }
    if (!ok) ok = steam_find_game(d);
    if (ok) {
        SetCurrentDirectoryA(d);
        WritePrivateProfileStringA("paths", "GameDir", d, ini);
        rt_log("game folder: %s (started in %s)", d, cwd);
        return;
    }
    rt_log("game folder: not found (started in %s)", cwd);
    if (!getenv("RECOMP_NOBOX"))
        MessageBoxA(NULL, "The Traffic Giant game folder was not found.\n\n"
                    "Start the game with \"Traffic Giant Recomp.exe\" (the launcher), "
                    "or set GameDir under [paths] in recomp.ini next to this exe.",
                    "Traffic Giant Recomp", MB_ICONERROR);
    ExitProcess(4);
}

int main(void) {
    g_host_hinst = GetModuleHandleA(NULL);
    find_game_dir();   /* before anything else: a child process started for the memory reservation inherits it */
    disp_init();
    g_trace = getenv("RECOMP_TRACE") != NULL;
    g_tracew = getenv("RECOMP_TRACEW") != NULL;
    g_tracef = getenv("RECOMP_TRACEAPI");
    AddVectoredExceptionHandler(1, veh);
    load_image();
    init_tables();
    init_imports();
    hle_init();
    if (getenv("RECOMP_STATS")) CreateThread(NULL, 0, stats_thread, NULL, 0, NULL);
    CPU *c = rt_cpu();
    rt_log("recomp: image %08X+%X, %d functions, %d imports, entry %08X", g_image_base, g_image_size, g_ftable_n, g_nimports, g_entry);
    c->esp -= 4;
    WR32(c->esp, MAGIC_RET);
    rt_call_indirect(c, g_entry);
    rt_log("guest entry returned eax=%08X", c->eax);
    ClipCursor(NULL);
    ExitProcess(c->eax);
}
