"""Compact x86-32 instruction decoding on top of Capstone.

Each decoded instruction is reduced to an `Insn` with plain-Python operands so
that the rest of the lifter (CFG builder, flag liveness, C codegen) never has to
touch Capstone objects.
"""
import capstone
from capstone import x86_const as X

_md = capstone.Cs(capstone.CS_ARCH_X86, capstone.CS_MODE_32)
_md.detail = True

REG32 = ["eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi"]

# Map capstone register names -> (base32, kind) where kind is one of
#   'd' 32-bit, 'w' low 16, 'l' low 8, 'h' bits 8..15
_GPR = {}
for r in REG32:
    _GPR[r] = (r, "d")
    _GPR[r[1:]] = (r, "w")
for a, b in (("al", "eax"), ("cl", "ecx"), ("dl", "edx"), ("bl", "ebx")):
    _GPR[a] = (b, "l")
for a, b in (("ah", "eax"), ("ch", "ecx"), ("dh", "edx"), ("bh", "ebx")):
    _GPR[a] = (b, "h")


class Op:
    __slots__ = ("t", "size", "reg", "imm", "seg", "base", "index", "scale", "disp")

    def __init__(self, t, size):
        self.t = t          # 'r', 'i', 'm'
        self.size = size    # bytes
        self.reg = None
        self.imm = None
        self.seg = None
        self.base = None
        self.index = None
        self.scale = 1
        self.disp = 0

    def __repr__(self):
        if self.t == "r":
            return f"R({self.reg})"
        if self.t == "i":
            return f"I({self.imm:#x})"
        return f"M{self.size}({self.seg}:{self.base}+{self.index}*{self.scale}+{self.disp:#x})"


class Insn:
    __slots__ = ("addr", "size", "mn", "id", "ops", "rep", "repne", "lock", "text", "bytes")

    def __init__(self):
        self.rep = self.repne = self.lock = False

    @property
    def next(self):
        return self.addr + self.size

    def __repr__(self):
        return f"{self.addr:08x}: {self.text}"


def _regname(r):
    return _md.reg_name(r) if r else None


def decode(code, addr):
    """Decode one instruction from bytes `code` at virtual address `addr`.
    Returns Insn or None if the bytes are not a valid instruction."""
    try:
        ins = next(_md.disasm(code, addr, 1))
    except StopIteration:
        return None
    i = Insn()
    i.addr = ins.address
    i.size = ins.size
    i.id = ins.id
    i.bytes = bytes(ins.bytes)
    mn = ins.mnemonic
    pre = ins.prefix
    if X.X86_PREFIX_LOCK in pre:
        i.lock = True
    if X.X86_PREFIX_REP in pre:
        i.rep = True
    if X.X86_PREFIX_REPNE in pre:
        i.repne = True
    # capstone folds rep prefixes into the mnemonic ("rep movsd"); strip them
    for p in ("lock ", "rep ", "repe ", "repne ", "repz ", "repnz ", "bnd ", "notrack "):
        if mn.startswith(p):
            mn = mn[len(p):]
    i.mn = mn
    i.text = f"{ins.mnemonic} {ins.op_str}".strip()
    ops = []
    for o in ins.operands:
        if o.type == X.X86_OP_REG:
            op = Op("r", o.size)
            op.reg = _regname(o.reg)
        elif o.type == X.X86_OP_IMM:
            op = Op("i", o.size)
            op.imm = o.imm & 0xFFFFFFFF
        elif o.type == X.X86_OP_MEM:
            op = Op("m", o.size)
            m = o.mem
            op.seg = _regname(m.segment)
            op.base = _regname(m.base)
            op.index = _regname(m.index)
            op.scale = m.scale
            op.disp = m.disp & 0xFFFFFFFF
        else:
            return None
        ops.append(op)
    i.ops = ops
    return i


def gpr(name):
    return _GPR.get(name)


# ---- control-flow classification -------------------------------------------------
JCC = {
    "jo", "jno", "jb", "jae", "je", "jne", "jbe", "ja",
    "js", "jns", "jp", "jnp", "jl", "jge", "jle", "jg",
}
LOOPS = {"loop", "loope", "loopne", "jecxz", "jcxz"}

# Instructions that are never produced by a compiler for user-mode code; if a
# candidate function contains them it is almost certainly data misread as code.
SUSPICIOUS = {
    "in", "out", "insb", "insd", "insw", "outsb", "outsd", "outsw", "hlt", "cli", "sti",
    "iretd", "iret", "retf", "ljmp", "lcall", "lds", "les", "lfs", "lgs", "lss",
    "arpl", "bound", "into", "int1", "sidt", "sgdt", "lidt", "lgdt", "sldt", "lar", "lsl",
    "clts", "invd", "wbinvd", "syscall", "sysret", "sysenter", "sysexit", "salc",
    "aaa", "aas", "aam", "aad", "daa", "das", "icebp", "verr", "verw", "smsw", "lmsw",
    "rdmsr", "wrmsr", "ud0", "ud1",
}


def is_jcc(i):
    return i.mn in JCC


def is_uncond_jmp(i):
    return i.mn == "jmp"


def is_call(i):
    return i.mn == "call"


def is_ret(i):
    return i.mn in ("ret", "retn")


def is_terminator(i):
    return i.mn in ("jmp", "ret", "retn", "int3", "ud2", "hlt") or i.mn in JCC or i.mn in LOOPS
