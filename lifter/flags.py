"""Per-instruction flag def/use and CFG-wide backward liveness.

Liveness is what drives lazy flag generation: a flag-producing instruction only
emits its cc_* update if some flag it defines is read before being redefined.
"""
CF, PF, AF, ZF, SF, OF = 1, 2, 4, 8, 16, 32
ALL = 63

COND_USE = {
    "o": OF, "no": OF, "b": CF, "ae": CF, "e": ZF, "ne": ZF, "be": CF | ZF, "a": CF | ZF,
    "s": SF, "ns": SF, "p": PF, "np": PF, "l": SF | OF, "ge": SF | OF, "le": ZF | SF | OF, "g": ZF | SF | OF,
}
COND_ALIAS = {"c": "b", "nc": "ae", "z": "e", "nz": "ne", "na": "be", "nbe": "a", "nae": "b", "nb": "ae",
              "pe": "p", "po": "np", "nge": "l", "nl": "ge", "ng": "le", "nle": "g"}
COND_IDX = {"o": 0, "no": 1, "b": 2, "ae": 3, "e": 4, "ne": 5, "be": 6, "a": 7,
            "s": 8, "ns": 9, "p": 10, "np": 11, "l": 12, "ge": 13, "le": 14, "g": 15}


def cond_of(mn):
    for p in ("j", "set", "cmov", "fcmov"):
        if mn.startswith(p) and mn not in ("jmp", "jecxz", "jcxz"):
            c = mn[len(p):]
            c = COND_ALIAS.get(c, c)
            if c in COND_IDX:
                return c
    return None


def def_use(i):
    """Return (must_def, may_def, use) flag masks."""
    mn = i.mn
    c = cond_of(mn)
    if c and not mn.startswith("fcmov"):
        return 0, 0, COND_USE[c]
    if mn.startswith("fcmov"):
        return 0, 0, 0  # uses x87 flags via fcomi (not used by this binary)
    if mn in ("add", "sub", "cmp", "and", "or", "xor", "test", "neg", "xadd", "cmpxchg"):
        return ALL, 0, 0
    if mn in ("adc", "sbb"):
        return ALL, 0, CF
    if mn in ("inc", "dec"):
        return ALL & ~CF, 0, 0
    if mn in ("shl", "sal", "shr", "sar", "shld", "shrd"):
        cnt = i.ops[-1]
        if cnt.t == "i":
            return (ALL, 0, 0) if (cnt.imm & 31) else (0, 0, 0)
        return 0, ALL, 0
    if mn in ("rol", "ror"):
        cnt = i.ops[-1] if len(i.ops) > 1 else None
        if cnt is not None and cnt.t == "i":
            return (CF | OF, 0, 0) if (cnt.imm & 31) else (0, 0, 0)
        return 0, CF | OF, 0
    if mn in ("rcl", "rcr"):
        return 0, CF | OF, CF
    if mn in ("mul", "imul", "div", "idiv", "bsf", "bsr", "popfd", "popf"):
        return ALL, 0, 0
    if mn in ("bt", "bts", "btr", "btc"):
        return ALL & ~ZF, 0, 0
    if mn == "sahf":
        return CF | PF | AF | ZF | SF, 0, 0
    if mn in ("lahf",):
        return 0, 0, CF | PF | AF | ZF | SF
    if mn in ("pushfd", "pushf"):
        return 0, 0, ALL
    if mn in ("clc", "stc"):
        return CF, 0, 0
    if mn == "cmc":
        return CF, 0, CF
    if mn in ("loope", "loopne"):
        return 0, 0, ZF
    if mn in ("scasb", "scasw", "scasd", "cmpsb", "cmpsw", "cmpsd") and not any(o.t == "r" and o.reg.startswith("xmm") for o in i.ops):
        if i.rep or i.repne:
            return 0, ALL, 0
        return ALL, 0, 0
    if mn in ("ucomisd", "comisd", "ucomiss", "comiss", "pcmpistri"):
        return ALL, 0, 0
    if mn in ("call",):
        return ALL, 0, 0           # flags are dead across calls (cdecl/stdcall ABI)
    return 0, 0, 0


def liveness(func, succ_override=None):
    """Return dict insn_addr -> live-after mask for every instruction in func."""
    blocks = func.blocks
    du = {}
    for b in blocks.values():
        for i in b.insns:
            du[i.addr] = def_use(i)
    live_in = {a: 0 for a in blocks}
    changed = True
    order = sorted(blocks, reverse=True)
    while changed:
        changed = False
        for a in order:
            b = blocks[a]
            out = 0
            for s in b.succs:
                out |= live_in.get(s, 0)
            live = out
            for i in reversed(b.insns):
                d, m, u = du[i.addr]
                live = (live & ~d) | u
            if live != live_in[a]:
                live_in[a] = live
                changed = True
    after = {}
    for a, b in blocks.items():
        out = 0
        for s in b.succs:
            out |= live_in.get(s, 0)
        live = out
        for i in reversed(b.insns):
            after[i.addr] = live
            d, m, u = du[i.addr]
            live = (live & ~d) | u
    return after, live_in
