/* KERNEL32 for the portable runtime: the game's (MSVC CRT + MFC) use of it, on guest memory.
 * Files live in the game folder (C:\TrafficGiant to the game); everything else is emulated. */
#include "port.h"
#include <ctype.h>
#include <setjmp.h>
#include <sys/stat.h>
#include <dirent.h>
#include <time.h>

#define RET(v, n) do { HLE_RET((v), (n)); return; } while (0)

/* ================================================================ per-thread state */
typedef struct { u32 lasterr; u32 tls[64]; } TState;
static SDL_TLSID t_state;
static TState *ts(void) {
    TState *t = SDL_GetTLS(&t_state);
    if (!t) { t = calloc(1, sizeof *t); SDL_SetTLS(&t_state, t, free); }
    return t;
}
u32 *t_lasterr(void) { return &ts()->lasterr; }
static u8 g_tls_used[64];

/* ================================================================ guest strings */
static u32 g_cmdline, g_envw, g_enva;
void k32_init(void) {
    const char *cl = "\"" VDIR "\\trafficgiant.exe\"";
    g_cmdline = gstatic((u32)strlen(cl) + 1);
    strcpy((char *)G2H(g_cmdline), cl);
    g_envw = gstatic(8);   /* empty environment block: L"\0\0" */
    g_enva = gstatic(8);
}

/* ================================================================ misc */
PAPI(GetVersion) { RET(0x0A280105, 0); }                     /* Windows XP 5.1.2600 */
PAPI(GetVersionExA) {
    u32 p = ARG(0);
    WR32(p + 4, 5); WR32(p + 8, 1); WR32(p + 12, 2600); WR32(p + 16, 2);
    memset(G2H(p + 20), 0, 128);
    RET(1, 1);
}
PAPI(GetLastError) { RET(*t_lasterr(), 0); }
PAPI(SetLastError) { SETERR(ARG(0)); RET(0, 1); }
PAPI(SetErrorMode) { RET(0, 1); }
PAPI(GetCurrentProcess) { RET(0xFFFFFFFFu, 0); }
PAPI(GetCurrentThread) { RET(0xFFFFFFFEu, 0); }
PAPI(GetCurrentThreadId) { RET(RD32(c->fs_base + 0x24), 0); }
PAPI(GetProcessVersion) { RET(0x00040000, 1); }
PAPI(GetCommandLineA) { RET(g_cmdline, 0); }
PAPI(GetEnvironmentStringsW) { RET(g_envw, 0); }
PAPI(GetEnvironmentStrings) { RET(g_enva, 0); }
PAPI(FreeEnvironmentStringsW) { RET(1, 1); }
PAPI(FreeEnvironmentStringsA) { RET(1, 1); }
PAPI(GetEnvironmentVariableA) { SETERR(203); RET(0, 3); }
PAPI(SetEnvironmentVariableA) { RET(1, 2); }
PAPI(GetStartupInfoA) { u32 p = ARG(0); memset(G2H(p), 0, 68); WR32(p, 68); RET(0, 1); }
PAPI(GetStdHandle) { u32 n = ARG(0); RET(n >= 0xFFFFFFF4u ? 0xFFFFFF00u | (n & 0xFF) : INVALID_HANDLE, 1); }
PAPI(SetStdHandle) { RET(1, 2); }
PAPI(GetFileType) { u32 h = ARG(0); RET((h & 0xFFFFFF00u) == 0xFFFFFF00u ? 2 : h_type(h) == H_FILE ? 1 : 0, 1); }
PAPI(SetHandleCount) { RET(ARG(0), 1); }
PAPI(OutputDebugStringA) { const char *s = GSTR(ARG(0)); if (s) rt_log("debug: %s", s); RET(0, 1); }
PAPI(FatalAppExitA) { port_trap("The game stopped: %s", GSTR(ARG(1)) ? GSTR(ARG(1)) : "?"); }
PAPI(TerminateProcess) { rt_log("TerminateProcess(%u)", ARG(1)); SDL_Quit(); _Exit((int)ARG(1)); }
PAPI(SetConsoleCtrlHandler) { RET(1, 2); }
PAPI(MulDiv) {
    s64 r = (s32)ARG(2) ? ((s64)(s32)ARG(0) * (s32)ARG(1) + ((s32)ARG(2) / 2)) / (s32)ARG(2) : -1;
    RET((u32)(s32)r, 3);
}
PAPI(IsBadReadPtr) { RET(ARG(0) == 0, 2); }
PAPI(IsBadWritePtr) { RET(ARG(0) == 0, 2); }
PAPI(IsBadCodePtr) { RET(ARG(0) == 0, 1); }
PAPI(Sleep) { SDL_Delay(ARG(0)); RET(0, 1); }
PAPI(GetSystemInfo) {
    u32 p = ARG(0); memset(G2H(p), 0, 36);
    WR32(p + 4, 4096); WR32(p + 8, 0x10000); WR32(p + 12, 0x7FFEFFFF); WR32(p + 16, 1);
    WR32(p + 20, 1); WR32(p + 24, 586); WR32(p + 28, 0x10000); WR16(p + 32, 6);
    RET(0, 1);
}
PAPI(GlobalMemoryStatus) {
    u32 p = ARG(0);
    WR32(p, 32); WR32(p + 4, 20); WR32(p + 8, 0x7FFFFFFF); WR32(p + 12, 0x60000000);
    WR32(p + 16, 0x7FFFFFFF); WR32(p + 20, 0x60000000); WR32(p + 24, 0x7FFE0000); WR32(p + 28, 0x60000000);
    RET(0, 1);
}

/* ---- modules: the game is 0x400000; named DLLs get stand-in handles */
static const char *g_mods[32]; static int g_nmods;
static u32 module_handle(const char *n) {
    if (!n) return GUEST_HINST;
    const char *b = strrchr(n, '\\'); b = b ? b + 1 : n;
    if (!_stricmp(b, "trafficgiant.exe")) return GUEST_HINST;
    for (int k = 0; k < g_nmods; k++) if (!_stricmp(g_mods[k], b)) return 0x7F000000u + 0x10000u * (u32)k;
    if (g_nmods < 32) { g_mods[g_nmods] = SDL_strdup(b); return 0x7F000000u + 0x10000u * (u32)g_nmods++; }
    return 0;
}
static const char *module_name(u32 h) {
    u32 k = (h - 0x7F000000u) / 0x10000u;
    return h >= 0x7F000000u && k < (u32)g_nmods ? g_mods[k] : NULL;
}
void HLE(kernel32, GetModuleHandleA) { HLE_RET(module_handle(GSTR(ARG(0))), 1); }
PAPI(LoadLibraryA) { const char *n = GSTR(ARG(0)); rt_log("LoadLibraryA(%s)", n ? n : "?"); RET(module_handle(n), 1); }
PAPI(FreeLibrary) { RET(1, 1); }
/* a name the program asks for: an import of the game's own table, else any function this
 * port implements (given a native marker, made once per name) */
static u32 proc_by_name(const char *dll, const char *n) {
    extern u32 rt_marker_for(int);
    for (int k = 0; k < g_nimports; k++)
        if (!strcmp(g_imports[k].name, n) && !_stricmp(g_imports[k].dll, dll)) return rt_marker_for(k);
    static struct { const char *n; u32 m; } made[64];
    static int nmade;
    for (int k = 0; k < nmade; k++) if (!strcmp(made[k].n, n)) return made[k].m;
    const PortApi *mods[] = {port_k32, port_user32, port_misc, port_d3d9, port_dsound};
    for (unsigned m = 0; m < sizeof mods / sizeof mods[0]; m++)
        for (const PortApi *p = mods[m]; p->name; p++)
            if (!strcmp(p->name, n) && nmade < 64) {
                made[nmade].n = p->name;
                made[nmade].m = rt_native_marker(p->fn);
                return made[nmade++].m;
            }
    return 0;
}
void HLE(kernel32, GetProcAddress) {
    u32 h = ARG(0), nm = ARG(1), r = 0;
    const char *dll = h == GUEST_HINST ? "trafficgiant.exe" : module_name(h);
    if (dll && (nm >> 16)) {
        r = proc_by_name(dll, GSTR(nm));
        if (!r) rt_log("GetProcAddress(%s, %s): not available", dll, GSTR(nm));
    }
    HLE_RET(r, 2);
}
PAPI(VirtualProtect) { if (ARG(3)) WR32(ARG(3), 4); RET(1, 4); }
PAPI(GetModuleFileNameA) {
    u32 h = ARG(0), out = ARG(1), n = ARG(2);
    const char *p = VDIR "\\trafficgiant.exe";
    if (h && h != GUEST_HINST) p = "C:\\Windows\\System32\\unknown.dll";
    snprintf((char *)G2H(out), n, "%s", p);
    RET((u32)strlen((char *)G2H(out)), 3);
}
void HLE(kernel32, ExitProcess) { rt_log("ExitProcess(%u)", ARG(0)); SDL_Quit(); exit((int)ARG(0)); }

/* ================================================================ heap */
PAPI(HeapCreate) { RET(h_new(H_HEAP, NULL), 3); }
PAPI(HeapDestroy) { h_close(ARG(0)); RET(1, 1); }
PAPI(GetProcessHeap) { static u32 h; if (!h) h = h_new(H_HEAP, NULL); RET(h, 0); }
PAPI(HeapAlloc) { u32 r = gheap_alloc(ARG(2), ARG(1) & 8); RET(r, 3); }
PAPI(HeapFree) { gheap_free(ARG(2)); RET(1, 3); }
PAPI(HeapSize) { RET(gheap_owns(ARG(2)) ? gheap_size(ARG(2)) : 0xFFFFFFFFu, 3); }
PAPI(HeapReAlloc) {
    u32 f = ARG(1), a = ARG(2), n = ARG(3), old = gheap_size(a);
    if (f & 0x10 /* IN_PLACE_ONLY */) RET(n <= old ? a : 0, 4);
    u32 r = gheap_realloc(a, n);
    if (r && (f & 8) && n > old) memset(G2H(r + old), 0, n - old);
    RET(r, 4);
}
/* Global/Local memory: handles are the pointers themselves */
PAPI(GlobalAlloc) { RET(gheap_alloc(ARG(1) ? ARG(1) : 1, ARG(0) & 0x40), 2); }
/* Global/LocalReAlloc(handle, size, flags): GMEM_ZEROINIT (0x40) clears what grows (MFC's
 * thread-slot tables rely on it); GMEM_MODIFY (0x80) changes only the flags */
static u32 gl_realloc(u32 a, u32 n, u32 f) {
    if (f & 0x80) return a;
    if (!a) return gheap_alloc(n ? n : 1, f & 0x40);
    u32 old = gheap_owns(a) ? gheap_size(a) : 0;
    u32 r = gheap_realloc(a, n ? n : 1);
    if (r && (f & 0x40) && n > old) memset(G2H(r + old), 0, n - old);
    return r;
}
PAPI(GlobalReAlloc) { RET(gl_realloc(ARG(0), ARG(1), ARG(2)), 3); }
PAPI(GlobalFree) { gheap_free(ARG(0)); RET(0, 1); }
PAPI(GlobalLock) { RET(ARG(0), 1); }
PAPI(GlobalUnlock) { RET(1, 1); }
PAPI(GlobalHandle) { RET(ARG(0), 1); }
PAPI(GlobalFlags) { RET(0, 1); }
PAPI(LocalAlloc) { RET(gheap_alloc(ARG(1) ? ARG(1) : 1, ARG(0) & 0x40), 2); }
PAPI(LocalReAlloc) { RET(gl_realloc(ARG(0), ARG(1), ARG(2)), 3); }
PAPI(LocalFree) { gheap_free(ARG(0)); RET(0, 1); }
/* VirtualAlloc: reservations come from their own region; MEM_COMMIT on reserved memory is a no-op */
PAPI(VirtualAlloc) {
    u32 a = ARG(0), n = ARG(1), type = ARG(2);
    if (a && a >= GM_VIRT_LO && a < GM_VIRT_HI) RET(a & ~0xFFFu, 4);
    if (a && !(type & 0x2000)) RET(a & ~0xFFFu, 4);
    RET(gvirt_alloc(n), 4);
}
PAPI(VirtualFree) { RET(1, 3); }
PAPI(VirtualQuery) {
    u32 a = ARG(0), p = ARG(1);
    memset(G2H(p), 0, 28);
    WR32(p, a & ~0xFFFu); WR32(p + 4, a & ~0xFFFFu); WR32(p + 8, 4); WR32(p + 12, 0x1000);
    WR32(p + 16, 0x1000); WR32(p + 20, 4); WR32(p + 24, 0x20000);
    RET(28, 3);
}

/* ================================================================ critical sections, TLS, atoms */
/* the guest's CRITICAL_SECTION (24 bytes) keeps a host recursive mutex in its LockSemaphore */
static SDL_Mutex *g_cs[4096]; static u32 g_ncs; static SDL_Mutex *g_cs_lock;
static SDL_Mutex *cs_of(u32 p) {
    u32 k = RD32(p + 16);
    if (k && k <= g_ncs) return g_cs[k - 1];
    if (!g_cs_lock) g_cs_lock = SDL_CreateMutex();
    SDL_LockMutex(g_cs_lock);
    k = RD32(p + 16);
    if (!k && g_ncs < 4096) { g_cs[g_ncs++] = SDL_CreateMutex(); k = g_ncs; WR32(p + 16, k); }
    SDL_UnlockMutex(g_cs_lock);
    return k ? g_cs[k - 1] : NULL;
}
PAPI(InitializeCriticalSection) { memset(G2H(ARG(0)), 0, 24); cs_of(ARG(0)); RET(0, 1); }
PAPI(DeleteCriticalSection) { RET(0, 1); }
PAPI(EnterCriticalSection) { SDL_LockMutex(cs_of(ARG(0))); RET(0, 1); }
PAPI(LeaveCriticalSection) { SDL_UnlockMutex(cs_of(ARG(0))); RET(0, 1); }
PAPI(TlsAlloc) { for (u32 k = 0; k < 64; k++) if (!g_tls_used[k]) { g_tls_used[k] = 1; RET(k, 0); } RET(0xFFFFFFFFu, 0); }
PAPI(TlsFree) { if (ARG(0) < 64) g_tls_used[ARG(0)] = 0; RET(1, 1); }
PAPI(TlsGetValue) { SETERR(0); RET(ARG(0) < 64 ? ts()->tls[ARG(0)] : 0, 1); }
PAPI(TlsSetValue) { if (ARG(0) < 64) ts()->tls[ARG(0)] = ARG(1); RET(ARG(0) < 64, 2); }
static char *g_atoms[1024]; static int g_natoms;
static u32 atom_of(const char *s, int add) {
    if (!s) return 0;
    for (int k = 0; k < g_natoms; k++) if (!_stricmp(g_atoms[k], s)) return 0xC000u + (u32)k;
    if (!add || g_natoms >= 1024) return 0;
    g_atoms[g_natoms] = SDL_strdup(s);
    return 0xC000u + (u32)g_natoms++;
}
u32 k32_atom(const char *s, int add) { return atom_of(s, add); }
PAPI(GlobalAddAtomA) { u32 a = ARG(0); RET(a >> 16 ? atom_of(GSTR(a), 1) : a, 1); }
PAPI(GlobalFindAtomA) { u32 a = ARG(0); RET(a >> 16 ? atom_of(GSTR(a), 0) : a, 1); }
PAPI(GlobalDeleteAtom) { RET(0, 1); }
PAPI(GlobalGetAtomNameA) {
    u32 k = ARG(0) - 0xC000u, out = ARG(1), n = ARG(2);
    if (k >= (u32)g_natoms) RET(0, 3);
    snprintf((char *)G2H(out), n, "%s", g_atoms[k]);
    RET((u32)strlen(g_atoms[k]), 3);
}

/* ================================================================ events, threads, waiting */
typedef struct { SDL_Mutex *m; SDL_Condition *cv; int set, manual; } Event;
static Event *ev_new(int manual, int set) {
    Event *e = calloc(1, sizeof *e);
    e->m = SDL_CreateMutex(); e->cv = SDL_CreateCondition(); e->manual = manual; e->set = set;
    return e;
}
/* events for the runtime's own objects (the video player's end-of-stream event) */
u32 k32_event_new(int manual) { return h_new(H_EVENT, ev_new(manual, 0)); }
void k32_event_set(u32 h, int on) {
    Event *e = h_get(h, H_EVENT);
    if (!e) return;
    SDL_LockMutex(e->m); e->set = on; if (on) SDL_BroadcastCondition(e->cv); SDL_UnlockMutex(e->m);
}
PAPI(CreateEventA) { RET(h_new(H_EVENT, ev_new(ARG(1) != 0, ARG(2) != 0)), 4); }
PAPI(SetEvent) {
    Event *e = h_get(ARG(0), H_EVENT);
    if (e) { SDL_LockMutex(e->m); e->set = 1; SDL_BroadcastCondition(e->cv); SDL_UnlockMutex(e->m); }
    RET(e != NULL, 1);
}
PAPI(ResetEvent) {
    Event *e = h_get(ARG(0), H_EVENT);
    if (e) { SDL_LockMutex(e->m); e->set = 0; SDL_UnlockMutex(e->m); }
    RET(e != NULL, 1);
}

typedef struct { SDL_Thread *t; u32 start, arg; Event *done; Event *go; u32 exitcode; } GThread;
static int SDLCALL thread_main(void *p) {
    GThread *g = p;
    SDL_LockMutex(g->go->m);
    while (!g->go->set) SDL_WaitCondition(g->go->cv, g->go->m);
    SDL_UnlockMutex(g->go->m);
    CPU *c = rt_cpu();
    jmp_buf *jb = malloc(sizeof *jb);
    c->tls = jb;                       /* ExitThread longjmps here */
    if (!setjmp(*jb)) {
        u32 a[1] = {g->arg};
        c->esp -= 16;
        g->exitcode = rt_guest_call(c, g->start, a, 1);
    }
    SDL_LockMutex(g->done->m); g->done->set = 1; SDL_BroadcastCondition(g->done->cv); SDL_UnlockMutex(g->done->m);
    return 0;
}
PAPI(CreateThread) {
    GThread *g = calloc(1, sizeof *g);
    g->start = ARG(2); g->arg = ARG(3);
    g->done = ev_new(1, 0);
    g->go = ev_new(1, !(ARG(4) & 4));   /* CREATE_SUSPENDED */
    u32 h = h_new(H_THREAD, g);
    if (ARG(5)) WR32(ARG(5), h);
    g->t = SDL_CreateThread(thread_main, "guest", g);
    SDL_DetachThread(g->t);
    RET(h, 6);
}
PAPI(ResumeThread) {
    GThread *g = h_get(ARG(0), H_THREAD);
    if (g) { SDL_LockMutex(g->go->m); g->go->set = 1; SDL_BroadcastCondition(g->go->cv); SDL_UnlockMutex(g->go->m); }
    RET(g ? 1 : 0xFFFFFFFFu, 1);
}
PAPI(SuspendThread) { RET(0, 1); }
PAPI(SetThreadPriority) { RET(1, 2); }
PAPI(ExitThread) {
    CPU *cc = rt_cpu();
    if (cc->tls) longjmp(*(jmp_buf *)cc->tls, 1);
    rt_log("ExitThread on the main thread");
    SDL_Quit(); exit((int)ARG(0));
}
static Event *waitable(u32 h) {
    Event *e = h_get(h, H_EVENT);
    if (e) return e;
    GThread *g = h_get(h, H_THREAD);
    return g ? g->done : NULL;
}
static int wait_one(Event *e, u32 ms) {   /* 1 if signalled */
    if (!e) return 1;
    u64 end = SDL_GetTicks() + ms;
    SDL_LockMutex(e->m);
    while (!e->set) {
        if (ms == 0xFFFFFFFFu) SDL_WaitCondition(e->cv, e->m);
        else {
            u64 now = SDL_GetTicks();
            if (now >= end || !SDL_WaitConditionTimeout(e->cv, e->m, (Sint32)(end - now))) { if (!e->set) break; }
        }
    }
    int r = e->set;
    if (r && !e->manual) e->set = 0;
    SDL_UnlockMutex(e->m);
    return r;
}
PAPI(WaitForSingleObject) { RET(wait_one(waitable(ARG(0)), ARG(1)) ? 0 : 0x102, 2); }
PAPI(WaitForMultipleObjects) {
    u32 n = ARG(0), hs = ARG(1), all = ARG(2), ms = ARG(3);
    u64 end = SDL_GetTicks() + (ms == 0xFFFFFFFFu ? 0 : ms);
    for (;;) {
        u32 hit = 0xFFFFFFFFu, nset = 0;
        for (u32 k = 0; k < n; k++) {
            Event *e = waitable(RD32(hs + 4 * k));
            if (!e || e->set) { nset++; if (hit == 0xFFFFFFFFu) hit = k; }
        }
        if (all ? nset == n : hit != 0xFFFFFFFFu) {
            for (u32 k = 0; k < n; k++) { Event *e = waitable(RD32(hs + 4 * k)); if (e && !e->manual && (all || k == hit)) e->set = 0; }
            RET(all ? 0 : hit, 4);
        }
        if (ms != 0xFFFFFFFFu && SDL_GetTicks() >= end) RET(0x102, 4);
        SDL_Delay(1);
    }
}
PAPI(DuplicateHandle) { if (ARG(3)) WR32(ARG(3), ARG(1)); RET(1, 7); }

/* ================================================================ files */
typedef struct { FILE *f; char path[1100]; } GFile;
static u32 open_file(const char *g, u32 access, u32 disp) {
    char host[2048];
    if (!g || !path_to_host(g, host, sizeof host)) { rt_log("file outside the game folder: %s", g ? g : "(null)"); SETERR(3); return INVALID_HANDLE; }
    struct stat st;
    int ex = !stat(host, &st);
    if (ex && S_ISDIR(st.st_mode)) { SETERR(5); return INVALID_HANDLE; }
    int wr = (access & 0x40000000u) != 0;
    const char *mode;
    switch (disp) {
    case 1: if (ex) { SETERR(80); return INVALID_HANDLE; } mode = "w+b"; break;       /* CREATE_NEW */
    case 2: mode = "w+b"; break;                                                     /* CREATE_ALWAYS */
    case 3: if (!ex) { if (getenv("RECOMP_FILELOG")) rt_log("file not found: %s -> %s", g, host); SETERR(2); return INVALID_HANDLE; } mode = wr ? "r+b" : "rb"; break;
    case 4: mode = ex ? (wr ? "r+b" : "rb") : "w+b"; break;                          /* OPEN_ALWAYS */
    case 5: if (!ex) { SETERR(2); return INVALID_HANDLE; } mode = "w+b"; break;      /* TRUNCATE_EXISTING */
    default: mode = "rb";
    }
    FILE *f = fopen(host, mode);
    if (!f) { SETERR(ex ? 5 : 2); return INVALID_HANDLE; }
    GFile *gf = calloc(1, sizeof *gf);
    gf->f = f;
    snprintf(gf->path, sizeof gf->path, "%s", host);
    SETERR(disp == 4 && ex ? 183 : 0);
    return h_new(H_FILE, gf);
}
PAPI(CreateFileA) { RET(open_file(GSTR(ARG(0)), ARG(1), ARG(4)), 7); }
PAPI(ReadFile) {
    GFile *f = h_get(ARG(0), H_FILE);
    u32 n = f ? (u32)fread(G2H(ARG(1)), 1, ARG(2), f->f) : 0;
    if (ARG(3)) WR32(ARG(3), n);
    RET(f != NULL, 5);
}
PAPI(WriteFile) {
    u32 h = ARG(0);
    if ((h & 0xFFFFFF00u) == 0xFFFFFF00u) { if (ARG(3)) WR32(ARG(3), ARG(2)); RET(1, 5); }   /* std handles */
    GFile *f = h_get(h, H_FILE);
    u32 n = f ? (u32)fwrite(G2H(ARG(1)), 1, ARG(2), f->f) : 0;
    if (ARG(3)) WR32(ARG(3), n);
    RET(f != NULL, 5);
}
PAPI(SetFilePointer) {
    GFile *f = h_get(ARG(0), H_FILE);
    if (!f) { SETERR(6); RET(0xFFFFFFFFu, 4); }
    s64 off = (s32)ARG(1);
    if (ARG(2)) { off = ((s64)(s32)RD32(ARG(2)) << 32) | ARG(1); }
    fseek(f->f, (long)off, ARG(3) == 0 ? SEEK_SET : ARG(3) == 1 ? SEEK_CUR : SEEK_END);
    long p = ftell(f->f);
    if (ARG(2)) WR32(ARG(2), 0);
    RET((u32)p, 4);
}
PAPI(GetFileSize) {
    GFile *f = h_get(ARG(0), H_FILE);
    if (!f) RET(0xFFFFFFFFu, 2);
    long cur = ftell(f->f); fseek(f->f, 0, SEEK_END); long n = ftell(f->f); fseek(f->f, cur, SEEK_SET);
    if (ARG(1)) WR32(ARG(1), 0);
    RET((u32)n, 2);
}
PAPI(FlushFileBuffers) { GFile *f = h_get(ARG(0), H_FILE); if (f) fflush(f->f); RET(1, 1); }
PAPI(SetEndOfFile) { RET(1, 1); }
PAPI(LockFile) { RET(1, 5); }
PAPI(UnlockFile) { RET(1, 5); }
PAPI(GetFileTime) {
    for (int k = 1; k < 4; k++) if (ARG(k)) { WR32(ARG(k), 0xD53E8000u); WR32(ARG(k) + 4, 0x019DB1DEu); }   /* 2000-01-01 */
    RET(1, 4);
}
PAPI(SetFileTime) { RET(1, 4); }

typedef struct { u32 file; } GMap;
PAPI(CreateFileMappingA) { GMap *m = calloc(1, sizeof *m); m->file = ARG(0); RET(h_new(H_MAPPING, m), 6); }
PAPI(MapViewOfFile) {
    GMap *m = h_get(ARG(0), H_MAPPING);
    GFile *f = m ? h_get(m->file, H_FILE) : NULL;
    if (!f) RET(0, 5);
    u32 off = ARG(2), n = ARG(4);
    long cur = ftell(f->f); fseek(f->f, 0, SEEK_END); u32 size = (u32)ftell(f->f);
    if (!n) n = size > off ? size - off : 0;
    u32 a = gheap_alloc(n ? n : 1, 1);
    fseek(f->f, (long)off, SEEK_SET);
    if (a && n) { size_t got = fread(G2H(a), 1, n, f->f); (void)got; }
    fseek(f->f, cur, SEEK_SET);
    RET(a, 5);
}
PAPI(UnmapViewOfFile) { gheap_free(ARG(0)); RET(1, 1); }

void k32_close_file(u32 h) {
    GFile *f = h_get(h, H_FILE);
    if (f) { fclose(f->f); free(f); }
}
typedef struct { DIR *d; char dir[1100]; char pat[260]; } GFind;
PAPI(CloseHandle) {
    u32 h = ARG(0);
    switch (h_type(h)) {
    case H_FILE: k32_close_file(h); break;
    case H_MAPPING: free(h_get(h, H_MAPPING)); break;
    default: break;
    }
    h_close(h);
    RET(1, 1);
}

/* the old 16-bit-style file calls */
PAPI(_lopen) { u32 m = ARG(1) & 3; u32 h = open_file(GSTR(ARG(0)), m ? 0xC0000000u : 0x80000000u, 3); RET(h, 2); }
PAPI(_lcreat) { RET(open_file(GSTR(ARG(0)), 0xC0000000u, 2), 2); }
PAPI(_lclose) { k32_close_file(ARG(0)); h_close(ARG(0)); RET(0, 1); }
PAPI(_lread) { GFile *f = h_get(ARG(0), H_FILE); RET(f ? (u32)fread(G2H(ARG(1)), 1, ARG(2), f->f) : 0xFFFFFFFFu, 3); }
PAPI(_hread) { GFile *f = h_get(ARG(0), H_FILE); RET(f ? (u32)fread(G2H(ARG(1)), 1, ARG(2), f->f) : 0xFFFFFFFFu, 3); }
PAPI(_lwrite) { GFile *f = h_get(ARG(0), H_FILE); RET(f ? (u32)fwrite(G2H(ARG(1)), 1, ARG(2), f->f) : 0xFFFFFFFFu, 3); }
PAPI(_hwrite) { GFile *f = h_get(ARG(0), H_FILE); RET(f ? (u32)fwrite(G2H(ARG(1)), 1, ARG(2), f->f) : 0xFFFFFFFFu, 3); }
PAPI(_llseek) {
    GFile *f = h_get(ARG(0), H_FILE);
    if (!f) RET(0xFFFFFFFFu, 3);
    fseek(f->f, (long)(s32)ARG(1), ARG(2) == 0 ? SEEK_SET : ARG(2) == 1 ? SEEK_CUR : SEEK_END);
    RET((u32)ftell(f->f), 3);
}
PAPI(OpenFile) {   /* OpenFile(name, OFSTRUCT *, style) */
    const char *n = GSTR(ARG(0)); u32 of = ARG(1), st = ARG(2);
    char full[MAX_PATH * 2];
    if (n) path_full(n, full, sizeof full); else full[0] = 0;
    if (of) { WR8(of, 136); snprintf((char *)G2H(of + 8), 128, "%s", full); }
    char host[2048];
    struct stat sb;
    int ex = n && path_to_host(n, host, sizeof host) && !stat(host, &sb);
    if (st & 0x4000) { if (of) WR16(of + 2, ex ? 0 : 2); RET(ex ? 1 : 0xFFFFFFFFu, 3); }   /* OF_EXIST */
    if (st & 0x200) { if (n) remove(host); RET(1, 3); }                                      /* OF_DELETE */
    u32 h = open_file(n, (st & 3) ? 0xC0000000u : 0x80000000u, (st & 0x1000) ? 2 : 3);        /* OF_CREATE */
    if (of) WR16(of + 2, h == INVALID_HANDLE ? 2 : 0);
    RET(h, 3);
}

PAPI(DeleteFileA) { char h[2048]; RET(GSTR(ARG(0)) && path_to_host(GSTR(ARG(0)), h, sizeof h) && !remove(h), 1); }
PAPI(MoveFileA) {
    char a[2048], b[2048];
    RET(GSTR(ARG(0)) && GSTR(ARG(1)) && path_to_host(GSTR(ARG(0)), a, sizeof a) && path_to_host(GSTR(ARG(1)), b, sizeof b) && !rename(a, b), 2);
}
PAPI(CreateDirectoryA) {
    char h[2048];
    if (!GSTR(ARG(0)) || !path_to_host(GSTR(ARG(0)), h, sizeof h)) RET(0, 2);
#ifdef _WIN32
    extern int mkdir(const char *);
    RET(!mkdir(h), 2);
#else
    RET(!mkdir(h, 0755), 2);
#endif
}
PAPI(GetFileAttributesA) {
    char h[2048]; struct stat st;
    if (!GSTR(ARG(0))) RET(0xFFFFFFFFu, 1);
    path_to_host(GSTR(ARG(0)), h, sizeof h);
    if (stat(h, &st)) { SETERR(2); RET(0xFFFFFFFFu, 1); }
    RET(S_ISDIR(st.st_mode) ? 0x10 : 0x80, 1);
}
PAPI(SetFileAttributesA) { RET(1, 2); }
PAPI(GetCurrentDirectoryA) {
    u32 n = ARG(0), out = ARG(1), len = (u32)strlen(g_vcwd);
    if (out && n > len) strcpy((char *)G2H(out), g_vcwd);
    RET(n > len ? len : len + 1, 2);
}
PAPI(SetCurrentDirectoryA) {
    const char *g = GSTR(ARG(0));
    char full[MAX_PATH * 2];
    if (!g) RET(0, 1);
    path_full(g, full, sizeof full);
    snprintf(g_vcwd, sizeof g_vcwd, "%s", full);
    size_t l = strlen(g_vcwd);
    if (l > 3 && g_vcwd[l - 1] == '\\') g_vcwd[l - 1] = 0;
    RET(1, 1);
}
PAPI(GetFullPathNameA) {
    char full[MAX_PATH * 2];
    const char *g = GSTR(ARG(0));
    path_full(g ? g : "", full, sizeof full);
    u32 n = ARG(1), out = ARG(2), len = (u32)strlen(full);
    if (out && n > len) {
        strcpy((char *)G2H(out), full);
        if (ARG(3)) { char *b = strrchr((char *)G2H(out), '\\'); WR32(ARG(3), b ? out + (u32)(b + 1 - (char *)G2H(out)) : out); }
    }
    RET(n > len ? len : len + 1, 4);
}
PAPI(GetShortPathNameA) {
    const char *g = GSTR(ARG(0)); u32 out = ARG(1), n = ARG(2);
    if (!g) RET(0, 3);
    if (out && n) snprintf((char *)G2H(out), n, "%s", g);
    RET((u32)strlen(g), 3);
}
PAPI(GetDriveTypeA) { RET(3, 1); }
PAPI(GetVolumeInformationA) {
    if (ARG(1) && ARG(2)) snprintf((char *)G2H(ARG(1)), ARG(2), "TRAFFIC");
    if (ARG(3)) WR32(ARG(3), 0x12345678);
    if (ARG(4)) WR32(ARG(4), 255);
    if (ARG(5)) WR32(ARG(5), 0);
    if (ARG(6) && ARG(7)) snprintf((char *)G2H(ARG(6)), ARG(7), "NTFS");
    RET(1, 8);
}

/* FindFirstFileA / FindNextFileA: one directory, '*' and '?' patterns, case-insensitive */
static int wild(const char *p, const char *s) {
    if (!*p) return !*s;
    if (*p == '*') { for (;; s++) { if (wild(p + 1, s)) return 1; if (!*s) return 0; } }
    if (!*s) return 0;
    if (*p == '?' || tolower((unsigned char)*p) == tolower((unsigned char)*s)) return wild(p + 1, s + 1);
    return 0;
}
static int find_next(GFind *f, u32 out) {
    struct dirent *e;
    while (f->d && (e = readdir(f->d))) {
        if (!wild(f->pat, e->d_name) && !(!strcmp(f->pat, "*.*") && 1)) continue;
        char p[2400]; struct stat st;
        snprintf(p, sizeof p, "%s/%s", f->dir, e->d_name);
        if (stat(p, &st)) continue;
        memset(G2H(out), 0, 320);
        WR32(out, S_ISDIR(st.st_mode) ? 0x10 : 0x80);
        WR32(out + 32, (u32)st.st_size);
        snprintf((char *)G2H(out + 44), 260, "%s", e->d_name);
        return 1;
    }
    return 0;
}
PAPI(FindFirstFileA) {
    const char *g = GSTR(ARG(0)); u32 out = ARG(1);
    if (!g) RET(INVALID_HANDLE, 2);
    char full[MAX_PATH * 2], dirg[MAX_PATH * 2];
    path_full(g, full, sizeof full);
    char *b = strrchr(full, '\\');
    GFind *f = calloc(1, sizeof *f);
    snprintf(f->pat, sizeof f->pat, "%s", b ? b + 1 : full);
    snprintf(dirg, sizeof dirg, "%.*s", b ? (int)(b - full) : 0, full);
    if (!dirg[0] || dirg[strlen(dirg) - 1] == ':') strcat(dirg, "\\");
    path_to_host(dirg, f->dir, sizeof f->dir);
    f->d = opendir(f->dir);
    if (!f->d || !find_next(f, out)) { if (f->d) closedir(f->d); free(f); SETERR(2); RET(INVALID_HANDLE, 2); }
    RET(h_new(H_FIND, f), 2);
}
PAPI(FindNextFileA) { GFind *f = h_get(ARG(0), H_FIND); if (f && find_next(f, ARG(1))) RET(1, 2); SETERR(18); RET(0, 2); }
PAPI(FindClose) { GFind *f = h_get(ARG(0), H_FIND); if (f) { if (f->d) closedir(f->d); free(f); } h_close(ARG(0)); RET(1, 1); }

/* ini files of the game (guest paths) */
PAPI(GetPrivateProfileStringA) {
    char h[2048]; const char *file = GSTR(ARG(5));
    if (!file || !strchr(file, '\\')) { char t[MAX_PATH * 2]; snprintf(t, sizeof t, "C:\\Windows\\%s", file ? file : "win.ini"); path_to_host(t, h, sizeof h); }
    else path_to_host(file, h, sizeof h);
    const char *sec = GSTR(ARG(0)), *key = GSTR(ARG(1)), *def = GSTR(ARG(2));
    u32 out = ARG(3), n = ARG(4);
    if (!sec || !key) { if (n) WR8(out, 0); if (n > 1) WR8(out + 1, 0); RET(0, 6); }
    RET(GetPrivateProfileStringA(sec, key, def ? def : "", (char *)G2H(out), n, h), 6);
}
PAPI(GetPrivateProfileIntA) {
    char h[2048]; const char *file = GSTR(ARG(3));
    path_to_host(file ? file : "", h, sizeof h);
    RET(GSTR(ARG(0)) && GSTR(ARG(1)) ? GetPrivateProfileIntA(GSTR(ARG(0)), GSTR(ARG(1)), (int)ARG(2), h) : ARG(2), 4);
}
PAPI(WritePrivateProfileStringA) {
    char h[2048]; const char *file = GSTR(ARG(3));
    if (!file || !GSTR(ARG(0)) || !GSTR(ARG(1)) || !path_to_host(file, h, sizeof h)) RET(0, 4);
    RET(WritePrivateProfileStringA(GSTR(ARG(0)), GSTR(ARG(1)), GSTR(ARG(2)), h), 4);
}

/* ================================================================ time */
static void systime_now(u32 p, int local) {
    time_t t = time(NULL);
    struct tm tm;
#ifdef _WIN32
    if (local) localtime_s(&tm, &t); else gmtime_s(&tm, &t);
#else
    if (local) localtime_r(&t, &tm); else gmtime_r(&t, &tm);
#endif
    WR16(p, tm.tm_year + 1900); WR16(p + 2, tm.tm_mon + 1); WR16(p + 4, tm.tm_wday); WR16(p + 6, tm.tm_mday);
    WR16(p + 8, tm.tm_hour); WR16(p + 10, tm.tm_min); WR16(p + 12, tm.tm_sec); WR16(p + 14, (u16)(SDL_GetTicks() % 1000));
}
PAPI(GetLocalTime) { systime_now(ARG(0), 1); RET(0, 1); }
PAPI(GetSystemTime) { systime_now(ARG(0), 0); RET(0, 1); }
PAPI(GetSystemTimeAsFileTime) {
    SDL_Time t; SDL_GetCurrentTime(&t);
    u64 ft = (u64)(t / 100) + 116444736000000000ull;
    WR32(ARG(0), (u32)ft); WR32(ARG(0) + 4, (u32)(ft >> 32));
    RET(0, 1);
}
PAPI(GetTimeZoneInformation) { memset(G2H(ARG(0)), 0, 172); RET(0, 1); }
PAPI(FileTimeToLocalFileTime) { WR32(ARG(1), RD32(ARG(0))); WR32(ARG(1) + 4, RD32(ARG(0) + 4)); RET(1, 2); }
PAPI(LocalFileTimeToFileTime) { WR32(ARG(1), RD32(ARG(0))); WR32(ARG(1) + 4, RD32(ARG(0) + 4)); RET(1, 2); }
PAPI(FileTimeToSystemTime) {
    u64 ft = RD32(ARG(0)) | (u64)RD32(ARG(0) + 4) << 32;
    SDL_DateTime dt;
    SDL_TimeToDateTime((SDL_Time)((ft - 116444736000000000ull) * 100), &dt, false);
    u32 p = ARG(1);
    WR16(p, dt.year); WR16(p + 2, dt.month); WR16(p + 4, dt.day_of_week); WR16(p + 6, dt.day);
    WR16(p + 8, dt.hour); WR16(p + 10, dt.minute); WR16(p + 12, dt.second); WR16(p + 14, dt.nanosecond / 1000000);
    RET(1, 2);
}
PAPI(SystemTimeToFileTime) {
    u32 p = ARG(0);
    SDL_DateTime dt = {0};
    dt.year = RD16(p); dt.month = RD16(p + 2); dt.day = RD16(p + 6); dt.hour = RD16(p + 8);
    dt.minute = RD16(p + 10); dt.second = RD16(p + 12); dt.nanosecond = RD16(p + 14) * 1000000;
    SDL_Time t = 0; SDL_DateTimeToTime(&dt, &t);
    u64 ft = (u64)(t / 100) + 116444736000000000ull;
    WR32(ARG(1), (u32)ft); WR32(ARG(1) + 4, (u32)(ft >> 32));
    RET(1, 2);
}
PAPI(FileTimeToDosDateTime) { if (ARG(1)) WR16(ARG(1), 0x2821); if (ARG(2)) WR16(ARG(2), 0); RET(1, 3); }

/* ================================================================ code pages, strings, locale */
PAPI(GetACP) { RET(1252, 0); }
PAPI(GetOEMCP) { RET(437, 0); }
PAPI(IsValidCodePage) { RET(1, 1); }
PAPI(IsValidLocale) { RET(1, 2); }
PAPI(GetCPInfo) { u32 p = ARG(1); memset(G2H(p), 0, 20); WR32(p, 1); WR8(p + 4, '?'); RET(1, 2); }
PAPI(GetUserDefaultLCID) { RET(0x409, 0); }
PAPI(GetThreadLocale) { RET(0x409, 0); }
PAPI(EnumSystemLocalesA) { RET(1, 2); }
PAPI(GetLocaleInfoA) {
    u32 out = ARG(2), n = ARG(3), t = ARG(1) & 0xFFFF;
    const char *v = t == 0x1004 ? "1252" : t == 0xB ? "437" : t == 0xE ? "." : t == 0xF ? "," : t == 0x14 ? "$" : t == 0x1 ? "0409" : "";
    if (!n) RET((u32)strlen(v) + 1, 4);
    snprintf((char *)G2H(out), n, "%s", v);
    RET((u32)strlen(v) + 1, 4);
}
PAPI(GetLocaleInfoW) {
    u32 out = ARG(2), n = ARG(3), t = ARG(1) & 0xFFFF;
    const char *v = t == 0x1004 ? "1252" : t == 0xB ? "437" : "";
    u32 len = (u32)strlen(v) + 1;
    if (n) for (u32 k = 0; k < len && k < n; k++) WR16(out + 2 * k, (u8)v[k]);
    RET(len, 4);
}
PAPI(MultiByteToWideChar) {
    u32 src = ARG(2), dst = ARG(4), dn = ARG(5);
    s32 sn = (s32)ARG(3);
    u32 n = sn < 0 ? (u32)strlen(GSTR(src)) + 1 : (u32)sn;
    if (!dn) RET(n, 6);
    u32 k = 0;
    for (; k < n && k < dn; k++) WR16(dst + 2 * k, RD8(src + k));
    RET(k, 6);
}
PAPI(WideCharToMultiByte) {
    u32 src = ARG(2), dst = ARG(4), dn = ARG(5);
    s32 sn = (s32)ARG(3);
    u32 n = (u32)sn;
    if (sn < 0) { n = 0; while (RD16(src + 2 * n)) n++; n++; }
    if (ARG(7)) WR32(ARG(7), 0);
    if (!dn) RET(n, 8);
    u32 k = 0;
    for (; k < n && k < dn; k++) { u16 w = RD16(src + 2 * k); WR8(dst + k, w < 256 ? (u8)w : '?'); }
    RET(k, 8);
}
static u32 ctype1(u32 ch) {
    u32 r = 0;
    if (ch < 256) {
        int c = (int)ch;
        if (isupper(c) || (ch >= 0xC0 && ch <= 0xDE && ch != 0xD7)) r |= 0x101;
        if (islower(c) || (ch >= 0xDF && ch != 0xF7)) r |= 0x102;
        if (isdigit(c)) r |= 4;
        if (isspace(c)) r |= 8;
        if (ispunct(c)) r |= 0x10;
        if (iscntrl(c)) r |= 0x20;
        if (c == ' ' || c == '\t') r |= 0x40;
        if (isxdigit(c)) r |= 0x80;
        if (isalpha(c)) r |= 0x100;
    } else r = 0x100;
    return r;
}
PAPI(GetStringTypeW) {   /* (type, src, n, out) */
    u32 src = ARG(1), out = ARG(3); s32 n = (s32)ARG(2);
    if (n < 0) { n = 0; while (RD16(src + 2 * n)) n++; n++; }
    for (s32 k = 0; k < n; k++) WR16(out + 2 * k, (u16)(ARG(0) == 1 ? ctype1(RD16(src + 2 * k)) : 0));
    RET(1, 4);
}
PAPI(GetStringTypeA) {   /* (lcid, type, src, n, out) */
    u32 src = ARG(2), out = ARG(4); s32 n = (s32)ARG(3);
    if (n < 0) n = (s32)strlen(GSTR(src)) + 1;
    for (s32 k = 0; k < n; k++) WR16(out + 2 * k, (u16)(ARG(1) == 1 ? ctype1(RD8(src + k)) : 0));
    RET(1, 5);
}
PAPI(GetStringTypeExA) {
    u32 src = ARG(2), out = ARG(4); s32 n = (s32)ARG(3);
    if (n < 0) n = (s32)strlen(GSTR(src)) + 1;
    for (s32 k = 0; k < n; k++) WR16(out + 2 * k, (u16)(ARG(1) == 1 ? ctype1(RD8(src + k)) : 0));
    RET(1, 5);
}
static u32 map_case(u32 ch, u32 flags) {
    if (flags & 0x100) return ch < 128 ? (u32)tolower((int)ch) : (ch >= 0xC0 && ch <= 0xDE && ch != 0xD7) ? ch + 32 : ch;
    if (flags & 0x200) return ch < 128 ? (u32)toupper((int)ch) : (ch >= 0xE0 && ch <= 0xFE && ch != 0xF7) ? ch - 32 : ch;
    return ch;
}
PAPI(LCMapStringW) {   /* (lcid, flags, src, n, dst, dn) */
    u32 f = ARG(1), src = ARG(2), dst = ARG(4), dn = ARG(5); s32 n = (s32)ARG(3);
    if (n < 0) { n = 0; while (RD16(src + 2 * n)) n++; n++; }
    if (!dn) RET((u32)n, 6);
    s32 k = 0;
    for (; k < n && (u32)k < dn; k++) WR16(dst + 2 * k, (u16)map_case(RD16(src + 2 * k), f));
    RET((u32)k, 6);
}
PAPI(LCMapStringA) {
    u32 f = ARG(1), src = ARG(2), dst = ARG(4), dn = ARG(5); s32 n = (s32)ARG(3);
    if (n < 0) n = (s32)strlen(GSTR(src)) + 1;
    if (!dn) RET((u32)n, 6);
    s32 k = 0;
    for (; k < n && (u32)k < dn; k++) WR8(dst + k, (u8)map_case(RD8(src + k), f));
    RET((u32)k, 6);
}
static int cmp_ci(u32 a, s32 an, u32 b, s32 bn, int wide, int ci) {
    if (an < 0) { an = 0; while (wide ? RD16(a + 2 * an) : RD8(a + an)) an++; }
    if (bn < 0) { bn = 0; while (wide ? RD16(b + 2 * bn) : RD8(b + bn)) bn++; }
    for (s32 k = 0; k < an && k < bn; k++) {
        u32 x = wide ? RD16(a + 2 * k) : RD8(a + k), y = wide ? RD16(b + 2 * k) : RD8(b + k);
        if (ci) { x = map_case(x, 0x100); y = map_case(y, 0x100); }
        if (x != y) return x < y ? 1 : 3;
    }
    return an < bn ? 1 : an > bn ? 3 : 2;
}
PAPI(CompareStringA) { RET((u32)cmp_ci(ARG(2), (s32)ARG(3), ARG(4), (s32)ARG(5), 0, ARG(1) & 1), 6); }
PAPI(CompareStringW) { RET((u32)cmp_ci(ARG(2), (s32)ARG(3), ARG(4), (s32)ARG(5), 1, ARG(1) & 1), 6); }
PAPI(lstrlenA) { RET(ARG(0) ? (u32)strlen(GSTR(ARG(0))) : 0, 1); }
PAPI(lstrcpyA) { strcpy((char *)G2H(ARG(0)), GSTR(ARG(1))); RET(ARG(0), 2); }
PAPI(lstrcpynA) {
    u32 d = ARG(0), s = ARG(1), n = ARG(2);
    if (n) { u32 k = 0; for (; k + 1 < n && RD8(s + k); k++) WR8(d + k, RD8(s + k)); WR8(d + k, 0); }
    RET(d, 3);
}
PAPI(lstrcatA) { strcat((char *)G2H(ARG(0)), GSTR(ARG(1))); RET(ARG(0), 2); }
PAPI(lstrcmpA) { int r = strcmp(GSTR(ARG(0)) ? GSTR(ARG(0)) : "", GSTR(ARG(1)) ? GSTR(ARG(1)) : ""); RET((u32)(r < 0 ? -1 : r > 0), 2); }
PAPI(lstrcmpiA) { int r = _stricmp(GSTR(ARG(0)) ? GSTR(ARG(0)) : "", GSTR(ARG(1)) ? GSTR(ARG(1)) : ""); RET((u32)(r < 0 ? -1 : r > 0), 2); }
PAPI(FormatMessageA) { if (ARG(4) && ARG(5)) WR8(ARG(4), 0); RET(0, 7); }

/* ================================================================ resources (from the guest image) */
static u32 rsrc_root(void) {
    u32 pe = g_image_base + RD32(g_image_base + 0x3C);
    u32 rva = RD32(pe + 0x78 + 2 * 8);
    return rva ? g_image_base + rva : 0;
}
static int name_eq(u32 root, u32 ent, u32 want) {
    u32 id = RD32(ent);
    if (!(want >> 16)) return !(id & 0x80000000u) && (id & 0xFFFF) == want;
    if (!(id & 0x80000000u)) {
        const char *w = GSTR(want);
        return w[0] == '#' && (u32)atoi(w + 1) == (id & 0xFFFF);
    }
    u32 s = root + (id & 0x7FFFFFFFu);
    u16 n = RD16(s);
    const char *w = GSTR(want);
    if (strlen(w) != n) return 0;
    for (u16 k = 0; k < n; k++) if (toupper(RD16(s + 2 + 2 * k)) != toupper((unsigned char)w[k])) return 0;
    return 1;
}
static u32 rsrc_child(u32 root, u32 dir, u32 want) {   /* want == 0xFFFFFFFF: the first entry */
    u32 n = RD16(dir + 12) + RD16(dir + 14);
    for (u32 k = 0; k < n; k++) {
        u32 e = dir + 16 + 8 * k;
        if (want == 0xFFFFFFFFu || name_eq(root, e, want)) return RD32(e + 4);
    }
    return 0xFFFFFFFFu;
}
u32 res_find(u32 name, u32 type) {
    u32 root = rsrc_root();
    if (!root) return 0;
    u32 t = rsrc_child(root, root, type);
    if (t == 0xFFFFFFFFu || !(t & 0x80000000u)) return 0;
    u32 nm = rsrc_child(root, root + (t & 0x7FFFFFFFu), name);
    if (nm == 0xFFFFFFFFu || !(nm & 0x80000000u)) return 0;
    u32 lang = rsrc_child(root, root + (nm & 0x7FFFFFFFu), 0xFFFFFFFFu);
    if (lang == 0xFFFFFFFFu || (lang & 0x80000000u)) return 0;
    return root + lang;
}
u32 res_data(u32 entry, u32 *size) {
    if (size) *size = RD32(entry + 4);
    return g_image_base + RD32(entry);
}
PAPI(FindResourceA) { RET(res_find(ARG(1), ARG(2)), 3); }
PAPI(LoadResource) { RET(ARG(1) ? res_data(ARG(1), NULL) : 0, 2); }
PAPI(LockResource) { RET(ARG(0), 1); }
PAPI(SizeofResource) { u32 n = 0; if (ARG(1)) res_data(ARG(1), &n); RET(n, 2); }
PAPI(FreeResource) { RET(0, 1); }


/* ================================================================ what the Steam stub's own CRT binds by name */
static u32 wlen(u32 w) { u32 n = 0; while (RD16(w + 2 * n)) n++; return n; }
static void w2a(u32 w, char *out, size_t n) {   /* guest UTF-16 -> host Latin-1 */
    size_t k = 0;
    if (w) for (; k + 1 < n && RD16(w + 2 * k); k++) { u16 ch = RD16(w + 2 * k); out[k] = ch < 256 ? (char)ch : '?'; }
    out[k] = 0;
}
static u32 g_cmdlinew;
PAPI(GetCurrentProcessId) { RET(0x1000, 0); }
PAPI(SetProcessAffinityMask) { RET(1, 2); }
PAPI(K32GetModuleFileNameExA) {
    const char *p = VDIR "\\trafficgiant.exe";
    snprintf((char *)G2H(ARG(2)), ARG(3), "%s", p);
    RET((u32)strlen((char *)G2H(ARG(2))), 4);
}
PAPI(K32EnumProcessModules) {
    if (ARG(2) >= 4) WR32(ARG(1), GUEST_HINST);
    if (ARG(3)) WR32(ARG(3), 4);
    RET(1, 4);
}
PAPI(TryEnterCriticalSection) { RET(SDL_TryLockMutex(cs_of(ARG(0))) ? 1 : 0, 1); }
PAPI(InitializeCriticalSectionAndSpinCount) { memset(G2H(ARG(0)), 0, 24); cs_of(ARG(0)); RET(1, 2); }
PAPI(InitializeCriticalSectionEx) { memset(G2H(ARG(0)), 0, 24); cs_of(ARG(0)); RET(1, 3); }
PAPI(GetTimeFormatA) { if (ARG(5) && ARG(4)) snprintf((char *)G2H(ARG(4)), ARG(5), "12:00"); RET(6, 6); }
PAPI(GetDateFormatA) { if (ARG(5) && ARG(4)) snprintf((char *)G2H(ARG(4)), ARG(5), "1/1/2000"); RET(9, 6); }
PAPI(GetTickCount) { RET((u32)SDL_GetTicks(), 0); }
PAPI(QueryPerformanceCounter) { u64 v = SDL_GetPerformanceCounter(); WR32(ARG(0), (u32)v); WR32(ARG(0) + 4, (u32)(v >> 32)); RET(1, 1); }
PAPI(QueryPerformanceFrequency) { u64 v = SDL_GetPerformanceFrequency(); WR32(ARG(0), (u32)v); WR32(ARG(0) + 4, (u32)(v >> 32)); RET(1, 1); }
PAPI(EncodePointer) { RET(ARG(0), 1); }
PAPI(DecodePointer) { RET(ARG(0), 1); }
PAPI(IsDebuggerPresent) { RET(0, 0); }
PAPI(IsProcessorFeaturePresent) { u32 f = ARG(0); RET(f == 6 || f == 7 || f == 10 || f == 13 || f == 17, 1); }   /* MMX..SSE3, NX */
PAPI(InitializeSListHead) { WR32(ARG(0), 0); WR32(ARG(0) + 4, 0); RET(0, 1); }
PAPI(GetConsoleMode) { RET(0, 2); }
PAPI(GetConsoleCP) { RET(437, 0); }
PAPI(GetConsoleOutputCP) { RET(437, 0); }
PAPI(WriteConsoleW) { if (ARG(3)) WR32(ARG(3), ARG(2)); RET(1, 5); }
PAPI(GetStartupInfoW) { u32 p = ARG(0); memset(G2H(p), 0, 68); WR32(p, 68); RET(0, 1); }
PAPI(GetCommandLineW) {
    if (!g_cmdlinew) {
        const char *a = GSTR(g_cmdline);
        u32 n = (u32)strlen(a) + 1;
        g_cmdlinew = gstatic(2 * n);
        for (u32 k = 0; k < n; k++) WR16(g_cmdlinew + 2 * k, (u8)a[k]);
    }
    RET(g_cmdlinew, 0);
}
PAPI(GetModuleHandleW) { char n[MAX_PATH]; w2a(ARG(0), n, sizeof n); RET(module_handle(ARG(0) ? n : NULL), 1); }
PAPI(GetModuleHandleExW) {
    char n[MAX_PATH]; w2a(ARG(1), n, sizeof n);
    u32 h = (ARG(0) & 4) ? GUEST_HINST : module_handle(ARG(1) ? n : NULL);   /* FROM_ADDRESS: ours */
    if (ARG(2)) WR32(ARG(2), h);
    RET(h != 0, 3);
}
PAPI(LoadLibraryExW) { char n[MAX_PATH]; w2a(ARG(0), n, sizeof n); rt_log("LoadLibraryExW(%s)", n); RET(module_handle(n), 3); }
PAPI(LoadLibraryExA) { const char *n = GSTR(ARG(0)); rt_log("LoadLibraryExA(%s)", n ? n : "?"); RET(module_handle(n), 3); }
PAPI(LoadLibraryW) { char n[MAX_PATH]; w2a(ARG(0), n, sizeof n); rt_log("LoadLibraryW(%s)", n); RET(module_handle(n), 1); }
PAPI(GetModuleFileNameW) {
    const char *p = VDIR "\\trafficgiant.exe";
    u32 out = ARG(1), n = ARG(2), k = 0;
    for (; k + 1 < n && p[k]; k++) WR16(out + 2 * k, (u8)p[k]);
    if (n) WR16(out + 2 * k, 0);
    RET(k, 3);
}
PAPI(CreateFileW) { char n[MAX_PATH * 2]; w2a(ARG(0), n, sizeof n); RET(open_file(n, ARG(1), ARG(4)), 7); }
PAPI(SetFilePointerEx) {
    GFile *f = h_get(ARG(0), H_FILE);
    if (!f) RET(0, 5);
    s64 off = (s64)((u64)ARG(1) | (u64)ARG(2) << 32);
    fseek(f->f, (long)off, ARG(4) == 0 ? SEEK_SET : ARG(4) == 1 ? SEEK_CUR : SEEK_END);
    long p = ftell(f->f);
    if (ARG(3)) { WR32(ARG(3), (u32)p); WR32(ARG(3) + 4, 0); }
    RET(1, 5);
}
PAPI(GetFileSizeEx) {
    GFile *f = h_get(ARG(0), H_FILE);
    if (!f) RET(0, 2);
    long cur = ftell(f->f); fseek(f->f, 0, SEEK_END); long n = ftell(f->f); fseek(f->f, cur, SEEK_SET);
    WR32(ARG(1), (u32)n); WR32(ARG(1) + 4, 0);
    RET(1, 2);
}
PAPI(FindFirstFileExA) {   /* (name, level, data, op, filter, flags): same as FindFirstFileA */
    u32 a[2] = {ARG(0), ARG(2)};
    u32 sp = c->esp;
    c->esp -= 12; WR32(c->esp, RD32(sp)); WR32(c->esp + 4, a[0]); WR32(c->esp + 8, a[1]);
    p_FindFirstFileA(c);          /* pops its own 2 args and the copied return */
    c->esp = sp + 4 + 24;
}

const PortApi port_k32[] = {
    PENT(GetVersion), PENT(GetVersionExA), PENT(GetLastError), PENT(SetLastError), PENT(SetErrorMode),
    PENT(GetCurrentProcess), PENT(GetCurrentThread), PENT(GetCurrentThreadId), PENT(GetProcessVersion),
    PENT(GetCommandLineA), PENT(GetEnvironmentStringsW), PENT(GetEnvironmentStrings), PENT(FreeEnvironmentStringsW),
    PENT(FreeEnvironmentStringsA), PENT(GetEnvironmentVariableA), PENT(SetEnvironmentVariableA), PENT(GetStartupInfoA),
    PENT(GetStdHandle), PENT(SetStdHandle), PENT(GetFileType), PENT(SetHandleCount), PENT(OutputDebugStringA),
    PENT(FatalAppExitA), PENT(TerminateProcess), PENT(SetConsoleCtrlHandler), PENT(MulDiv), PENT(IsBadReadPtr),
    PENT(IsBadWritePtr), PENT(IsBadCodePtr), PENT(Sleep), PENT(GetSystemInfo), PENT(GlobalMemoryStatus),
    PENT(LoadLibraryA), PENT(FreeLibrary), PENT(GetModuleFileNameA),
    PENT(HeapCreate), PENT(HeapDestroy), PENT(GetProcessHeap), PENT(HeapAlloc), PENT(HeapFree), PENT(HeapSize),
    PENT(HeapReAlloc), PENT(GlobalAlloc), PENT(GlobalReAlloc), PENT(GlobalFree), PENT(GlobalLock), PENT(GlobalUnlock),
    PENT(GlobalHandle), PENT(GlobalFlags), PENT(LocalAlloc), PENT(LocalReAlloc), PENT(LocalFree), PENT(VirtualAlloc),
    PENT(VirtualFree), PENT(VirtualQuery), PENT(VirtualProtect),
    PENT(InitializeCriticalSection), PENT(DeleteCriticalSection), PENT(EnterCriticalSection), PENT(LeaveCriticalSection),
    PENT(TlsAlloc), PENT(TlsFree), PENT(TlsGetValue), PENT(TlsSetValue), PENT(GlobalAddAtomA), PENT(GlobalFindAtomA),
    PENT(GlobalDeleteAtom), PENT(GlobalGetAtomNameA),
    PENT(CreateEventA), PENT(SetEvent), PENT(ResetEvent), PENT(CreateThread), PENT(ResumeThread), PENT(SuspendThread),
    PENT(SetThreadPriority), PENT(ExitThread), PENT(WaitForSingleObject), PENT(WaitForMultipleObjects), PENT(DuplicateHandle),
    PENT(CreateFileA), PENT(ReadFile), PENT(WriteFile), PENT(SetFilePointer), PENT(GetFileSize), PENT(FlushFileBuffers),
    PENT(SetEndOfFile), PENT(LockFile), PENT(UnlockFile), PENT(GetFileTime), PENT(SetFileTime), PENT(CreateFileMappingA),
    PENT(MapViewOfFile), PENT(UnmapViewOfFile), PENT(CloseHandle), PENT(_lopen), PENT(_lcreat), PENT(_lclose), PENT(_lread),
    PENT(_hread), PENT(_lwrite), PENT(_hwrite), PENT(_llseek), PENT(OpenFile), PENT(DeleteFileA), PENT(MoveFileA),
    PENT(CreateDirectoryA), PENT(GetFileAttributesA), PENT(SetFileAttributesA), PENT(GetCurrentDirectoryA),
    PENT(SetCurrentDirectoryA), PENT(GetFullPathNameA), PENT(GetShortPathNameA), PENT(GetDriveTypeA),
    PENT(GetVolumeInformationA), PENT(FindFirstFileA), PENT(FindNextFileA), PENT(FindClose),
    PENT(GetPrivateProfileStringA), PENT(GetPrivateProfileIntA), PENT(WritePrivateProfileStringA),
    PENT(GetLocalTime), PENT(GetSystemTime), PENT(GetSystemTimeAsFileTime), PENT(GetTimeZoneInformation),
    PENT(FileTimeToLocalFileTime), PENT(LocalFileTimeToFileTime), PENT(FileTimeToSystemTime), PENT(SystemTimeToFileTime),
    PENT(FileTimeToDosDateTime),
    PENT(GetACP), PENT(GetOEMCP), PENT(IsValidCodePage), PENT(IsValidLocale), PENT(GetCPInfo), PENT(GetUserDefaultLCID),
    PENT(GetThreadLocale), PENT(EnumSystemLocalesA), PENT(GetLocaleInfoA), PENT(GetLocaleInfoW), PENT(MultiByteToWideChar),
    PENT(WideCharToMultiByte), PENT(GetStringTypeW), PENT(GetStringTypeA), PENT(GetStringTypeExA), PENT(LCMapStringW),
    PENT(LCMapStringA), PENT(CompareStringA), PENT(CompareStringW), PENT(lstrlenA), PENT(lstrcpyA), PENT(lstrcpynA),
    PENT(lstrcatA), PENT(lstrcmpA), PENT(lstrcmpiA), PENT(FormatMessageA),
    PENT(FindResourceA), PENT(LoadResource), PENT(LockResource), PENT(SizeofResource), PENT(FreeResource),
    PENT(GetCurrentProcessId), PENT(SetProcessAffinityMask), PENT(K32GetModuleFileNameExA), PENT(K32EnumProcessModules),
    PENT(TryEnterCriticalSection), PENT(InitializeCriticalSectionAndSpinCount), PENT(InitializeCriticalSectionEx),
    PENT(GetTimeFormatA), PENT(GetDateFormatA), PENT(GetTickCount), PENT(QueryPerformanceCounter),
    PENT(QueryPerformanceFrequency), PENT(EncodePointer), PENT(DecodePointer), PENT(IsDebuggerPresent),
    PENT(IsProcessorFeaturePresent), PENT(InitializeSListHead), PENT(GetConsoleMode), PENT(GetConsoleCP),
    PENT(GetConsoleOutputCP), PENT(WriteConsoleW), PENT(GetStartupInfoW), PENT(GetCommandLineW), PENT(GetModuleHandleW),
    PENT(GetModuleHandleExW), PENT(LoadLibraryExW), PENT(LoadLibraryExA), PENT(LoadLibraryW), PENT(GetModuleFileNameW),
    PENT(CreateFileW), PENT(SetFilePointerEx), PENT(GetFileSizeEx), PENT(FindFirstFileExA),
    {NULL, NULL}
};
