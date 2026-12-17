/* x87 80-bit loads/stores and FNSAVE/FRSTOR on guest memory: plain C, every platform. */
#include "rt.h"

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

