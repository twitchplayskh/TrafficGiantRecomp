/* Guest structured exception handling and interlocked operations: plain C over guest
 * memory, shared by every platform. */
#include <stdio.h>
#include "rt.h"

static u32 g_unhandled_filter;

void HLE(kernel32, SetUnhandledExceptionFilter) {
    u32 prev = g_unhandled_filter;
    g_unhandled_filter = ARG(0);
    HLE_RET(prev, 1);
}

void HLE(kernel32, UnhandledExceptionFilter) {
    rt_log("UnhandledExceptionFilter called (guest exception not handled)");
    HLE_RET(1 /* EXCEPTION_EXECUTE_HANDLER */, 1);
}

void HLE(kernel32, InterlockedIncrement) { HLE_RET(__atomic_add_fetch((u32 *)G2H(ARG(0)), 1, __ATOMIC_SEQ_CST), 1); }
void HLE(kernel32, InterlockedDecrement) { HLE_RET(__atomic_sub_fetch((u32 *)G2H(ARG(0)), 1, __ATOMIC_SEQ_CST), 1); }
void HLE(kernel32, InterlockedExchange) { HLE_RET(__atomic_exchange_n((u32 *)G2H(ARG(0)), ARG(1), __ATOMIC_SEQ_CST), 2); }

/* ---- guest structured exception handling ------------------------------
 * The SEH chain (fs:[0]) lives in guest memory and its handlers are guest
 * code (_except_handler3, __CxxFrameHandler). RaiseException walks the chain
 * calling handlers; a handler that catches transfers control with an
 * indirect jump to an interior entry, which the runtime turns into a
 * non-local landing (longjmp) into the owning lifted function's frame. */
#define EXC_UNWINDING 2
#define EXC_EXIT_UNWIND 4

static u32 build_ctx(CPU *c, u32 base, u32 code, u32 flags, u32 nparams, u32 params, u32 addr) {
    u32 rec = base, ctx = base + 0x60;
    memset(G2H(base), 0, 0x60 + 0x2CC);
    WR32(rec + 0, code);
    WR32(rec + 4, flags);
    WR32(rec + 12, addr);
    if (nparams > 15) nparams = 15;
    WR32(rec + 16, nparams);
    for (u32 k = 0; k < nparams; k++) WR32(rec + 20 + 4 * k, RD32(params + 4 * k));
    WR32(ctx + 0x00, 0x10007);                    /* CONTEXT_FULL */
    WR32(ctx + 0x9C, c->edi); WR32(ctx + 0xA0, c->esi); WR32(ctx + 0xA4, c->ebx);
    WR32(ctx + 0xA8, c->edx); WR32(ctx + 0xAC, c->ecx); WR32(ctx + 0xB0, c->eax);
    WR32(ctx + 0xB4, c->ebp); WR32(ctx + 0xB8, addr);  WR32(ctx + 0xBC, 0x23);
    WR32(ctx + 0xC0, 0x202);  WR32(ctx + 0xC4, c->esp); WR32(ctx + 0xC8, 0x2B);
    return ctx;
}

void HLE(kernel32, RaiseException) {
    u32 code = ARG(0), flags = ARG(1) & 1, nparams = ARG(2), params = ARG(3);
    u32 retaddr = RD32(c->esp);
    u32 esp0 = c->esp;
    u32 base = (c->esp - 0x400) & ~15u;
    u32 ctx = build_ctx(c, base, code, flags, nparams, params, retaddr);
    u32 rec = base;
    c->esp = base - 0x40;
    rt_log("RaiseException %08X from %08X", code, retaddr);
    u32 frame = RD32(c->fs_base);
    while (frame != 0xFFFFFFFFu && frame) {
        u32 handler = RD32(frame + 4);
        u32 args[4] = {rec, frame, ctx, 0};
        u32 r = rt_guest_call(c, handler, args, 4);
        if (r == 0 /* ExceptionContinueExecution */) {
            c->esp = esp0;
            HLE_RET(0, 4);
            return;
        }
        frame = RD32(frame);
    }
    if (g_unhandled_filter) {
        u32 ep = base - 0x10;
        WR32(ep, rec); WR32(ep + 4, ctx);
        u32 a[1] = {ep};
        rt_guest_call(c, g_unhandled_filter, a, 1);
    }
    rt_trap(c, retaddr, "unhandled guest exception");
}

void HLE(kernel32, RtlUnwind) {
    u32 target = ARG(0), recp = ARG(2), retval = ARG(3);
    u32 saved_esp = c->esp;
    u32 base = (c->esp - 0x400) & ~15u;
    u32 rec;
    if (recp) {
        rec = recp;
        WR32(rec + 4, RD32(rec + 4) | EXC_UNWINDING | (target ? 0 : EXC_EXIT_UNWIND));
    } else {
        build_ctx(c, base, 0xC0000027u, EXC_UNWINDING | (target ? 0 : EXC_EXIT_UNWIND), 0, 0, RD32(c->esp));
        rec = base;
    }
    u32 ctx = base + 0x60;
    c->esp = base - 0x40;
    u32 frame = RD32(c->fs_base);
    while (frame != 0xFFFFFFFFu && frame && frame != target) {
        u32 handler = RD32(frame + 4);
        u32 args[4] = {rec, frame, ctx, 0};
        rt_guest_call(c, handler, args, 4);
        frame = RD32(frame);
        WR32(c->fs_base, frame);
    }
    c->esp = saved_esp;
    HLE_RET(retval, 4);
}

