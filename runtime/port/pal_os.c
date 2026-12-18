/* The few calls the portable runtime makes to the OS itself, outside SDL: reserving and
 * committing the guest's 4 GB, and a crash handler that logs where the game was. Kept apart
 * so windows.h never meets winport.h. */
#include <stdint.h>
#include <stdio.h>
#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <signal.h>
#include <sys/mman.h>
#endif

void *pal_reserve(void *want, uint64_t size) {
#ifdef _WIN32
    return VirtualAlloc(want, (SIZE_T)size, MEM_RESERVE, PAGE_NOACCESS);
#else
    void *p = mmap(want, (size_t)size, PROT_NONE, MAP_PRIVATE | MAP_ANON | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? NULL : p;
#endif
}

void pal_release(void *p, uint64_t size) {
#ifdef _WIN32
    (void)size; VirtualFree(p, 0, MEM_RELEASE);
#else
    munmap(p, (size_t)size);
#endif
}

/* size bytes reserved anywhere, aligned to align (a power of two); NULL if there is no room */
void *pal_reserve_aligned(uint64_t size, uint64_t align) {
    uint8_t *p = pal_reserve(NULL, size + align);
    if (!p) return NULL;
    uint8_t *b = (uint8_t *)(((uintptr_t)p + align - 1) & ~(uintptr_t)(align - 1));
#ifdef _WIN32
    pal_release(p, size + align);                   /* Windows frees only whole reservations */
    return pal_reserve(b, size) == b ? b : NULL;
#else
    if (b > p) munmap(p, (size_t)(b - p));          /* trim the ends, keep the aligned middle */
    if (b + size < p + size + align) munmap(b + size, (size_t)(p + align - b));
    return b;
#endif
}

int pal_commit(void *p, uint64_t size) {
#ifdef _WIN32
    return VirtualAlloc(p, (SIZE_T)size, MEM_COMMIT, PAGE_READWRITE) != NULL;
#else
    return mprotect(p, (size_t)size, PROT_READ | PROT_WRITE) == 0;
#endif
}

static void (*g_crash)(const char *what, uintptr_t addr);
#ifdef _WIN32
static LONG CALLBACK on_exc(EXCEPTION_POINTERS *ep) {
    DWORD code = ep->ExceptionRecord->ExceptionCode;
    if (code < 0xC0000000u) return EXCEPTION_CONTINUE_SEARCH;
    char w[96];
    snprintf(w, sizeof w, "exception %08lX at %p (exe+%llX)", code, ep->ExceptionRecord->ExceptionAddress,
             (unsigned long long)((uintptr_t)ep->ExceptionRecord->ExceptionAddress - (uintptr_t)GetModuleHandleA(NULL)));
    g_crash(w, (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1]);
    return EXCEPTION_CONTINUE_SEARCH;
}
#else
static void on_sig(int sig, siginfo_t *si, void *uc) {
    (void)uc;
    char w[32];
    snprintf(w, sizeof w, "signal %d", sig);
    g_crash(w, (uintptr_t)si->si_addr);
    signal(sig, SIG_DFL);
}
#endif

void pal_crash_handler(void (*fn)(const char *what, uintptr_t addr)) {
    g_crash = fn;
#ifdef _WIN32
    AddVectoredExceptionHandler(1, on_exc);
#else
    struct sigaction sa = {0};
    sa.sa_sigaction = on_sig;
    sa.sa_flags = SA_SIGINFO;
    sigaction(SIGSEGV, &sa, NULL); sigaction(SIGBUS, &sa, NULL); sigaction(SIGILL, &sa, NULL); sigaction(SIGFPE, &sa, NULL);
#endif
}

/* debugging aid (RECOMP_SAMPLE): the main thread's instruction pointer and its offset in this
 * executable, for looking the lifted function up with nm. Windows only. */
#ifdef _WIN32
static HANDLE g_main_thread;
void pal_mark_main_thread(void) {
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main_thread, 0, FALSE, DUPLICATE_SAME_ACCESS);
}
uintptr_t pal_sample_main(void) {
    if (!g_main_thread || SuspendThread(g_main_thread) == (DWORD)-1) return 0;
    CONTEXT cx;
    cx.ContextFlags = CONTEXT_CONTROL;
    uintptr_t ip = GetThreadContext(g_main_thread, &cx) ? 
#if defined(_M_ARM64) || defined(__aarch64__)
        (uintptr_t)cx.Pc
#else
        (uintptr_t)cx.Rip
#endif
        : 0;
    ResumeThread(g_main_thread);
    return ip ? ip - (uintptr_t)GetModuleHandleA(NULL) : 0;
}
#else
void pal_mark_main_thread(void) {}
uintptr_t pal_sample_main(void) { return 0; }
#endif
