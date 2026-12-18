/* Guest CPU model shared by generated code and the runtime.
 *
 * Guest addresses are 32-bit. G2H turns one into a host pointer, H2G the other way.
 * On the 32-bit Windows build the original image is mapped at its preferred base,
 * so guest addresses are host addresses (GUEST_BASE 0). On 64-bit hosts (macOS on
 * Apple Silicon, the portable test build) the guest's 4 GB live at GUEST_BASE.
 */
#pragma once
#include <stdint.h>
#include <string.h>
#include <math.h>
#if defined(__aarch64__) || defined(__arm64__)
#include "sse2neon.h"            /* the SSE intrinsics the lifter emits, on NEON */
#else
#include <immintrin.h>
#endif

typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t   s8;
typedef int16_t  s16;
typedef int32_t  s32;
typedef int64_t  s64;

typedef u16 __attribute__((aligned(1), may_alias)) u16u;
typedef u32 __attribute__((aligned(1), may_alias)) u32u;
typedef u64 __attribute__((aligned(1), may_alias)) u64u;
typedef float __attribute__((aligned(1), may_alias)) f32u;
typedef double __attribute__((aligned(1), may_alias)) f64u;

typedef union {
    __m128i i; __m128d d; __m128 f;
    u8 b[16]; u16 w[8]; u32 u32[4]; u64 u64[2]; float f32[4]; double f64[2];
} XMM;

/* Landing pads (a jump into the middle of a lifted function lands in its own frame): the
 * compiler's light setjmp on x86, the C library's elsewhere (clang has none on ARM). */
#if defined(__i386__) || defined(__x86_64__)
typedef void *RtJmpBuf[5];
#define RT_SETJMP(b) __builtin_setjmp(b)
#define RT_LONGJMP(b) __builtin_longjmp(b, 1)
#else
#include <setjmp.h>
typedef jmp_buf RtJmpBuf;
#if defined(__APPLE__)
#define RT_SETJMP(b) _setjmp(b)          /* without saving the signal mask: no system call */
#define RT_LONGJMP(b) _longjmp(b, 1)
#else
#define RT_SETJMP(b) setjmp(b)
#define RT_LONGJMP(b) longjmp(b, 1)
#endif
#endif

typedef struct LandingRec {
    RtJmpBuf jb;                 /* RT_SETJMP buffer */
    u32 entry_esp;               /* guest esp at function entry */
    u32 func;                    /* owning lifted function */
    struct LandingRec *prev;
} LandingRec;

typedef struct CPU {
    u32 eax, ecx, edx, ebx, esp, ebp, esi, edi;
    u32 eflags;                  /* only meaningful at bridge boundaries */
    u32 df;
    u32 fs_base;                 /* guest TEB */
    /* x87 */
    double st[8];
    int top;
    u16 fsw, fcw, ftw;
    /* SSE */
    XMM xmm[8];
    u32 mxcsr;
    u64 mm[8];
    /* non-local control transfer */
    LandingRec *landing;
    u32 land_target;
    u32 cur_func;                /* for diagnostics */
    u32 stack_lo, stack_hi;
    void *tls;
} CPU;

/* ------------------------------------------------------------------ memory */
#if UINTPTR_MAX > 0xFFFFFFFFu
/* Where the OS puts them, 4 GB-aligned (gmem_init). A fixed address does not work: macOS keeps
 * different ranges for itself on different versions (one Mac gave 0x7000000000 when asked for
 * 0x1000000000). A variable, so one load per access. */
extern uintptr_t g_guest_base;
#define GUEST_BASE g_guest_base
#else
#define GUEST_BASE 0u
#endif
#define G2H(a) ((void *)(uintptr_t)(GUEST_BASE + (u32)(a)))
#define H2G(p) ((u32)((uintptr_t)(p) - GUEST_BASE))
#define GP(a)  ((a) ? G2H(a) : (void *)0)      /* a guest pointer that may be NULL */

/* 32-bit div/idiv of edx:eax (the lifter's DIV32U/DIV32S): the instruction on x86, C elsewhere
 * (a zero divisor gives 0 there instead of the #DE fault). They use the locals eax and edx. */
#if defined(__i386__) || defined(__x86_64__)
#define DIV32U(dv) __asm__("divl %2" : "+a"(eax), "+d"(edx) : "r"(dv))
#define DIV32S(dv) __asm__("idivl %2" : "+a"(eax), "+d"(edx) : "r"(dv))
#define RT_RDTSC() __rdtsc()
#else
#define DIV32U(dv) do { u64 n_ = ((u64)edx << 32) | eax; u32 d_ = (dv); \
    if (d_) { eax = (u32)(n_ / d_); edx = (u32)(n_ % d_); } else { eax = edx = 0; } } while (0)
#define DIV32S(dv) do { s64 n_ = (s64)(((u64)edx << 32) | eax); s32 d_ = (s32)(dv); \
    if (d_ && !(d_ == -1 && n_ == INT64_MIN)) { eax = (u32)(s32)(n_ / d_); edx = (u32)(s32)(n_ % d_); } else { eax = edx = 0; } } while (0)
static inline u64 RT_RDTSC(void) { u64 v; __asm__ volatile("mrs %0, cntvct_el0" : "=r"(v)); return v; }
#endif

#define RD8(a)   (*(volatile u8 *)G2H(a))
#define RD16(a)  (*(u16u *)G2H(a))
#define RD32(a)  (*(u32u *)G2H(a))
#define RD64(a)  (*(u64u *)G2H(a))
#define RDF32(a) (*(f32u *)G2H(a))
#define RDF64(a) (*(f64u *)G2H(a))
#define WR8(a, v)  (*(u8 *)G2H(a) = (u8)(v))
#define WR16(a, v) (*(u16u *)G2H(a) = (u16)(v))
#define WR32(a, v) (*(u32u *)G2H(a) = (u32)(v))
#define WR64(a, v) (*(u64u *)G2H(a) = (u64)(v))
#define WRF32(a, v) (*(f32u *)G2H(a) = (float)(v))
#define WRF64(a, v) (*(f64u *)G2H(a) = (double)(v))
#undef RD8
#define RD8(a)   (*(u8 *)G2H(a))

/* ------------------------------------------------------------ lazy flags
 * cc_op = (OP << 2) | size   size: 0 = 8, 1 = 16, 2 = 32 bit
 * Generated code keeps cc_op/cc_dst/cc_src/cc_aux in locals; because cc_op is
 * almost always a compile-time constant at the use site, clang folds the
 * switch statements below down to a single compare (cmp+jcc fusion).
 */
enum { OP_ADD = 0, OP_ADC, OP_SUB, OP_SBB, OP_LOGIC, OP_INC, OP_DEC, OP_SHIFT, OP_MUL, OP_EFLAGS };
#define CCOP(op, sz) (((op) << 2) | (sz))

#define F_CF 0x001
#define F_PF 0x004
#define F_AF 0x010
#define F_ZF 0x040
#define F_SF 0x080
#define F_DF 0x400
#define F_OF 0x800

static inline __attribute__((always_inline)) u32 cc_mask(int sz) { return sz == 0 ? 0xFFu : sz == 1 ? 0xFFFFu : 0xFFFFFFFFu; }
static inline __attribute__((always_inline)) u32 cc_sign(int sz) { return sz == 0 ? 0x80u : sz == 1 ? 0x8000u : 0x80000000u; }

static inline __attribute__((always_inline)) int cc_CF(int op, u32 d, u32 s, u32 a) {
    int sz = op & 3; u32 M = cc_mask(sz);
    switch (op >> 2) {
    case OP_ADD: return (d & M) < (s & M);
    case OP_ADC: return a ? (d & M) <= (s & M) : (d & M) < (s & M);
    case OP_SUB: return ((d + s) & M) < (s & M);
    case OP_SBB: { u32 x = (d + s + a) & M; return a ? x <= (s & M) : x < (s & M); }
    case OP_LOGIC: return 0;
    case OP_INC: case OP_DEC: return a & 1;
    case OP_SHIFT: return s & 1;
    case OP_MUL: return s != 0;
    default: return s & 1;
    }
}
static inline __attribute__((always_inline)) int cc_ZF(int op, u32 d, u32 s, u32 a) {
    (void)a;
    if ((op >> 2) == OP_EFLAGS) return (s >> 6) & 1;
    return (d & cc_mask(op & 3)) == 0;
}
static inline __attribute__((always_inline)) int cc_SF(int op, u32 d, u32 s, u32 a) {
    (void)a;
    if ((op >> 2) == OP_EFLAGS) return (s >> 7) & 1;
    return (d & cc_sign(op & 3)) != 0;
}
static inline __attribute__((always_inline)) int cc_PF(int op, u32 d, u32 s, u32 a) {
    (void)a;
    if ((op >> 2) == OP_EFLAGS) return (s >> 2) & 1;
    return !__builtin_parity(d & 0xFF);
}
static inline __attribute__((always_inline)) int cc_OF(int op, u32 d, u32 s, u32 a) {
    int sz = op & 3; u32 S = cc_sign(sz);
    switch (op >> 2) {
    case OP_ADD: { u32 x = d - s; return ((~(x ^ s) & (x ^ d)) & S) != 0; }
    case OP_ADC: { u32 x = d - s - a; return ((~(x ^ s) & (x ^ d)) & S) != 0; }
    case OP_SUB: { u32 x = d + s; return (((x ^ s) & (x ^ d)) & S) != 0; }
    case OP_SBB: { u32 x = d + s + a; return (((x ^ s) & (x ^ d)) & S) != 0; }
    case OP_LOGIC: return 0;
    case OP_INC: return (d & cc_mask(sz)) == S;
    case OP_DEC: return (d & cc_mask(sz)) == S - 1;
    case OP_SHIFT: return a & 1;
    case OP_MUL: return s != 0;
    default: return (s >> 11) & 1;
    }
}
static inline __attribute__((always_inline)) int cc_AF(int op, u32 d, u32 s, u32 a) {
    switch (op >> 2) {
    case OP_ADD: return ((d ^ s ^ (d - s)) >> 4) & 1;
    case OP_ADC: return ((d ^ s ^ (d - s - a)) >> 4) & 1;
    case OP_SUB: return ((d ^ s ^ (d + s)) >> 4) & 1;
    case OP_SBB: return ((d ^ s ^ (d + s + a)) >> 4) & 1;
    case OP_INC: return (d & 0xF) == 0;
    case OP_DEC: return (d & 0xF) == 0xF;
    case OP_EFLAGS: return (s >> 4) & 1;
    default: return 0;
    }
}
static inline __attribute__((always_inline)) u32 cc_eflags(int op, u32 d, u32 s, u32 a) {
    return 2u | (u32)cc_CF(op, d, s, a) | (u32)cc_PF(op, d, s, a) << 2 | (u32)cc_AF(op, d, s, a) << 4 |
           (u32)cc_ZF(op, d, s, a) << 6 | (u32)cc_SF(op, d, s, a) << 7 | (u32)cc_OF(op, d, s, a) << 11;
}

/* Condition codes. SUB and LOGIC get direct forms so a fused cmp/test+jcc
 * compiles to exactly one host comparison. */
#define SX(sz, v) ((sz) == 0 ? (s32)(s8)(v) : (sz) == 1 ? (s32)(s16)(v) : (s32)(v))
#define ZX(sz, v) ((v) & cc_mask(sz))
static inline __attribute__((always_inline)) int cc_cond(int cond, int op, u32 d, u32 s, u32 a) {
    int sz = op & 3;
    if ((op >> 2) == OP_SUB) {
        u32 x = d + s; /* original lhs */
        switch (cond) {
        case 2: return ZX(sz, x) < ZX(sz, s);                 /* b  */
        case 3: return ZX(sz, x) >= ZX(sz, s);                /* ae */
        case 4: return ZX(sz, x) == ZX(sz, s);                /* e  */
        case 5: return ZX(sz, x) != ZX(sz, s);                /* ne */
        case 6: return ZX(sz, x) <= ZX(sz, s);                /* be */
        case 7: return ZX(sz, x) > ZX(sz, s);                 /* a  */
        case 12: return SX(sz, x) < SX(sz, s);                /* l  */
        case 13: return SX(sz, x) >= SX(sz, s);               /* ge */
        case 14: return SX(sz, x) <= SX(sz, s);               /* le */
        case 15: return SX(sz, x) > SX(sz, s);                /* g  */
        }
    }
    if ((op >> 2) == OP_LOGIC) {
        switch (cond) {
        case 0: return 0; case 1: return 1;
        case 2: return 0; case 3: return 1;
        case 4: return ZX(sz, d) == 0; case 5: return ZX(sz, d) != 0;
        case 6: return ZX(sz, d) == 0; case 7: return ZX(sz, d) != 0;
        case 8: return SX(sz, d) < 0; case 9: return SX(sz, d) >= 0;
        case 12: return SX(sz, d) < 0; case 13: return SX(sz, d) >= 0;
        case 14: return SX(sz, d) <= 0; case 15: return SX(sz, d) > 0;
        }
    }
    switch (cond) {
    case 0: return cc_OF(op, d, s, a);
    case 1: return !cc_OF(op, d, s, a);
    case 2: return cc_CF(op, d, s, a);
    case 3: return !cc_CF(op, d, s, a);
    case 4: return cc_ZF(op, d, s, a);
    case 5: return !cc_ZF(op, d, s, a);
    case 6: return cc_CF(op, d, s, a) | cc_ZF(op, d, s, a);
    case 7: return !(cc_CF(op, d, s, a) | cc_ZF(op, d, s, a));
    case 8: return cc_SF(op, d, s, a);
    case 9: return !cc_SF(op, d, s, a);
    case 10: return cc_PF(op, d, s, a);
    case 11: return !cc_PF(op, d, s, a);
    case 12: return cc_SF(op, d, s, a) != cc_OF(op, d, s, a);
    case 13: return cc_SF(op, d, s, a) == cc_OF(op, d, s, a);
    case 14: return cc_ZF(op, d, s, a) | (cc_SF(op, d, s, a) != cc_OF(op, d, s, a));
    default: return !(cc_ZF(op, d, s, a) | (cc_SF(op, d, s, a) != cc_OF(op, d, s, a)));
    }
}

/* ------------------------------------------------------------------ x87 */
#define ST(i) (c->st[(c->top + (i)) & 7])
static inline void fpush(CPU *c, double v) { c->top = (c->top - 1) & 7; c->st[c->top] = v; c->ftw &= ~(3u << (c->top * 2)); }
static inline void fpop(CPU *c) { c->ftw |= 3u << (c->top * 2); c->top = (c->top + 1) & 7; }
static inline double fround(CPU *c, double v) {
    switch ((c->fcw >> 10) & 3) {
    case 0: return nearbyint(v);
    case 1: return floor(v);
    case 2: return ceil(v);
    default: return trunc(v);
    }
}
static inline s32 fist32(CPU *c, double v) { v = fround(c, v); return (v >= 2147483648.0 || v < -2147483648.0 || v != v) ? (s32)0x80000000 : (s32)v; }
static inline s16 fist16(CPU *c, double v) { v = fround(c, v); return (v >= 32768.0 || v < -32768.0 || v != v) ? (s16)0x8000 : (s16)v; }
static inline s64 fist64(CPU *c, double v) { v = fround(c, v); return (v >= 9223372036854775808.0 || v < -9223372036854775808.0 || v != v) ? (s64)0x8000000000000000ull : (s64)v; }
/* compare: sets C0 (bit 8), C2 (bit 10), C3 (bit 14) */
static inline void fcmp(CPU *c, double a, double b) {
    u16 sw = c->fsw & ~0x4500;
    if (a != a || b != b) sw |= 0x4500;
    else if (a < b) sw |= 0x0100;
    else if (a == b) sw |= 0x4000;
    c->fsw = sw;
}
static inline u16 fstsw(CPU *c) { return (u16)((c->fsw & ~0x3800) | ((c->top & 7) << 11)); }
static inline void fxam(CPU *c) {
    double v = ST(0);
    u16 sw = c->fsw & ~0x4700;
    if (signbit(v)) sw |= 0x0200;
    if ((c->ftw >> (c->top * 2) & 3) == 3) sw |= 0x4100;        /* empty */
    else if (v != v) sw |= 0x0100;                             /* NaN */
    else if (isinf(v)) sw |= 0x0500;
    else if (v == 0) sw |= 0x4000;
    else if (fpclassify(v) == FP_SUBNORMAL) sw |= 0x4400;
    else sw |= 0x0400;                                           /* normal */
    c->fsw = sw;
}
static inline double fprem(CPU *c, double a, double b, int ieee) {
    double r = ieee ? remainder(a, b) : fmod(a, b);
    c->fsw &= ~0x4700; /* C2 = 0 : reduction complete */
    double q = ieee ? nearbyint(a / b) : trunc(a / b);
    long long qi = (long long)fabs(q);
    if (qi & 1) c->fsw |= 0x0200;      /* C1 = Q0 */
    if (qi & 2) c->fsw |= 0x4000;      /* C3 = Q1 */
    if (qi & 4) c->fsw |= 0x0100;      /* C0 = Q2 */
    return r;
}

/* ---------------------------------------------------- string-op shortcuts */
static inline __attribute__((always_inline)) void rep_movs(CPU *c, u32 *esi, u32 *edi, u32 *ecx, int sz) {
    u32 n = *ecx;
    if (!n) return;
    u32 bytes = n * sz;
    if (!c->df) {
        u32 s = *esi, d = *edi;
        if (d <= s || d >= s + bytes || sz == 1 && 0)
            memmove(G2H(d), G2H(s), bytes);
        else /* forward overlapping copy: element by element (pattern fill semantics) */
            for (u32 k = 0; k < bytes; k += sz) memcpy(G2H(d + k), G2H(s + k), sz);
        *esi += bytes; *edi += bytes;
    } else {
        u32 s = *esi, d = *edi;
        for (u32 k = 0; k < n; k++) { memcpy(G2H(d), G2H(s), sz); s -= sz; d -= sz; }
        *esi = s; *edi = d;
    }
    *ecx = 0;
}
static inline __attribute__((always_inline)) void rep_stos(CPU *c, u32 eax, u32 *edi, u32 *ecx, int sz) {
    u32 n = *ecx;
    if (!n) return;
    u32 d = *edi;
    if (!c->df) {
        if (sz == 1) memset(G2H(d), (u8)eax, n);
        else if (sz == 2) { for (u32 k = 0; k < n; k++) WR16(d + 2 * k, eax); }
        else if (eax == 0 || eax == 0xFFFFFFFFu) memset(G2H(d), (u8)eax, (size_t)n * 4);
        else { for (u32 k = 0; k < n; k++) WR32(d + 4 * k, eax); }
        *edi = d + n * sz;
    } else {
        for (u32 k = 0; k < n; k++) { if (sz == 1) WR8(d, eax); else if (sz == 2) WR16(d, eax); else WR32(d, eax); d -= sz; }
        *edi = d;
    }
    *ecx = 0;
}
/* repne/repe scas. Returns 1 if at least one iteration ran; *last = last memory value compared. */
static inline __attribute__((always_inline)) int rep_scas(CPU *c, u32 eax, u32 *edi, u32 *ecx, int sz, int repne, u32 *last) {
    u32 n = *ecx;
    if (!n) return 0;
    u32 d = *edi;
    int step = c->df ? -sz : sz;
    if (sz == 1 && repne && !c->df) {
        /* shortcut: memchr is vectorised in the C runtime */
        const u8 *p = (const u8 *)memchr(G2H(d), (u8)eax, n);
        u32 cnt = p ? (H2G(p) - d) + 1 : n;
        *edi = d + cnt; *ecx = n - cnt; *last = RD8(d + cnt - 1);
        return 1;
    }
    u32 v = 0;
    do {
        v = sz == 1 ? RD8(d) : sz == 2 ? RD16(d) : RD32(d);
        d += step; n--;
        u32 m = cc_mask(sz == 1 ? 0 : sz == 2 ? 1 : 2);
        int eq = ((eax & m) == v);
        if (repne ? eq : !eq) break;
    } while (n);
    *edi = d; *ecx = n; *last = v;
    return 1;
}
static inline __attribute__((always_inline)) int rep_cmps(CPU *c, u32 *esi, u32 *edi, u32 *ecx, int sz, int repne, u32 *ls, u32 *ld) {
    u32 n = *ecx;
    if (!n) return 0;
    u32 s = *esi, d = *edi, a = 0, b = 0;
    int step = c->df ? -sz : sz;
    do {
        a = sz == 1 ? RD8(s) : sz == 2 ? RD16(s) : RD32(s);
        b = sz == 1 ? RD8(d) : sz == 2 ? RD16(d) : RD32(d);
        s += step; d += step; n--;
        int eq = a == b;
        if (repne ? eq : !eq) break;
    } while (n);
    *esi = s; *edi = d; *ecx = n; *ls = a; *ld = b;
    return 1;
}

/* ------------------------------------------------------------ runtime API */
#if defined(__i386__)
#define LIFTED __attribute__((fastcall))
#else
#define LIFTED
#endif
typedef void (LIFTED *GuestFn)(CPU *c);

void LIFTED rt_call_indirect(CPU *c, u32 target);
void LIFTED rt_jump_indirect(CPU *c, u32 target);
void LIFTED rt_trap(CPU *c, u32 addr, const char *why) __attribute__((noreturn));
void rt_cpuid(u32 *a, u32 *b, u32 *c_, u32 *d);
void LIFTED rt_int(CPU *c, u32 addr, u32 vec);
void LIFTED rt_land_resume(CPU *c);
double rt_ld80(u32 a);
void rt_st80(u32 a, double v);
void rt_fbstp(u32 a, double v);
void rt_fnsave(CPU *c, u32 a);
void rt_frstor(CPU *c, u32 a);

#define PUSH32(v) do { u32 _v = (u32)(v); esp -= 4; WR32(esp, _v); } while (0)
#define POP32(dst) do { dst = RD32(esp); esp += 4; } while (0)
