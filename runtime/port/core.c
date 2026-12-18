/* Portable runtime core: guest memory, heap, handles, dispatch, threads' CPU state, start-up. */
#include "port.h"
#include <stdarg.h>
#include <setjmp.h>
void *pal_reserve(void *want, uint64_t size);
int pal_commit(void *p, uint64_t size);
void pal_release(void *p, uint64_t size);
void *pal_reserve_aligned(uint64_t size, uint64_t align);
void pal_crash_handler(void (*fn)(const char *what, uintptr_t addr));

static SDL_TLSID t_cpu_id;

/* ================================================================ logging, traps */
static FILE *g_log;
void rt_log(const char *fmt, ...) {
    static SDL_Mutex *m;
    if (!m) m = SDL_CreateMutex();
    SDL_LockMutex(m);
    if (!g_log) {
        char p[MAX_PATH + 32];
        GetModuleFileNameA(NULL, p, MAX_PATH);
        char *s = strrchr(p, '/'), *b = strrchr(p, '\\');
        if (b > s) s = b;
        strcpy(s ? s + 1 : p, "recomp.log");
        g_log = fopen(p, "w");
        if (!g_log) g_log = stderr;
    }
    va_list ap;
    va_start(ap, fmt);
    vfprintf(g_log, fmt, ap);
    va_end(ap);
    fputc('\n', g_log);
    fflush(g_log);
    SDL_UnlockMutex(m);
}

void port_trap(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    rt_log("%s", buf);
    if (!getenv("RECOMP_NOBOX")) SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Traffic Giant Recomp", buf, NULL);
    _Exit(3);
}

void LIFTED rt_trap(CPU *c, u32 addr, const char *why) {
    port_trap("Recompiled code trap at %08X: %s\neax=%08X ecx=%08X edx=%08X ebx=%08X\n"
              "esp=%08X ebp=%08X esi=%08X edi=%08X\nret=%08X",
              addr, why, c->eax, c->ecx, c->edx, c->ebx, c->esp, c->ebp, c->esi, c->edi, RD32(c->esp));
}

/* ================================================================ guest memory */
uintptr_t g_guest_base;

/* The guest's 4 GB, on a 4 GB boundary (so a host pointer's low 32 bits are its guest address):
 * first the addresses that are usually free, then wherever the OS likes. */
void gmem_init(void) {
    const uint64_t G4 = 0x100000000ull;
    static const uintptr_t pref[] = { 0x1000000000ull, 0x7000000000ull, 0x20000000000ull };
    for (unsigned i = 0; !getenv("RECOMP_ANYBASE") && i < sizeof pref / sizeof *pref; i++) {   /* the env: tests the fallback */
        void *p = pal_reserve((void *)pref[i], G4);
        if (p == (void *)pref[i]) { g_guest_base = pref[i]; return; }
        if (p) pal_release(p, G4);
    }
    void *p = pal_reserve_aligned(G4, G4);
    if (!p) port_trap("Could not reserve the game's 4 GB of memory.");
    g_guest_base = (uintptr_t)p;
}

void gmem_commit(u32 a, u32 n) {
    if (!n) return;
    u32 lo = a & ~0xFFFFu;
    u64 hi = ((u64)a + n + 0xFFFFu) & ~0xFFFFull;
    if (!pal_commit(G2H(lo), hi - lo)) port_trap("Out of memory (committing %08X+%X).", lo, (u32)(hi - lo));
}

/* ---- the heap: power-of-two size classes, 16-byte header {size, magic}. Simple and
 * thread-safe; the game frees little and its CRT keeps its own small-block heap. */
#define HDR 16u
#define MAGIC 0x48454150u
static SDL_Mutex *g_heap_lock;
static u32 g_heap_top = GM_HEAP_LO, g_heap_committed = GM_HEAP_LO;
static u32 g_free[33];             /* free list per class (block size 2^k) */
static int cls_of(u32 n) { int k = 5; while (k < 32 && (1u << k) < n + HDR) k++; return k; }

u32 gheap_alloc(u32 n, int zero) {
    int k = cls_of(n);
    if (k >= 32) return 0;
    SDL_LockMutex(g_heap_lock);
    u32 b = g_free[k];
    if (b) g_free[k] = RD32(b + 8);
    else {
        u32 sz = 1u << k;
        u32 a = (g_heap_top + sz - 1) & ~(sz < 4096 ? 15u : 4095u);
        if ((u64)a + sz > GM_HEAP_HI) { SDL_UnlockMutex(g_heap_lock); return 0; }
        g_heap_top = a + sz;
        if (g_heap_top > g_heap_committed) {
            u32 to = (g_heap_top + 0xFFFFFFu) & ~0xFFFFFFu;    /* in 16 MB steps */
            if (to > GM_HEAP_HI || to < g_heap_top) to = GM_HEAP_HI;
            gmem_commit(g_heap_committed, to - g_heap_committed);
            g_heap_committed = to;
        }
        b = a;
    }
    SDL_UnlockMutex(g_heap_lock);
    WR32(b, n); WR32(b + 4, MAGIC); WR32(b + 8, (u32)k); WR32(b + 12, 0);
    if (zero) memset(G2H(b + HDR), 0, n);
    return b + HDR;
}

int gheap_owns(u32 a) { return a >= GM_HEAP_LO + HDR && a < g_heap_top && RD32(a - HDR + 4) == MAGIC; }
u32 gheap_size(u32 a) { return gheap_owns(a) ? RD32(a - HDR) : 0; }

void gheap_free(u32 a) {
    if (!gheap_owns(a)) return;
    u32 b = a - HDR, k = RD32(b + 8);
    WR32(b + 4, 0);
    SDL_LockMutex(g_heap_lock);
    WR32(b + 8, g_free[k]);
    g_free[k] = b;
    SDL_UnlockMutex(g_heap_lock);
}

u32 gheap_realloc(u32 a, u32 n) {
    if (!a) return gheap_alloc(n, 0);
    if (!gheap_owns(a)) return 0;
    u32 b = a - HDR, old = RD32(b);
    if ((u32)cls_of(n) == RD32(b + 8)) { WR32(b, n); return a; }
    u32 r = gheap_alloc(n, 0);
    if (r) { memcpy(G2H(r), G2H(a), old < n ? old : n); gheap_free(a); }
    return r;
}

static u32 g_virt_top = GM_VIRT_LO;
u32 gvirt_alloc(u32 n) {
    n = (n + 0xFFFFu) & ~0xFFFFu;
    SDL_LockMutex(g_heap_lock);
    u32 a = g_virt_top;
    if ((u64)a + n > GM_VIRT_HI) a = 0; else g_virt_top += n;
    SDL_UnlockMutex(g_heap_lock);
    if (a) gmem_commit(a, n);
    return a;
}

static u32 g_static_top = GM_STATIC_LO;
u32 gstatic(u32 n) {
    SDL_LockMutex(g_heap_lock);
    u32 a = g_static_top;
    g_static_top = (g_static_top + n + 15) & ~15u;
    if (g_static_top > GM_STATIC_HI) port_trap("out of runtime static memory");
    SDL_UnlockMutex(g_heap_lock);
    return a;
}

u32 rt_galloc(u32 n) { return gheap_alloc(n ? n : 1, 1); }

/* a guest copy of a host string: one per host buffer, refreshed when its text changed */
u32 rt_gstr(const char *s) {
    if (!s) return 0;
    static struct { const char *h; u32 g, cap; } tab[256];
    static int n;
    size_t len = strlen(s) + 1;
    for (int k = 0; k < n; k++)
        if (tab[k].h == s) {
            if (len <= tab[k].cap) { if (strcmp(GSTR(tab[k].g), s)) memcpy(G2H(tab[k].g), s, len); return tab[k].g; }
            tab[k].cap = (u32)len + 32; tab[k].g = gstatic(tab[k].cap);
            memcpy(G2H(tab[k].g), s, len);
            return tab[k].g;
        }
    u32 cap = (u32)len + 32, g = gstatic(cap);
    memcpy(G2H(g), s, len);
    if (n < 256) { tab[n].h = s; tab[n].g = g; tab[n].cap = cap; n++; }
    return g;
}

/* ================================================================ handles */
typedef struct { int type; void *obj; } HSlot;
static HSlot g_h[4096];
static SDL_Mutex *g_h_lock;
#define H_BASE 0x1000u
u32 h_new(int type, void *obj) {
    SDL_LockMutex(g_h_lock);
    for (u32 k = 1; k < 4096; k++)
        if (!g_h[k].type) { g_h[k].type = type; g_h[k].obj = obj; SDL_UnlockMutex(g_h_lock); return H_BASE + 4 * k; }
    SDL_UnlockMutex(g_h_lock);
    return 0;
}
static HSlot *slot(u32 h) { u32 k = (h - H_BASE) / 4; return (h >= H_BASE && (h & 3) == 0 && k < 4096) ? &g_h[k] : NULL; }
void *h_get(u32 h, int type) { HSlot *s = slot(h); return s && s->type == type ? s->obj : NULL; }
int h_type(u32 h) { HSlot *s = slot(h); return s ? s->type : H_FREE; }
void h_close(u32 h) { HSlot *s = slot(h); if (s) { s->type = H_FREE; s->obj = NULL; } }

/* ================================================================ dispatch */
static GuestFn *g_fmap;              /* guest address in the image -> lifted function */
static u8 *g_finterior;
static GuestFn g_nat[GM_MARK_NAT_N]; /* GM_MARK_NAT + 16 * k -> native function */
static u32 g_nnat;
static GuestFn *g_impfn;             /* import index -> implementation */

int rt_register_fn(u32 a, GuestFn f) {
    u32 o = a - g_image_base;
    if (o < g_image_size) { if (g_fmap[o]) return 0; g_fmap[o] = f; return 1; }
    o = a - GM_MARK_NAT;
    if (o < GM_MARK_NAT_N * 16u && !(o & 15)) { g_nat[o / 16] = f; return 1; }
    return 0;
}

u32 rt_native_marker(GuestFn f) {
    u32 k = __atomic_fetch_add(&g_nnat, 1, __ATOMIC_SEQ_CST);
    if (k >= GM_MARK_NAT_N) port_trap("out of native markers");
    g_nat[k] = f;
    return GM_MARK_NAT + 16 * k;
}

GuestFn rt_lookup(u32 a) {
    u32 o = a - g_image_base;
    if (o < g_image_size) return g_fmap[o];
    o = a - GM_MARK_NAT;
    if (o < GM_MARK_NAT_N * 16u && !(o & 15)) return g_nat[o / 16];
    return NULL;
}

static int import_of_marker(u32 t) {
    u32 o = t - GM_MARK_IMP;
    return o < (u32)g_nimports * 16u && !(o & 15) ? (int)(o / 16) : -1;
}
u32 rt_marker_for(int k) { return GM_MARK_IMP + 16u * (u32)k; }
int rt_import_index(const char *name) {
    for (int k = 0; k < g_nimports; k++) if (!strcmp(g_imports[k].name, name)) return k;
    return -1;
}

/* unused on 64-bit hosts: nothing is handed to host code by value */
u32 rt_wrap(u32 v) { return v; }
u32 rt_wrap_cb(u32 v) { return v; }
u32 rt_unwrap(u32 v) { return v; }
u32 rt_host_hinst(void) { return GUEST_HINST; }

int g_trace;
/* RECOMP_SAMPLE: once a second, the last API call each thread made (where a hang or a slow loop is) */
static volatile int g_last_idx = -1;
static volatile u32 g_last_ret, g_ncalls;
uintptr_t pal_sample_main(void);
void pal_mark_main_thread(void);
static CPU *g_main_cpu;
static int SDLCALL sampler(void *u) {
    (void)u;
    for (int round = 0;; round++) {
        if (0 && g_main_cpu) {   /* return addresses on the main thread's guest stack */
            char line[1024]; int o = 0;
            u32 sp = g_main_cpu->esp;
            for (int i = 0; i < 400 && o < 1000; i++) {
                u32 v = RD32(sp + 4 * i);
                if (v >= 0x401000 && v < 0x5B0000) o += snprintf(line + o, sizeof line - o, " %X", v);
            }
            rt_log("sample: stack%s", line);
        }
        for (int i = 0; i < 100; i++) { SDL_Delay(10); rt_log("sample: main thread at +%llX", (unsigned long long)pal_sample_main()); }
        int k = g_last_idx;
        extern volatile u32 g_dd_calls, g_dd_presents;
        rt_log("sample: ddraw %u calls, %u presents; %u calls/s, last %s ret=%08X", g_dd_calls, g_dd_presents, g_ncalls, k >= 0 ? g_imports[k].name : "-", g_last_ret);
        g_ncalls = 0;
    }
    return 0;
}
void LIFTED rt_passthrough(CPU *c, int idx, int nargs, int stdcall) {
    GuestFn f = g_impfn[idx];
    static int sampling = -1;
    if (sampling < 0) { sampling = getenv("RECOMP_SAMPLE") != NULL; if (sampling) { g_main_cpu = c; pal_mark_main_thread(); SDL_DetachThread(SDL_CreateThread(sampler, "sampler", NULL)); } }
    if (sampling) { g_last_idx = idx; g_last_ret = RD32(c->esp); g_ncalls++; }
    if (g_trace) rt_log("API[%llu] %s(%08X, %08X, %08X, %08X) ret=%08X", (unsigned long long)SDL_GetCurrentThreadID() % 100000, g_imports[idx].name, ARG(0), ARG(1), ARG(2), ARG(3), RD32(c->esp));
    if (f) { f(c); if (g_trace) rt_log("  [%llu] %s -> %08X", (unsigned long long)SDL_GetCurrentThreadID() % 100000, g_imports[idx].name, c->eax); return; }
    static u8 told[1024];
    if (idx < 1024 && !told[idx]) { told[idx] = 1; rt_log("unimplemented import %s!%s (returns 0)", g_imports[idx].dll, g_imports[idx].name); }
    c->eax = 0;
    c->esp += 4 + (stdcall ? 4u * nargs : 0);
}

void LIFTED rt_call_indirect(CPU *c, u32 t) {
    GuestFn f = rt_lookup(t);
    if (f) { f(c); return; }
    int k = import_of_marker(t);
    if (k >= 0) { g_imports[k].fn(c); return; }
    if (t == 0) rt_trap(c, RD32(c->esp), "call to NULL");
    char why[64];
    snprintf(why, sizeof why, "call to %08X (no code there)", t);
    rt_trap(c, t, why);
}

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
        if (t - g_image_base < g_image_size && g_finterior[t - g_image_base]) {
            for (LandingRec *r = c->landing; r; r = r->prev) {
                if (r->entry_esp >= c->esp && owns(r->func, t)) {
                    c->land_target = t;
                    c->landing = r;
                    RT_LONGJMP(r->jb);
                }
            }
        }
        f(c);
        return;
    }
    int k = import_of_marker(t);
    if (k >= 0) { g_imports[k].fn(c); return; }
    char why[64];
    snprintf(why, sizeof why, "jump to %08X (no code there)", t);
    rt_trap(c, t, why);
}

void LIFTED rt_land_resume(CPU *c) { rt_lookup(c->land_target)(c); }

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

u64 rt_native_call(void *fn, const u32 *args, int n, u32 ecx_val, u32 *popped) {
    (void)fn; (void)args; (void)n; (void)ecx_val; (void)popped;
    port_trap("native call on a 64-bit host");
    return 0;
}
u32 rt_thunk_for(u32 guest) { return guest; }

/* the CPU the translator advertises: x87, MMX, SSE..SSE4.2, no AVX */
void rt_cpuid(u32 *a, u32 *b, u32 *c_, u32 *d) {
    u32 leaf = *a;
    if (leaf == 0) { *a = 1; *b = 0x756E6547; *d = 0x49656E69; *c_ = 0x6C65746E; return; }   /* GenuineIntel */
    if (leaf == 1) {
        *a = 0x000006F2; *b = 0;
        *c_ = (1u << 0) | (1u << 9) | (1u << 19) | (1u << 20) | (1u << 23);
        *d = (1u << 0) | (1u << 4) | (1u << 5) | (1u << 8) | (1u << 15) | (1u << 23) | (1u << 24) | (1u << 25) | (1u << 26);
        return;
    }
    *a = *b = *c_ = *d = 0;
}

void LIFTED rt_int(CPU *c, u32 addr, u32 vec) {
    if (vec == 3) return;
    char why[48];
    snprintf(why, sizeof why, "int 0x%x", vec);
    rt_trap(c, addr, why);
}

/* ================================================================ per-thread CPU */
static SDL_Mutex *g_thr_lock;
static u32 g_nstacks;

CPU *rt_cpu(void) {
    CPU *c = SDL_GetTLS(&t_cpu_id);
    if (c) return c;
    c = SDL_aligned_alloc(64, sizeof(CPU));
    memset(c, 0, sizeof *c);
    SDL_LockMutex(g_thr_lock);
    u32 k = g_nstacks++;
    SDL_UnlockMutex(g_thr_lock);
    if (k >= 16) port_trap("too many guest threads");
    c->stack_lo = GM_STACK_LO + k * GM_STACK_SZ + 0x10000;   /* 64 KB guard below */
    c->stack_hi = GM_STACK_LO + (k + 1) * GM_STACK_SZ;
    gmem_commit(c->stack_lo, c->stack_hi - c->stack_lo);
    c->esp = c->stack_hi - 64;
    c->fcw = 0x27F;
    c->ftw = 0xFFFF;
    c->mxcsr = 0x1F80;
    c->eflags = 0x202;
    c->fs_base = GM_TEB_LO + k * 0x2000;
    gmem_commit(c->fs_base, 0x2000);
    WR32(c->fs_base + 0x00, 0xFFFFFFFFu);      /* SEH chain: empty */
    WR32(c->fs_base + 0x04, c->stack_hi);
    WR32(c->fs_base + 0x08, c->stack_lo);
    WR32(c->fs_base + 0x18, c->fs_base);       /* self */
    WR32(c->fs_base + 0x24, k + 1);            /* thread id */
    WR32(c->fs_base + 0x30, c->fs_base + 0x1000);   /* PEB (zeroed) */
    SDL_SetTLS(&t_cpu_id, c, NULL);
    return c;
}

/* ================================================================ start-up */
static void init_tables(void) {
    g_fmap = calloc(g_image_size, sizeof(GuestFn));
    g_finterior = calloc(g_image_size, 1);
    for (int k = 0; k < g_ftable_n; k++) {
        g_fmap[g_ftable[k].addr - g_image_base] = g_ftable[k].fn;
        g_finterior[g_ftable[k].addr - g_image_base] = (u8)g_ftable[k].flags;
    }
}

static void init_imports(void) {
    const PortApi *mods[] = {port_k32, port_user32, port_misc, port_d3d9, port_dsound};
    g_impfn = calloc(g_nimports, sizeof(GuestFn));
    int have = 0;
    for (int k = 0; k < g_nimports; k++) {
        ImportEntry *e = &g_imports[k];
        WR32(e->iat, GM_MARK_IMP + 16u * (u32)k);
        for (unsigned m = 0; m < sizeof mods / sizeof mods[0] && !g_impfn[k]; m++)
            for (const PortApi *p = mods[m]; p->name; p++)
                if (!strcmp(p->name, e->name)) { g_impfn[k] = p->fn; have++; break; }
    }
    rt_log("imports: %d of %d implemented here (and the hand-written ones)", have, g_nimports);
}

/* RECOMP_PEEK="addr": on a crash, the object a guest pointer at addr points to, and the array at its +8 */
static void peek_dump(void) {
    const char *e = getenv("RECOMP_PEEK");
    if (!e) return;
    u32 p = (u32)strtoul(e, NULL, 16), o = RD32(p);
    rt_log("peek [%08X] = %08X: %08X %08X %08X %08X %08X %08X %08X %08X %08X %08X", p, o, RD32(o), RD32(o + 4), RD32(o + 8), RD32(o + 12), RD32(o + 16), RD32(o + 20), RD32(o + 24), RD32(o + 28), RD32(o + 32), RD32(o + 36));
    if (getenv("RECOMP_PEEKONLY")) return;
    u32 arr = RD32(o + 8), n = RD32(o + 12);
    rt_log("peek array %08X, %u entries, heap block %s size %u", arr, n, gheap_owns(arr) ? "yes" : "no", gheap_size(arr));
    for (u32 i = 0; i < n && i < 100000; i++) {
        u32 v = RD32(arr + 4 * i);
        if (v && !gheap_owns(v)) rt_log("peek bad entry %u: %08X (prev %08X next %08X) obj+14 of prev: %08X", i, v, RD32(arr + 4 * i - 4), RD32(arr + 4 * i + 4), RD32(RD32(arr + 4 * i - 4) + 0x14));
        else if (v && !gheap_owns(RD32(v)) && RD32(v) > 0x600000) rt_log("peek entry %u: %08X has vtable %08X", i, v, RD32(v));
    }
    for (u32 i = 0; i < 0; i += 8) {
        char t[200]; int q = 0;
        for (u32 k = i; k < i + 8; k++) q += snprintf(t + q, sizeof t - q, " %08X", RD32(arr + 4 * k));
        q += snprintf(t + q, sizeof t - q, "  ");
        for (u32 k = 0; k < 32; k++) { u8 ch = RD8(arr + 4 * i + k); t[q++] = ch >= 32 && ch < 127 ? (char)ch : '.'; }
        t[q] = 0;
        rt_log("peek %3u:%s", i, t);
    }
}
static void on_crash(const char *what, uintptr_t a) {
    peek_dump();
    CPU *c = SDL_GetTLS(&t_cpu_id);
    rt_log("host %s, address %p (guest %08X) guest esp=%08X eax=%08X ecx=%08X ret=%08X", what, (void *)a,
           a - GUEST_BASE < 0x100000000ull ? (u32)(a - GUEST_BASE) : 0, c ? c->esp : 0, c ? c->eax : 0, c ? c->ecx : 0,
           c && c->esp ? RD32(c->esp) : 0);
}

void port_find_game(void);   /* host.c */
void k32_init(void);         /* k32.c */

int main(int argc, char **argv) {
    (void)argc; (void)argv;
    if (!SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS)) { fprintf(stderr, "SDL_Init: %s\n", SDL_GetError()); return 1; }
    g_heap_lock = SDL_CreateMutex(); g_h_lock = SDL_CreateMutex(); g_thr_lock = SDL_CreateMutex();
    g_trace = getenv("RECOMP_TRACE") != NULL;
    pal_crash_handler(on_crash);
    port_find_game();
    gmem_init();
    gmem_commit(g_image_base, g_image_size);
    memcpy(G2H(g_image_base), g_image_data, g_image_size);
    gmem_commit(GM_STATIC_LO, GM_STATIC_HI - GM_STATIC_LO);
    init_tables();
    init_imports();
    k32_init();
    disp_init();
    CPU *c = rt_cpu();
    rt_log("recomp (portable): image %08X+%X, %d functions, %d imports, entry %08X, guest memory at %p",
           g_image_base, g_image_size, g_ftable_n, g_nimports, g_entry, (void *)(uintptr_t)GUEST_BASE);
    c->esp -= 4;
    WR32(c->esp, MAGIC_RET);
    rt_call_indirect(c, g_entry);
    rt_log("guest entry returned eax=%08X", c->eax);
    SDL_Quit();
    return (int)c->eax;
}
