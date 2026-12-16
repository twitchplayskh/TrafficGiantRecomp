"""x86-32 -> C translation for one recovered function.

Design notes
------------
* Guest registers live in C locals for the whole function and are spilled to
  the CPU struct only around calls/exits, so clang can register-allocate them.
* Flags are lazy: flag-producing instructions record (cc_op, cc_dst, cc_src,
  cc_aux) in locals, and only when flag liveness (flags.py, computed over the
  CFG) says something downstream reads them. Since cc_op is a constant at
  nearly every use, clang folds cc_cond() into a single native compare,
  giving cmp/test+jcc fusion for free, even across basic blocks.
* Peephole rewrites: zero idioms, rep movs/stos -> memmove/memset,
  repne scasb -> memchr, import thunks called directly, switch tables -> C
  switch on the index, unresolved indirect jumps -> local switch over all
  blocks with a runtime fallback.
"""
from flags import def_use, liveness, cond_of, COND_IDX, CF, PF, AF, ZF, SF, OF, ALL
from x86dec import gpr, JCC

SZT = {1: "u8", 2: "u16", 4: "u32", 8: "u64"}
SST = {1: "s8", 2: "s16", 4: "s32", 8: "s64"}
SZI = {1: 0, 2: 1, 4: 2}
MASK = {1: 0xFF, 2: 0xFFFF, 4: 0xFFFFFFFF, 8: 0xFFFFFFFFFFFFFFFF}
OPS = dict(ADD=0, ADC=1, SUB=2, SBB=3, LOGIC=4, INC=5, DEC=6, SHIFT=7, MUL=8, EFLAGS=9)
REGS = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"]
CC = "cc_op, cc_dst, cc_src, cc_aux"


def fname(a):
    return f"F_{a:08X}"


def hx(v):
    return f"0x{v & 0xFFFFFFFF:X}u"


class Unsupported(Exception):
    pass


class FuncGen:
    def __init__(self, an, f, ctx):
        self.an = an
        self.f = f
        self.ctx = ctx              # global context: entries, import symbols, thunks
        self.out = []
        self.live_after, self.live_in = liveness(f)
        self.tmp = 0
        self.unsupported = set()

    # ------------------------------------------------------------- helpers
    def w(self, s):
        self.out.append(s)

    def t(self):
        self.tmp += 1
        return f"t{self.tmp}"

    def reg_r(self, name):
        g = gpr(name)
        if g is None:
            raise Unsupported(f"reg {name}")
        base, k = g
        if k == "d":
            return base
        if k == "w":
            return f"((u16){base})"
        if k == "l":
            return f"((u8){base})"
        return f"((u8)({base} >> 8))"

    def reg_w(self, name, val):
        g = gpr(name)
        if g is None:
            raise Unsupported(f"reg {name}")
        base, k = g
        if k == "d":
            return f"{base} = (u32)({val});"
        if k == "w":
            return f"{base} = ({base} & 0xFFFF0000u) | (u16)({val});"
        if k == "l":
            return f"{base} = ({base} & 0xFFFFFF00u) | (u8)({val});"
        return f"{base} = ({base} & 0xFFFF00FFu) | ((u32)(u8)({val}) << 8);"

    def ea(self, o):
        parts = []
        if o.base:
            g = gpr(o.base)
            if not g or g[1] != "d":
                raise Unsupported(f"base {o.base}")
            parts.append(g[0])
        if o.index:
            g = gpr(o.index)
            if not g or g[1] != "d":
                raise Unsupported(f"index {o.index}")
            parts.append(g[0] if o.scale == 1 else f"{g[0]} * {o.scale}u")
        if o.disp or not parts:
            parts.append(hx(o.disp))
        e = " + ".join(parts)
        if o.seg == "fs":
            e = f"c->fs_base + {e}"
        elif o.seg in ("gs",):
            raise Unsupported("gs segment")
        return f"(u32)({e})"

    def rd(self, o, size=None):
        size = size or o.size
        if o.t == "r":
            return self.reg_r(o.reg)
        if o.t == "i":
            return hx(o.imm & MASK[size])
        a = self.ea(o)
        return {1: f"RD8({a})", 2: f"RD16({a})", 4: f"RD32({a})", 8: f"RD64({a})"}[size]

    def wr(self, o, val, size=None):
        size = size or o.size
        if o.t == "r":
            return self.reg_w(o.reg, val)
        a = self.ea(o)
        return {1: f"WR8({a}, {val});", 2: f"WR16({a}, {val});", 4: f"WR32({a}, {val});", 8: f"WR64({a}, {val});"}[size]

    def live(self, i, mask=ALL):
        return self.live_after.get(i.addr, ALL) & mask

    def setcc(self, op, size, dst, src="0", aux="0"):
        self.w(f"cc_op = {(OPS[op] << 2) | SZI[size]}; cc_dst = (u32)({dst}); cc_src = (u32)({src}); cc_aux = (u32)({aux});")

    def setflags_eflags(self, expr):
        self.w(f"cc_op = {(OPS['EFLAGS'] << 2) | 2}; cc_src = (u32)({expr}); cc_dst = 0; cc_aux = 0;")

    def cond(self, c):
        return f"cc_cond({COND_IDX[c]}, {CC})"

    def spill(self):
        return " ".join(f"c->{r} = {r};" for r in REGS)

    def reload(self):
        return " ".join(f"{r} = c->{r};" for r in REGS)

    def landpop(self):
        return "c->landing = lr.prev; " if self.f.landing else ""

    # ------------------------------------------------------------- calls
    def call_target(self, t):
        """C statement invoking lifted code at t (guest return address already pushed)."""
        ctx = self.ctx
        thunk = ctx["thunks"].get(t)
        if thunk:
            return f"{thunk}(c);"
        if t in ctx["entries"]:
            return f"{fname(t)}(c);"
        return f"rt_call_indirect(c, {hx(t)});"

    def emit_call(self, i):
        k, t = self.an.call_target_kind(i)
        if k == "direct":
            self.w(f"PUSH32({hx(i.next)}); {self.spill()} {self.call_target(t)} {self.reload()}")
        elif k == "import":
            sym = self.ctx["imports"][i.ops[0].disp]
            self.w(f"PUSH32({hx(i.next)}); {self.spill()} {sym}(c); {self.reload()}")
        else:
            v = self.t()
            self.w(f"{{ u32 {v} = {self.rd(i.ops[0], 4)}; PUSH32({hx(i.next)}); {self.spill()} rt_call_indirect(c, {v}); {self.reload()} }}")

    # --------------------------------------------------------------- main
    def gen(self):
        f = self.f
        self.w(f"void LIFTED {fname(f.entry)}(CPU *c) {{")
        self.w("  u32 " + ", ".join(f"{r} = c->{r}" for r in REGS) + ";")
        self.w("  int cc_op = 38; u32 cc_dst = 0, cc_src = c->eflags, cc_aux = 0;")
        self.w("  (void)cc_op; (void)cc_dst; (void)cc_src; (void)cc_aux;")
        if f.landing:
            self.w(f"  LandingRec lr; lr.entry_esp = c->esp; lr.func = {hx(f.entry)}; lr.prev = c->landing; c->landing = &lr;")
            self.w("  if (__builtin_setjmp(lr.jb)) { c->landing = &lr; rt_land_resume(c); c->landing = lr.prev; return; }")
        blocks = sorted(f.blocks)
        if f.entry != blocks[0] if blocks else False:
            self.w(f"  goto L_{f.entry:08X};")
        for bi, a in enumerate(blocks):
            b = f.blocks[a]
            nxt = blocks[bi + 1] if bi + 1 < len(blocks) else None
            self.w(f" L_{a:08X}:;")
            for i in b.insns:
                self.cur = i
                try:
                    before = len(self.out)
                    self.insn(i, b)
                except Unsupported as e:
                    del self.out[before:]
                    self.unsupported.add(i.mn)
                    self.w(f"  {self.spill()} rt_trap(c, {hx(i.addr)}, \"unsupported: {i.text}\");")
            self.terminator(b, nxt)
        self.w("}")
        return "\n".join(self.out)

    def goto(self, t):
        return f"goto L_{t:08X};"

    def terminator(self, b, nxt):
        last = b.insns[-1] if b.insns else None
        term = b.term
        if term == "fall":
            if b.succs[0] != nxt:
                self.w("  " + self.goto(b.succs[0]))
        elif term in ("jcc", "jcc_out"):
            pass  # emitted by insn()
        elif term == "trap":
            if last is None or last.mn not in ("int3", "ud2", "hlt"):
                a = last.next if last else b.start
                self.w(f"  {self.spill()} rt_trap(c, {hx(a)}, \"fell into undecodable code\");")
        elif term == "noret":
            self.w(f"  rt_trap(c, {hx(last.addr)}, \"noreturn call returned\");")
        # jmp/ret/tail/jt/ijmp are emitted by insn()

    # ------------------------------------------------------- instructions
    def insn(self, i, b):
        mn = i.mn
        h = getattr(self, "i_" + mn, None)
        if h is not None:
            return h(i, b)
        c = cond_of(mn)
        if c is not None:
            if mn.startswith("j"):
                return self.jcc(i, b, self.cond(c))
            if mn.startswith("set"):
                self.w("  " + self.wr(i.ops[0], f"{self.cond(c)}", 1))
                return
            if mn.startswith("cmov"):
                self.w(f"  if ({self.cond(c)}) {{ {self.wr(i.ops[0], self.rd(i.ops[1]))} }}")
                return
        if i.bytes and any(0xD8 <= x <= 0xDF for x in i.bytes[:3]) and self.x87(i):
            return
        raise Unsupported(mn)

    # control flow ------------------------------------------------------
    def jcc(self, i, b, cond):
        t = i.ops[0].imm
        fall = i.next
        if b.term == "jcc_out":
            self.w(f"  if ({cond}) {{ {self.spill()} {self.landpop()}rt_jump_indirect(c, {hx(t)}); return; }}")
        else:
            self.w(f"  if ({cond}) {self.goto(t)}")
        self.w("  " + self.goto(fall))

    def i_loop(self, i, b):
        self.w("  ecx--;")
        return self.jcc(i, b, "ecx != 0")

    def i_loope(self, i, b):
        self.w("  ecx--;")
        return self.jcc(i, b, f"ecx != 0 && {self.cond('e')}")

    def i_loopne(self, i, b):
        self.w("  ecx--;")
        return self.jcc(i, b, f"ecx != 0 && !{self.cond('e')}")

    def i_jecxz(self, i, b):
        return self.jcc(i, b, "ecx == 0")

    def i_jmp(self, i, b):
        k, t = self.an.call_target_kind(i)
        if b.term == "jmp":
            self.w("  " + self.goto(t))
            return
        if b.term == "tail":
            if t in self.ctx["entries"]:
                self.w(f"  {self.spill()} {self.landpop()}{self.call_target(t)} return;")
            else:
                self.w(f"  {self.spill()} {self.landpop()}rt_jump_indirect(c, {hx(t)}); return;")
            return
        if b.term == "tailimp":
            sym = self.ctx["imports"][i.ops[0].disp]
            self.w(f"  {self.spill()} {self.landpop()}{sym}(c); return;")
            return
        if b.term == "jt":
            o = i.ops[0]
            table = None
            if o.t == "m" and o.index and o.base is None:
                idx = gpr(o.index)[0]
                table = o.disp
            if table is not None:
                self.w(f"  switch ({idx}) {{")
                for n, tg in enumerate(b.jt):
                    if tg in self.f.blocks:
                        self.w(f"    case {n}u: {self.goto(tg)}")
                self.w(f"    default: {{ u32 tt = RD32({hx(table)} + {idx} * 4u); {self.spill()} {self.landpop()}rt_jump_indirect(c, tt); return; }}")
                self.w("  }")
                return
            # "mov reg, [table+idx*4]; jmp reg" -> switch on the loaded address
        # unresolved / register indirect jump: local dispatch over every block
        v = self.t()
        self.w(f"  {{ u32 {v} = {self.rd(i.ops[0], 4)}; switch ({v}) {{")
        tg = b.jt if b.jt else sorted(self.f.blocks)
        for a in tg:
            if a in self.f.blocks and a != self.f.entry:
                self.w(f"    case {hx(a)}: {self.goto(a)}")
        self.w(f"    default: {self.spill()} {self.landpop()}rt_jump_indirect(c, {v}); return; }} }}")

    def i_call(self, i, b):
        self.emit_call(i)

    def i_ret(self, i, b):
        n = i.ops[0].imm if i.ops else 0
        self.w(f"  esp += {4 + n}u; {self.spill()} {self.landpop()}return;")

    i_retn = i_ret

    def i_int3(self, i, b):
        self.w(f"  {self.spill()} rt_trap(c, {hx(i.addr)}, \"int3\");")

    def i_ud2(self, i, b):
        self.w(f"  {self.spill()} rt_trap(c, {hx(i.addr)}, \"ud2\");")

    def i_hlt(self, i, b):
        self.w(f"  {self.spill()} rt_trap(c, {hx(i.addr)}, \"hlt\");")

    def i_int(self, i, b):
        self.w(f"  {self.spill()} rt_int(c, {hx(i.addr)}, {i.ops[0].imm}u); {self.reload()}")

    def i_nop(self, i, b):
        pass

    i_wait = i_nop
    i_fwait = i_nop
    i_pause = i_nop
    i_prefetchnta = i_nop
    i_prefetcht0 = i_nop
    i_lfence = i_nop
    i_mfence = i_nop
    i_sfence = i_nop
    i_endbr32 = i_nop

    # data movement -------------------------------------------------------
    def i_mov(self, i, b):
        d, s = i.ops
        if d.t == "r" and d.reg.startswith(("xmm", "mm")) or s.t == "r" and s.reg.startswith(("xmm", "mm")):
            raise Unsupported("mov vec")
        if d.t == "r" and d.reg in ("cs", "ds", "es", "ss", "fs", "gs") or s.t == "r" and s.reg in ("cs", "ds", "es", "ss", "fs", "gs"):
            # segment register moves: reads give a plausible selector, writes are ignored
            if d.t != "r" or d.reg not in ("cs", "ds", "es", "ss", "fs", "gs"):
                sel = {"cs": 0x23, "ds": 0x2B, "es": 0x2B, "ss": 0x2B, "fs": 0x53, "gs": 0x2B}[s.reg]
                self.w("  " + self.wr(d, hx(sel), d.size))
            return
        self.w("  " + self.wr(d, self.rd(s, d.size)))

    def i_movzx(self, i, b):
        d, s = i.ops
        self.w("  " + self.wr(d, f"(u32){self.rd(s)}"))

    def i_movsx(self, i, b):
        d, s = i.ops
        self.w("  " + self.wr(d, f"(u32)(s32)({SST[s.size]}){self.rd(s)}"))

    def i_lea(self, i, b):
        d, s = i.ops
        e = self.ea(s).replace("c->fs_base + ", "")
        self.w("  " + self.wr(d, e))

    def i_xchg(self, i, b):
        a, bb = i.ops
        v1, v2 = self.t(), self.t()
        T = SZT[a.size]
        self.w(f"  {{ {T} {v1} = {self.rd(a)}; {T} {v2} = {self.rd(bb)}; {self.wr(a, v2)} {self.wr(bb, v1)} }}")

    def i_bswap(self, i, b):
        r = i.ops[0]
        self.w("  " + self.wr(r, f"__builtin_bswap32({self.rd(r)})"))

    def i_push(self, i, b):
        o = i.ops[0]
        if o.t == "r" and o.reg in ("cs", "ds", "es", "ss", "fs", "gs"):
            sel = {"cs": 0x23, "ds": 0x2B, "es": 0x2B, "ss": 0x2B, "fs": 0x53, "gs": 0x2B}[o.reg]
            self.w(f"  PUSH32({hx(sel)});")
            return
        if o.size == 2:
            self.w(f"  {{ u16 v = {self.rd(o)}; esp -= 2; WR16(esp, v); }}")
            return
        if o.t == "i":
            self.w(f"  PUSH32({hx(o.imm)});")
            return
        self.w(f"  PUSH32({self.rd(o, 4)});")

    def i_pop(self, i, b):
        o = i.ops[0]
        if o.t == "r" and o.reg in ("cs", "ds", "es", "ss", "fs", "gs"):
            self.w("  esp += 4;")
            return
        if o.size == 2:
            self.w(f"  {{ u16 v = RD16(esp); esp += 2; {self.wr(o, 'v')} }}")
            return
        if o.t == "r" and o.reg == "esp":
            self.w("  esp = RD32(esp);")
            return
        self.w(f"  {{ u32 v = RD32(esp); esp += 4; {self.wr(o, 'v')} }}")

    def i_pushal(self, i, b):
        self.w("  { u32 o = esp; PUSH32(eax); PUSH32(ecx); PUSH32(edx); PUSH32(ebx); PUSH32(o); PUSH32(ebp); PUSH32(esi); PUSH32(edi); }")

    i_pushad = i_pushal

    def i_popal(self, i, b):
        self.w("  edi = RD32(esp); esi = RD32(esp+4); ebp = RD32(esp+8); ebx = RD32(esp+16); edx = RD32(esp+20); ecx = RD32(esp+24); eax = RD32(esp+28); esp += 32;")

    i_popad = i_popal

    def i_pushfd(self, i, b):
        self.w(f"  PUSH32(cc_eflags({CC}) | 0x200u | (c->df << 10));")

    i_pushf = i_pushfd

    def i_popfd(self, i, b):
        self.w("  { u32 v = RD32(esp); esp += 4; c->df = (v >> 10) & 1;")
        self.setflags_eflags("v")
        self.w("  }")

    i_popf = i_popfd

    def i_lahf(self, i, b):
        self.w(f"  eax = (eax & 0xFFFF00FFu) | ((cc_eflags({CC}) & 0xD5u) | 2u) << 8;")

    def i_sahf(self, i, b):
        if self.live(i):
            self.setflags_eflags(f"(cc_OF({CC}) << 11) | ((eax >> 8) & 0xD5u)")

    def i_leave(self, i, b):
        self.w("  esp = ebp; ebp = RD32(esp); esp += 4;")

    def i_enter(self, i, b):
        n, lvl = i.ops[0].imm, i.ops[1].imm
        if lvl:
            raise Unsupported("enter nested")
        self.w(f"  PUSH32(ebp); ebp = esp; esp -= {n}u;")

    def i_cdq(self, i, b):
        self.w("  edx = (u32)((s32)eax >> 31);")

    def i_cwde(self, i, b):
        self.w("  eax = (u32)(s32)(s16)eax;")

    def i_cbw(self, i, b):
        self.w("  eax = (eax & 0xFFFF0000u) | (u16)(s16)(s8)eax;")

    def i_cwd(self, i, b):
        self.w("  edx = (edx & 0xFFFF0000u) | (u16)((s16)eax >> 15);")

    def i_xlatb(self, i, b):
        self.w("  eax = (eax & 0xFFFFFF00u) | RD8(ebx + (u8)eax);")

    def i_cld(self, i, b):
        self.w("  c->df = 0;")

    def i_std(self, i, b):
        self.w("  c->df = 1;")

    def i_clc(self, i, b):
        if self.live(i):
            self.setflags_eflags(f"cc_eflags({CC}) & ~1u")

    def i_stc(self, i, b):
        if self.live(i):
            self.setflags_eflags(f"cc_eflags({CC}) | 1u")

    def i_cmc(self, i, b):
        if self.live(i):
            self.setflags_eflags(f"cc_eflags({CC}) ^ 1u")

    # ALU -----------------------------------------------------------------
    def alu(self, i, op, store=True):
        d, s = i.ops[0], i.ops[1]
        sz = d.size
        T = SZT[sz]
        live = self.live(i)
        # zero idiom: xor r,r / sub r,r
        if op in ("xor", "sub") and d.t == "r" and s.t == "r" and d.reg == s.reg:
            self.w("  " + self.wr(d, "0"))
            if live:
                self.setcc("LOGIC" if op == "xor" else "SUB", sz, "0", "0")
            return
        a, bb, r = self.t(), self.t(), self.t()
        expr = {
            "add": f"{a} + {bb}", "sub": f"{a} - {bb}", "and": f"{a} & {bb}", "or": f"{a} | {bb}",
            "xor": f"{a} ^ {bb}",
        }
        line = f"  {{ {T} {a} = {self.rd(d)}; {T} {bb} = {self.rd(s, sz)}; "
        if op in ("adc", "sbb"):
            cin = f"(u32)cc_CF({CC})"
            line += f"u32 ci = {cin}; {T} {r} = ({T})({a} {'+' if op == 'adc' else '-'} {bb} {'+' if op == 'adc' else '-'} ci); "
        else:
            line += f"{T} {r} = ({T})({expr[op]}); "
        self.w(line)
        if store:
            self.w("    " + self.wr(d, r))
        if live:
            if op in ("add",):
                self.setcc("ADD", sz, r, bb)
            elif op in ("sub",):
                self.setcc("SUB", sz, r, bb)
            elif op == "adc":
                self.setcc("ADC", sz, r, bb, "ci")
            elif op == "sbb":
                self.setcc("SBB", sz, r, bb, "ci")
            else:
                self.setcc("LOGIC", sz, r)
        self.w("  }")

    def i_add(self, i, b): self.alu(i, "add")
    def i_sub(self, i, b): self.alu(i, "sub")
    def i_and(self, i, b): self.alu(i, "and")
    def i_or(self, i, b): self.alu(i, "or")
    def i_xor(self, i, b): self.alu(i, "xor")
    def i_adc(self, i, b): self.alu(i, "adc")
    def i_sbb(self, i, b): self.alu(i, "sbb")
    def i_cmp(self, i, b):
        if self.live(i):
            self.alu(i, "sub", store=False)
    def i_test(self, i, b):
        if self.live(i):
            self.alu(i, "and", store=False)

    def i_inc(self, i, b, dec=False):
        d = i.ops[0]
        sz = d.size
        T = SZT[sz]
        r = self.t()
        self.w(f"  {{ {T} {r} = ({T})({self.rd(d)} {'-' if dec else '+'} 1); {self.wr(d, r)}")
        if self.live(i):
            aux = f"cc_CF({CC})" if self.live(i, CF) else "0"
            self.w(f"    u32 cf_ = {aux};")
            self.setcc("DEC" if dec else "INC", sz, r, "0", "cf_")
        self.w("  }")

    def i_dec(self, i, b):
        self.i_inc(i, b, True)

    def i_neg(self, i, b):
        d = i.ops[0]
        sz = d.size
        T = SZT[sz]
        a, r = self.t(), self.t()
        self.w(f"  {{ {T} {a} = {self.rd(d)}; {T} {r} = ({T})(0 - {a}); {self.wr(d, r)}")
        if self.live(i):
            self.setcc("SUB", sz, r, a)
        self.w("  }")

    def i_not(self, i, b):
        d = i.ops[0]
        self.w(f"  {self.wr(d, f'~{self.rd(d)}')}")

    def i_xadd(self, i, b):
        d, s = i.ops
        sz = d.size
        T = SZT[sz]
        self.w(f"  {{ {T} a = {self.rd(d)}; {T} bb = {self.rd(s)}; {T} r = ({T})(a + bb); {self.wr(s, 'a')} {self.wr(d, 'r')}")
        if self.live(i):
            self.setcc("ADD", sz, "r", "bb")
        self.w("  }")

    def i_cmpxchg(self, i, b):
        d, s = i.ops
        sz = d.size
        T = SZT[sz]
        acc = {1: "al", 2: "ax", 4: "eax"}[sz]
        self.w(f"  {{ {T} a = {self.reg_r(acc)}; {T} m = {self.rd(d)}; {T} r = ({T})(a - m);")
        self.setcc("SUB", sz, "r", "m")
        self.w(f"    if (a == m) {{ {self.wr(d, self.rd(s))} }} else {{ {self.reg_w(acc, 'm')} }} }}")

    # shifts / rotates ------------------------------------------------------
    def shift(self, i, kind):
        d = i.ops[0]
        sz = d.size
        bits = sz * 8
        T = SZT[sz]
        cnt = i.ops[1] if len(i.ops) > 1 else None
        if cnt is None:
            ce = "1u"
        elif cnt.t == "i":
            ce = f"{cnt.imm & 31}u"
            if cnt.imm & 31 == 0:
                return
        else:
            ce = f"({self.rd(cnt)} & 31u)"
        live = self.live(i)
        self.w(f"  {{ u32 n = {ce}; u32 a = (u32){self.rd(d)}; u32 r, cf, of;")
        if kind == "shl":
            self.w(f"    r = n < 32 ? (a << n) : 0; cf = n <= {bits} && n ? (a >> ({bits} - n)) & 1u : 0; of = (((r >> {bits - 1}) & 1u) ^ cf);")
        elif kind == "shr":
            self.w(f"    r = a >> n; cf = n ? (a >> (n - 1)) & 1u : 0; of = (a >> {bits - 1}) & 1u;")
        else:
            self.w(f"    s32 sa = (s32)({SST[sz]})a; r = (u32)(sa >> n); cf = n ? ((u32)(sa >> (n - 1))) & 1u : 0; of = 0;")
        self.w(f"    {self.wr(d, f'({T})r')}")
        if live:
            if cnt is not None and cnt.t != "i":
                self.w(f"    if (n) {{ cc_op = {(OPS['SHIFT'] << 2) | SZI[sz]}; cc_dst = ({T})r; cc_src = cf; cc_aux = of; }}")
            else:
                self.setcc("SHIFT", sz, f"({T})r", "cf", "of")
        self.w("    (void)cf; (void)of; }")

    def i_shl(self, i, b): self.shift(i, "shl")
    def i_sal(self, i, b): self.shift(i, "shl")
    def i_shr(self, i, b): self.shift(i, "shr")
    def i_sar(self, i, b): self.shift(i, "sar")

    def rotate(self, i, kind):
        d = i.ops[0]
        sz = d.size
        bits = sz * 8
        T = SZT[sz]
        cnt = i.ops[1] if len(i.ops) > 1 else None
        ce = "1u" if cnt is None else (f"{cnt.imm & 31}u" if cnt.t == "i" else f"({self.rd(cnt)} & 31u)")
        live = self.live(i)
        need_cf_in = kind in ("rcl", "rcr")
        self.w(f"  {{ u32 n = {ce}; u32 a = (u32){self.rd(d)}; u32 r = a; u32 ef = {f'cc_eflags({CC})' if (live or need_cf_in) else '0'}; u32 cf = ef & 1u;")
        if kind == "rol":
            self.w(f"    u32 m = n % {bits}; if (n) {{ r = (({T})(a << m) | ({T})(a >> (({bits} - m) % {bits}))); r = ({T})r; cf = r & 1u; }}")
            of = f"(((r >> {bits - 1}) & 1u) ^ cf)"
        elif kind == "ror":
            self.w(f"    u32 m = n % {bits}; if (n) {{ r = (({T})(a >> m) | ({T})(a << (({bits} - m) % {bits}))); r = ({T})r; cf = (r >> {bits - 1}) & 1u; }}")
            of = f"(((r >> {bits - 1}) ^ (r >> {bits - 2})) & 1u)"
        elif kind == "rcl":
            self.w(f"    u32 m = n % {bits + 1}; for (u32 k = 0; k < m; k++) {{ u32 nc = (r >> {bits - 1}) & 1u; r = ({T})((r << 1) | cf); cf = nc; }}")
            of = f"(((r >> {bits - 1}) & 1u) ^ cf)"
        else:
            self.w(f"    u32 m = n % {bits + 1}; u32 of0 = ((r >> {bits - 1}) & 1u) ^ cf; for (u32 k = 0; k < m; k++) {{ u32 nc = r & 1u; r = (r >> 1) | (cf << {bits - 1}); r = ({T})r; cf = nc; }}")
            of = "of0"
        self.w(f"    {self.wr(d, f'({T})r')}")
        if live:
            self.w(f"    if (n) {{ ef = (ef & ~(u32)(F_CF | F_OF)) | cf | ({of} << 11); cc_op = {(OPS['EFLAGS'] << 2) | 2}; cc_src = ef; cc_dst = 0; cc_aux = 0; }}")
        self.w("    (void)ef; (void)cf; }")

    def i_rol(self, i, b): self.rotate(i, "rol")
    def i_ror(self, i, b): self.rotate(i, "ror")
    def i_rcl(self, i, b): self.rotate(i, "rcl")
    def i_rcr(self, i, b): self.rotate(i, "rcr")

    def i_shld(self, i, b, right=False):
        d, s, cnt = i.ops
        if d.size != 4:
            raise Unsupported("shld16")
        ce = f"{cnt.imm & 31}u" if cnt.t == "i" else f"({self.rd(cnt)} & 31u)"
        self.w(f"  {{ u32 n = {ce}; u32 a = {self.rd(d)}; u32 s_ = {self.rd(s)}; if (n) {{")
        if not right:
            self.w("    u32 r = (a << n) | (s_ >> (32 - n)); u32 cf = (a >> (32 - n)) & 1u;")
        else:
            self.w("    u32 r = (a >> n) | (s_ << (32 - n)); u32 cf = (a >> (n - 1)) & 1u;")
        self.w(f"    {self.wr(d, 'r')}")
        if self.live(i):
            self.w(f"    cc_op = {(OPS['SHIFT'] << 2) | 2}; cc_dst = r; cc_src = cf; cc_aux = ((r ^ a) >> 31) & 1u;")
        self.w("    (void)cf; } }")

    def i_shrd(self, i, b):
        self.i_shld(i, b, True)

    # multiply / divide ------------------------------------------------------
    def i_mul(self, i, b):
        s = i.ops[0]
        sz = s.size
        if sz == 4:
            self.w(f"  {{ u64 p = (u64)eax * {self.rd(s)}; eax = (u32)p; edx = (u32)(p >> 32);")
            if self.live(i):
                self.setcc("MUL", 4, "eax", "edx != 0")
        elif sz == 2:
            self.w(f"  {{ u32 p = (u32)(u16)eax * {self.rd(s)}; eax = (eax & 0xFFFF0000u) | (u16)p; edx = (edx & 0xFFFF0000u) | (p >> 16);")
            if self.live(i):
                self.setcc("MUL", 2, "p", "(p >> 16) != 0")
        else:
            self.w(f"  {{ u32 p = (u32)(u8)eax * {self.rd(s)}; eax = (eax & 0xFFFF0000u) | (u16)p;")
            if self.live(i):
                self.setcc("MUL", 1, "p", "(p >> 8) != 0")
        self.w("  }")

    def i_imul(self, i, b):
        ops = i.ops
        if len(ops) == 1:
            s = ops[0]
            sz = s.size
            if sz == 4:
                self.w(f"  {{ s64 p = (s64)(s32)eax * (s32){self.rd(s)}; eax = (u32)p; edx = (u32)((u64)p >> 32);")
                if self.live(i):
                    self.setcc("MUL", 4, "eax", "p != (s64)(s32)p")
            elif sz == 2:
                self.w(f"  {{ s32 p = (s32)(s16)eax * (s16){self.rd(s)}; eax = (eax & 0xFFFF0000u) | (u16)p; edx = (edx & 0xFFFF0000u) | (u16)(p >> 16);")
                if self.live(i):
                    self.setcc("MUL", 2, "p", "p != (s32)(s16)p")
            else:
                self.w(f"  {{ s32 p = (s32)(s8)eax * (s8){self.rd(s)}; eax = (eax & 0xFFFF0000u) | (u16)p;")
                if self.live(i):
                    self.setcc("MUL", 1, "p", "p != (s32)(s8)p")
            self.w("  }")
            return
        d = ops[0]
        a = ops[1] if len(ops) == 3 else ops[0]
        bb = ops[2] if len(ops) == 3 else ops[1]
        sz = d.size
        S = SST[sz]
        self.w(f"  {{ s64 p = (s64)({S}){self.rd(a)} * (s64)({S}){self.rd(bb, sz)}; {self.wr(d, f'({SZT[sz]})p')}")
        if self.live(i):
            self.setcc("MUL", sz, f"({SZT[sz]})p", f"p != (s64)({S})p")
        self.w("  }")

    def i_div(self, i, b, signed=False):
        s = i.ops[0]
        sz = s.size
        if sz == 4:
            ins = "idivl" if signed else "divl"
            self.w(f"  {{ u32 dv = {self.rd(s)}; __asm__(\"{ins} %2\" : \"+a\"(eax), \"+d\"(edx) : \"r\"(dv)); }}")
        elif sz == 2:
            if signed:
                self.w(f"  {{ s32 n = (s32)(((u32)(u16)edx << 16) | (u16)eax); s16 dv = (s16){self.rd(s)}; s32 q = n / dv, r = n % dv; eax = (eax & 0xFFFF0000u) | (u16)q; edx = (edx & 0xFFFF0000u) | (u16)r; }}")
            else:
                self.w(f"  {{ u32 n = ((u32)(u16)edx << 16) | (u16)eax; u16 dv = {self.rd(s)}; u32 q = n / dv, r = n % dv; eax = (eax & 0xFFFF0000u) | (u16)q; edx = (edx & 0xFFFF0000u) | (u16)r; }}")
        else:
            if signed:
                self.w(f"  {{ s16 n = (s16)eax; s8 dv = (s8){self.rd(s)}; s16 q = n / dv, r = n % dv; eax = (eax & 0xFFFF0000u) | ((u32)(u8)r << 8) | (u8)q; }}")
            else:
                self.w(f"  {{ u16 n = (u16)eax; u8 dv = {self.rd(s)}; u16 q = n / dv, r = n % dv; eax = (eax & 0xFFFF0000u) | ((u32)(u8)r << 8) | (u8)q; }}")
        if self.live(i):
            self.setcc("LOGIC", 4, "eax")

    def i_idiv(self, i, b):
        self.i_div(i, b, True)

    # bit ops ---------------------------------------------------------------
    def bitop(self, i, kind):
        d, s = i.ops
        sz = d.size
        T = SZT[sz]
        bits = sz * 8
        if d.t == "m" and s.t == "r":
            # register bit offset may address outside the operand
            self.w(f"  {{ s32 off = (s32){self.rd(s)}; u32 ad = {self.ea(d)} + (u32)((off >> 3) & ~3); u32 bit = (u32)off & 31u; u32 v = RD32(ad); u32 cf = (v >> bit) & 1u;")
            upd = {"bts": "v | (1u << bit)", "btr": "v & ~(1u << bit)", "btc": "v ^ (1u << bit)"}.get(kind)
            if upd:
                self.w(f"    WR32(ad, {upd});")
        else:
            self.w(f"  {{ u32 bit = (u32){self.rd(s)} & {bits - 1}u; {T} v = {self.rd(d)}; u32 cf = (v >> bit) & 1u;")
            upd = {"bts": f"v | ({T})(1u << bit)", "btr": f"v & ({T})~(1u << bit)", "btc": f"v ^ ({T})(1u << bit)"}.get(kind)
            if upd:
                self.w(f"    {self.wr(d, upd)}")
        if self.live(i):
            if self.live(i, ZF):
                self.setflags_eflags(f"(cc_eflags({CC}) & ~1u) | cf")
            else:
                self.setflags_eflags("cf")
        self.w("    (void)cf; }")

    def i_bt(self, i, b): self.bitop(i, "bt")
    def i_bts(self, i, b): self.bitop(i, "bts")
    def i_btr(self, i, b): self.bitop(i, "btr")
    def i_btc(self, i, b): self.bitop(i, "btc")

    def i_bsf(self, i, b, rev=False):
        d, s = i.ops
        fn = f"(31 - __builtin_clz(v))" if rev else "__builtin_ctz(v)"
        self.w(f"  {{ u32 v = {self.rd(s)}; if (v) {{ {self.wr(d, fn)} }}")
        if self.live(i):
            self.setflags_eflags("v ? 0u : (u32)F_ZF")
        self.w("  }")

    def i_bsr(self, i, b):
        self.i_bsf(i, b, True)

    # string ops ------------------------------------------------------------
    def strsize(self, i):
        return {"b": 1, "w": 2, "d": 4}[i.mn[-1]]

    def i_movsb(self, i, b):
        if any(o.t == "r" and o.reg.startswith("xmm") for o in i.ops):
            if not self.sse(i):
                raise Unsupported(i.mn)
            return
        sz = self.strsize(i)
        if i.rep or i.repne:
            self.w(f"  rep_movs(c, &esi, &edi, &ecx, {sz});")
        else:
            T = SZT[sz]
            rd = {1: "RD8", 2: "RD16", 4: "RD32"}[sz]
            wr = {1: "WR8", 2: "WR16", 4: "WR32"}[sz]
            self.w(f"  {wr}(edi, {rd}(esi)); if (c->df) {{ esi -= {sz}; edi -= {sz}; }} else {{ esi += {sz}; edi += {sz}; }}")

    i_movsw = i_movsb
    i_movsd = i_movsb

    def i_stosb(self, i, b):
        sz = self.strsize(i)
        if i.rep or i.repne:
            self.w(f"  rep_stos(c, eax, &edi, &ecx, {sz});")
        else:
            wr = {1: "WR8", 2: "WR16", 4: "WR32"}[sz]
            self.w(f"  {wr}(edi, eax); edi += c->df ? -{sz} : {sz};")

    i_stosw = i_stosb
    i_stosd = i_stosb

    def i_lodsb(self, i, b):
        sz = self.strsize(i)
        if i.rep:
            self.w(f"  while (ecx) {{ {self.reg_w({1: 'al', 2: 'ax', 4: 'eax'}[sz], {1: 'RD8', 2: 'RD16', 4: 'RD32'}[sz] + '(esi)')} esi += c->df ? -{sz} : {sz}; ecx--; }}")
        else:
            self.w(f"  {self.reg_w({1: 'al', 2: 'ax', 4: 'eax'}[sz], {1: 'RD8', 2: 'RD16', 4: 'RD32'}[sz] + '(esi)')} esi += c->df ? -{sz} : {sz};")

    i_lodsw = i_lodsb
    i_lodsd = i_lodsb

    def i_scasb(self, i, b):
        sz = self.strsize(i)
        si = SZI[sz]
        live = self.live(i)
        if i.rep or i.repne:
            self.w(f"  {{ u32 last; if (rep_scas(c, eax, &edi, &ecx, {sz}, {1 if i.repne else 0}, &last)) {{")
            if live:
                self.w(f"    cc_op = {(OPS['SUB'] << 2) | si}; cc_src = last; cc_dst = (eax - last) & {hx(MASK[sz])}; cc_aux = 0;")
            self.w("  } (void)last; }")
        else:
            rd = {1: "RD8", 2: "RD16", 4: "RD32"}[sz]
            self.w(f"  {{ u32 m = {rd}(edi); edi += c->df ? -{sz} : {sz};")
            if live:
                self.setcc("SUB", sz, f"(eax - m) & {hx(MASK[sz])}", "m")
            self.w("  }")

    i_scasw = i_scasb
    i_scasd = i_scasb

    def i_cmpsb(self, i, b):
        if any(o.t == "r" and o.reg.startswith("xmm") for o in i.ops):
            if not self.sse(i):
                raise Unsupported(i.mn)
            return
        sz = self.strsize(i)
        si = SZI[sz]
        live = self.live(i)
        if i.rep or i.repne:
            self.w(f"  {{ u32 ls, ld; if (rep_cmps(c, &esi, &edi, &ecx, {sz}, {1 if i.repne else 0}, &ls, &ld)) {{")
            if live:
                self.w(f"    cc_op = {(OPS['SUB'] << 2) | si}; cc_src = ld; cc_dst = (ls - ld) & {hx(MASK[sz])}; cc_aux = 0;")
            self.w("  } (void)ls; (void)ld; }")
        else:
            rd = {1: "RD8", 2: "RD16", 4: "RD32"}[sz]
            self.w(f"  {{ u32 ls = {rd}(esi), ld = {rd}(edi); esi += c->df ? -{sz} : {sz}; edi += c->df ? -{sz} : {sz};")
            if live:
                self.setcc("SUB", sz, f"(ls - ld) & {hx(MASK[sz])}", "ld")
            self.w("  }")

    i_cmpsw = i_cmpsb
    i_cmpsd = i_cmpsb

    # misc ------------------------------------------------------------------
    def i_cpuid(self, i, b):
        self.w("  rt_cpuid(&eax, &ebx, &ecx, &edx);")

    def i_xgetbv(self, i, b):
        self.w("  eax = 3; edx = 0;")   # x87+SSE state enabled, no AVX

    def i_rdtsc(self, i, b):
        self.w("  { u64 t = __rdtsc(); eax = (u32)t; edx = (u32)(t >> 32); }")

    # ---------------------------------------------------------------- SSE
    def xmm(self, o):
        if o.t == "r" and o.reg.startswith("xmm"):
            return f"c->xmm[{int(o.reg[3:])}]"
        return None

    def sse(self, i):
        mn = i.mn
        ops = i.ops
        d = ops[0]
        s = ops[1] if len(ops) > 1 else None
        X = self.xmm

        def ld128(o):
            if X(o):
                return f"{X(o)}.i"
            return f"_mm_loadu_si128((const __m128i *)(uintptr_t){self.ea(o)})"

        def st128(o, v):
            if X(o):
                return f"{X(o)}.i = {v};"
            return f"_mm_storeu_si128((__m128i *)(uintptr_t){self.ea(o)}, {v});"

        if mn in ("movdqa", "movdqu", "movups", "movaps", "movapd", "movupd"):
            self.w(f"  {st128(d, ld128(s))}")
            return True
        if mn in ("pxor", "xorps", "xorpd"):
            self.w(f"  {st128(d, f'_mm_xor_si128({ld128(d)}, {ld128(s)})')}")
            return True
        if mn in ("por", "orps", "orpd"):
            self.w(f"  {st128(d, f'_mm_or_si128({ld128(d)}, {ld128(s)})')}")
            return True
        if mn in ("pand", "andps", "andpd"):
            self.w(f"  {st128(d, f'_mm_and_si128({ld128(d)}, {ld128(s)})')}")
            return True
        if mn in ("pandn", "andnps", "andnpd"):
            self.w(f"  {st128(d, f'_mm_andnot_si128({ld128(d)}, {ld128(s)})')}")
            return True
        if mn == "pcmpeqb":
            self.w(f"  {st128(d, f'_mm_cmpeq_epi8({ld128(d)}, {ld128(s)})')}")
            return True
        if mn == "pcmpeqd":
            self.w(f"  {st128(d, f'_mm_cmpeq_epi32({ld128(d)}, {ld128(s)})')}")
            return True
        if mn == "psubd":
            self.w(f"  {st128(d, f'_mm_sub_epi32({ld128(d)}, {ld128(s)})')}")
            return True
        if mn == "pmovmskb":
            self.w(f"  {self.wr(d, f'(u32)_mm_movemask_epi8({ld128(s)})')}")
            return True
        if mn == "pshufd":
            self.w(f"  {st128(d, f'_mm_shuffle_epi32({ld128(s)}, {ops[2].imm})')}")
            return True
        if mn == "pshuflw":
            self.w(f"  {st128(d, f'_mm_shufflelo_epi16({ld128(s)}, {ops[2].imm})')}")
            return True
        if mn == "palignr":
            self.w(f"  {st128(d, f'_mm_alignr_epi8({ld128(d)}, {ld128(s)}, {ops[2].imm})')}")
            return True
        if mn in ("psrlq", "psllq", "psrldq", "pslldq", "psrld", "pslld", "psrlw", "psllw") and s.t == "i":
            fn = {"psrlq": "_mm_srli_epi64", "psllq": "_mm_slli_epi64", "psrldq": "_mm_srli_si128", "pslldq": "_mm_slli_si128",
                  "psrld": "_mm_srli_epi32", "pslld": "_mm_slli_epi32", "psrlw": "_mm_srli_epi16", "psllw": "_mm_slli_epi16"}[mn]
            self.w(f"  {st128(d, f'{fn}({ld128(d)}, {s.imm})')}")
            return True
        if mn == "pextrw":
            self.w(f"  {self.wr(d, f'(u32)_mm_extract_epi16({ld128(s)}, {ops[2].imm})')}")
            return True
        if mn == "pcmpistri":
            self.w(f"  {{ __m128i a_ = {ld128(d)}, b_ = {ld128(s)}; ecx = (u32)_mm_cmpistri(a_, b_, {ops[2].imm});")
            self.setflags_eflags(f"(_mm_cmpistrc(a_, b_, {ops[2].imm}) ? F_CF : 0) | (_mm_cmpistrz(a_, b_, {ops[2].imm}) ? F_ZF : 0) | (_mm_cmpistrs(a_, b_, {ops[2].imm}) ? F_SF : 0) | (_mm_cmpistro(a_, b_, {ops[2].imm}) ? F_OF : 0)")
            self.w("  }")
            return True
        if mn == "movd":
            if X(d):
                self.w(f"  {X(d)}.i = _mm_cvtsi32_si128((int){self.rd(s, 4)});")
            elif X(s):
                self.w(f"  {self.wr(d, f'(u32)_mm_cvtsi128_si32({X(s)}.i)', 4)}")
            else:
                return False
            return True
        if mn == "movq":
            if X(d) and X(s):
                self.w(f"  {X(d)}.i = _mm_move_epi64({X(s)}.i);")
            elif X(d):
                self.w(f"  {X(d)}.i = _mm_loadl_epi64((const __m128i *)(uintptr_t){self.ea(s)});")
            elif X(s):
                self.w(f"  _mm_storel_epi64((__m128i *)(uintptr_t){self.ea(d)}, {X(s)}.i);")
            else:
                return False
            return True
        if mn in ("movsd", "movlpd") and (X(d) or X(s)):
            if X(d) and X(s):
                self.w(f"  {X(d)}.f64[0] = {X(s)}.f64[0];")
            elif X(d):
                self.w(f"  {X(d)}.f64[0] = RDF64({self.ea(s)});" + ("" if mn == "movlpd" else f" {X(d)}.f64[1] = 0;"))
            else:
                self.w(f"  WRF64({self.ea(d)}, {X(s)}.f64[0]);")
            return True
        if mn in ("addsd", "subsd", "mulsd", "divsd"):
            op = {"addsd": "+", "subsd": "-", "mulsd": "*", "divsd": "/"}[mn]
            src = f"{X(s)}.f64[0]" if X(s) else f"RDF64({self.ea(s)})"
            self.w(f"  {X(d)}.f64[0] = {X(d)}.f64[0] {op} {src};")
            return True
        if mn in ("addpd", "subpd", "mulpd", "divpd"):
            fn = {"addpd": "_mm_add_pd", "subpd": "_mm_sub_pd", "mulpd": "_mm_mul_pd", "divpd": "_mm_div_pd"}[mn]
            src = f"{X(s)}.d" if X(s) else f"_mm_loadu_pd((const double *)(uintptr_t){self.ea(s)})"
            self.w(f"  {X(d)}.d = {fn}({X(d)}.d, {src});")
            return True
        if mn in ("mulps",):
            src = f"{X(s)}.f" if X(s) else f"_mm_loadu_ps((const float *)(uintptr_t){self.ea(s)})"
            self.w(f"  {X(d)}.f = _mm_mul_ps({X(d)}.f, {src});")
            return True
        if mn in ("unpcklpd", "unpckhpd", "movlhps"):
            fn = {"unpcklpd": "_mm_unpacklo_pd", "unpckhpd": "_mm_unpackhi_pd", "movlhps": "_mm_unpacklo_pd"}[mn]
            src = f"{X(s)}.d" if X(s) else f"_mm_loadu_pd((const double *)(uintptr_t){self.ea(s)})"
            self.w(f"  {X(d)}.d = {fn}({X(d)}.d, {src});")
            return True
        if mn == "cvtsi2sd":
            self.w(f"  {X(d)}.f64[0] = (double)(s32){self.rd(s, 4)};")
            return True
        if mn == "cvttsd2si":
            src = f"{X(s)}.f64[0]" if X(s) else f"RDF64({self.ea(s)})"
            self.w(f"  {self.wr(d, f'(u32)_mm_cvttsd_si32(_mm_set_sd({src}))', 4)}")
            return True
        if mn in ("ucomisd", "comisd"):
            src = f"{X(s)}.f64[0]" if X(s) else f"RDF64({self.ea(s)})"
            self.w(f"  {{ double a_ = {X(d)}.f64[0], b_ = {src};")
            self.setflags_eflags("(a_ != a_ || b_ != b_) ? (F_ZF | F_PF | F_CF) : a_ < b_ ? F_CF : a_ == b_ ? F_ZF : 0")
            self.w("  }")
            return True
        if mn == "stmxcsr":
            self.w(f"  WR32({self.ea(d)}, c->mxcsr);")
            return True
        if mn == "ldmxcsr":
            self.w(f"  c->mxcsr = RD32({self.ea(d)});")
            return True
        return False

    # ---------------------------------------------------------------- x87
    def x87(self, i):
        bs = i.bytes
        k = 0
        while k < len(bs) and not (0xD8 <= bs[k] <= 0xDF):
            k += 1
        if k >= len(bs) - 1:
            return False
        op, modrm = bs[k], bs[k + 1]
        reg = (modrm >> 3) & 7
        mod = modrm >> 6
        rm = modrm & 7
        mem = next((o for o in i.ops if o.t == "m"), None)
        W = self.w
        arith = ["+", "*", "cmp", "cmpp", "-", "r-", "/", "r/"]

        def arith_st0(kind, src):
            if kind == "cmp":
                W(f"  fcmp(c, ST(0), {src});")
            elif kind == "cmpp":
                W(f"  fcmp(c, ST(0), {src}); fpop(c);")
            elif kind.startswith("r"):
                W(f"  ST(0) = ({src}) {kind[1]} ST(0);")
            else:
                W(f"  ST(0) = ST(0) {kind} ({src});")

        if mod != 3:
            if mem is None:
                return False
            a = self.ea(mem)
            if op in (0xD8, 0xDC, 0xDA, 0xDE):
                src = {0xD8: f"(double)RDF32({a})", 0xDC: f"RDF64({a})", 0xDA: f"(double)(s32)RD32({a})", 0xDE: f"(double)(s16)RD16({a})"}[op]
                arith_st0(arith[reg], src)
                return True
            if op == 0xD9:
                if reg == 0: W(f"  {{ double v = (double)RDF32({a}); fpush(c, v); }}"); return True
                if reg == 2: W(f"  WRF32({a}, ST(0));"); return True
                if reg == 3: W(f"  WRF32({a}, ST(0)); fpop(c);"); return True
                if reg == 5: W(f"  c->fcw = RD16({a});"); return True
                if reg == 7: W(f"  WR16({a}, c->fcw);"); return True
                if reg == 4: W(f"  c->fcw = RD16({a}); c->fsw = RD16({a} + 4); c->top = (c->fsw >> 11) & 7; c->ftw = RD16({a} + 8);"); return True
                if reg == 6: W(f"  WR32({a}, c->fcw); WR32({a} + 4, fstsw(c)); WR32({a} + 8, c->ftw); WR32({a} + 12, 0); WR32({a} + 16, 0); WR32({a} + 20, 0); WR32({a} + 24, 0);"); return True
                return False
            if op == 0xDB:
                if reg == 0: W(f"  {{ double v = (double)(s32)RD32({a}); fpush(c, v); }}"); return True
                if reg == 1: W(f"  WR32({a}, (u32)(s32)trunc(ST(0))); fpop(c);"); return True
                if reg == 2: W(f"  WR32({a}, (u32)fist32(c, ST(0)));"); return True
                if reg == 3: W(f"  WR32({a}, (u32)fist32(c, ST(0))); fpop(c);"); return True
                if reg == 5: W(f"  {{ double v = rt_ld80({a}); fpush(c, v); }}"); return True
                if reg == 7: W(f"  rt_st80({a}, ST(0)); fpop(c);"); return True
                return False
            if op == 0xDD:
                if reg == 0: W(f"  {{ double v = RDF64({a}); fpush(c, v); }}"); return True
                if reg == 1: W(f"  WR64({a}, (u64)(s64)trunc(ST(0))); fpop(c);"); return True
                if reg == 2: W(f"  WRF64({a}, ST(0));"); return True
                if reg == 3: W(f"  WRF64({a}, ST(0)); fpop(c);"); return True
                if reg == 4: W(f"  rt_frstor(c, {a});"); return True
                if reg == 6: W(f"  rt_fnsave(c, {a});"); return True
                if reg == 7: W(f"  WR16({a}, fstsw(c));"); return True
                return False
            if op == 0xDF:
                if reg == 0: W(f"  {{ double v = (double)(s16)RD16({a}); fpush(c, v); }}"); return True
                if reg == 1: W(f"  WR16({a}, (u16)(s16)trunc(ST(0))); fpop(c);"); return True
                if reg == 2: W(f"  WR16({a}, (u16)fist16(c, ST(0)));"); return True
                if reg == 3: W(f"  WR16({a}, (u16)fist16(c, ST(0))); fpop(c);"); return True
                if reg == 5: W(f"  {{ double v = (double)(s64)RD64({a}); fpush(c, v); }}"); return True
                if reg == 7: W(f"  WR64({a}, (u64)fist64(c, ST(0))); fpop(c);"); return True
                if reg == 6: W(f"  rt_fbstp({a}, ST(0)); fpop(c);"); return True
                return False
            return False
        # register forms
        n = rm
        if op == 0xD8:
            arith_st0(arith[reg], f"ST({n})")
            return True
        if op == 0xDC:
            k2 = ["+", "*", "cmp", "cmpp", "r-", "-", "r/", "/"][reg]
            if k2 == "cmp": W(f"  fcmp(c, ST(0), ST({n}));"); return True
            if k2 == "cmpp": W(f"  fcmp(c, ST(0), ST({n})); fpop(c);"); return True
            if k2.startswith("r"): W(f"  ST({n}) = ST(0) {k2[1]} ST({n});")
            else: W(f"  ST({n}) = ST({n}) {k2} ST(0);")
            return True
        if op == 0xDE:
            if modrm == 0xD9: W("  fcmp(c, ST(0), ST(1)); fpop(c); fpop(c);"); return True
            k2 = ["+", "*", "cmp", "cmpp", "r-", "-", "r/", "/"][reg]
            if k2 in ("cmp", "cmpp"): W(f"  fcmp(c, ST(0), ST({n})); fpop(c);"); return True
            if k2.startswith("r"): W(f"  ST({n}) = ST(0) {k2[1]} ST({n}); fpop(c);")
            else: W(f"  ST({n}) = ST({n}) {k2} ST(0); fpop(c);")
            return True
        if op == 0xD9:
            if reg == 0: W(f"  {{ double v = ST({n}); fpush(c, v); }}"); return True
            if reg == 1: W(f"  {{ double v = ST(0); ST(0) = ST({n}); ST({n}) = v; }}"); return True
            simple = {
                0xD0: "", 0xE0: "ST(0) = -ST(0);", 0xE1: "ST(0) = fabs(ST(0));", 0xE4: "fcmp(c, ST(0), 0.0);",
                0xE5: "fxam(c);", 0xE8: "fpush(c, 1.0);", 0xE9: "fpush(c, 3.321928094887362347870);",
                0xEA: "fpush(c, 1.442695040888963407360);", 0xEB: "fpush(c, 3.141592653589793238463);",
                0xEC: "fpush(c, 0.301029995663981195214);", 0xED: "fpush(c, 0.693147180559945309417);",
                0xEE: "fpush(c, 0.0);", 0xF0: "ST(0) = exp2(ST(0)) - 1.0;",
                0xF1: "{ double v = ST(1) * log2(ST(0)); fpop(c); ST(0) = v; }",
                0xF2: "ST(0) = tan(ST(0)); fpush(c, 1.0); c->fsw &= ~0x400;",
                0xF3: "{ double v = atan2(ST(1), ST(0)); fpop(c); ST(0) = v; }",
                0xF5: "ST(0) = fprem(c, ST(0), ST(1), 1);", 0xF6: "c->top = (c->top - 1) & 7;", 0xF7: "c->top = (c->top + 1) & 7;",
                0xF8: "ST(0) = fprem(c, ST(0), ST(1), 0);", 0xF9: "{ double v = ST(1) * log2(ST(0) + 1.0); fpop(c); ST(0) = v; }",
                0xFA: "ST(0) = sqrt(ST(0));", 0xFB: "{ double v = ST(0); ST(0) = sin(v); fpush(c, cos(v)); c->fsw &= ~0x400; }",
                0xFC: "ST(0) = fround(c, ST(0));", 0xFD: "ST(0) = ldexp(ST(0), (int)trunc(ST(1)));",
                0xFE: "ST(0) = sin(ST(0)); c->fsw &= ~0x400;", 0xFF: "ST(0) = cos(ST(0)); c->fsw &= ~0x400;",
                0xF4: "{ double v = ST(0); int e; double m = frexp(v, &e); ST(0) = (double)(e - 1); fpush(c, m * 2.0); }",
            }
            if modrm in simple:
                W("  " + simple[modrm])
                return True
            return False
        if op == 0xDA:
            if modrm == 0xE9: W("  fcmp(c, ST(0), ST(1)); fpop(c); fpop(c);"); return True
            cnd = ["b", "e", "be", "p"][reg] if reg < 4 else None
            if cnd: W(f"  if ({self.cond(cnd)}) ST(0) = ST({n});"); return True
            return False
        if op == 0xDB:
            if modrm == 0xE2: W("  c->fsw &= 0x7F00;"); return True
            if modrm == 0xE3: W("  c->fcw = 0x37F; c->fsw = 0; c->top = 0; c->ftw = 0xFFFF;"); return True
            if reg < 4:
                cnd = ["ae", "ne", "a", "np"][reg]
                W(f"  if ({self.cond(cnd)}) ST(0) = ST({n});")
                return True
            if reg in (5, 6):
                W(f"  {{ double a_ = ST(0), b_ = ST({n});")
                self.setflags_eflags("(a_ != a_ || b_ != b_) ? (F_ZF | F_PF | F_CF) : a_ < b_ ? F_CF : a_ == b_ ? F_ZF : 0")
                W("  }")
                return True
            return False
        if op == 0xDD:
            if reg == 0: W(f"  c->ftw |= 3u << (((c->top + {n}) & 7) * 2);"); return True
            if reg == 2: W(f"  ST({n}) = ST(0);"); return True
            if reg == 3: W(f"  ST({n}) = ST(0); fpop(c);"); return True
            if reg == 4: W(f"  fcmp(c, ST(0), ST({n}));"); return True
            if reg == 5: W(f"  fcmp(c, ST(0), ST({n})); fpop(c);"); return True
            return False
        if op == 0xDF:
            if modrm == 0xE0: W("  eax = (eax & 0xFFFF0000u) | fstsw(c);"); return True
            if reg in (5, 6):
                W(f"  {{ double a_ = ST(0), b_ = ST({n});")
                self.setflags_eflags("(a_ != a_ || b_ != b_) ? (F_ZF | F_PF | F_CF) : a_ < b_ ? F_CF : a_ == b_ ? F_ZF : 0")
                W("  fpop(c); }")
                return True
            return False
        return False


def _install_sse():
    names = ["movdqa", "movdqu", "movups", "movaps", "movapd", "movupd", "pxor", "xorps", "xorpd", "por", "orps", "orpd",
             "pand", "andps", "andpd", "pandn", "andnps", "andnpd", "pcmpeqb", "pcmpeqd", "psubd", "pmovmskb", "pshufd",
             "pshuflw", "palignr", "psrlq", "psllq", "psrldq", "pslldq", "psrld", "pslld", "psrlw", "psllw", "pextrw",
             "pcmpistri", "movd", "movq", "movlpd", "addsd", "subsd", "mulsd", "divsd", "addpd", "subpd", "mulpd",
             "divpd", "mulps", "unpcklpd", "unpckhpd", "movlhps", "cvtsi2sd", "cvttsd2si", "ucomisd", "comisd",
             "stmxcsr", "ldmxcsr"]

    def mk(n):
        def h(self, i, b):
            if not self.sse(i):
                raise Unsupported(n)
        return h
    for n in names:
        setattr(FuncGen, "i_" + n, mk(n))


_install_sse()
# movsd/cmpsd are shared between string and SSE forms; restore string handlers
FuncGen.i_movsd = FuncGen.i_movsb
FuncGen.i_cmpsd = FuncGen.i_cmpsb
