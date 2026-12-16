"""Program analysis: PE image model, function discovery and CFG recovery."""
import struct
import pefile
from x86dec import decode, is_jcc, JCC, LOOPS, SUSPICIOUS


class Image:
    def __init__(self, path):
        self.pe = pe = pefile.PE(path)
        self.base = pe.OPTIONAL_HEADER.ImageBase
        self.entry = self.base + pe.OPTIONAL_HEADER.AddressOfEntryPoint
        self.size = pe.OPTIONAL_HEADER.SizeOfImage
        self.sections = []
        mem = bytearray(self.size)
        hdr = pe.get_data(0, pe.OPTIONAL_HEADER.SizeOfHeaders)
        mem[: len(hdr)] = hdr
        for s in pe.sections:
            raw = s.get_data()[: max(s.Misc_VirtualSize, 0) or s.SizeOfRawData]
            raw = raw[: s.Misc_VirtualSize] if s.Misc_VirtualSize else raw
            mem[s.VirtualAddress: s.VirtualAddress + len(raw)] = raw
            self.sections.append(dict(
                name=s.Name.rstrip(b"\0").decode(errors="replace"),
                va=self.base + s.VirtualAddress,
                vsize=max(s.Misc_VirtualSize, s.SizeOfRawData),
                rsize=len(raw),
                code=bool(s.Characteristics & 0x20),
                write=bool(s.Characteristics & 0x80000000),
                chars=s.Characteristics,
            ))
        self.mem = bytes(mem)
        self.code_ranges = [(s["va"], s["va"] + s["vsize"]) for s in self.sections if s["code"]]
        # imports: IAT slot address -> (dll, name)
        self.imports = {}
        for imp in pe.DIRECTORY_ENTRY_IMPORT:
            dll = imp.dll.decode()
            for f in imp.imports:
                name = f.name.decode() if f.name else f"ord{f.ordinal}"
                self.imports[f.address] = (dll, name)

    def in_image(self, va):
        return self.base <= va < self.base + self.size

    def is_code(self, va):
        for a, b in self.code_ranges:
            if a <= va < b:
                return True
        return False

    def read(self, va, n):
        o = va - self.base
        return self.mem[o: o + n]

    def u32(self, va):
        o = va - self.base
        if o < 0 or o + 4 > len(self.mem):
            return None
        return struct.unpack_from("<I", self.mem, o)[0]

    def u8(self, va):
        o = va - self.base
        if o < 0 or o >= len(self.mem):
            return None
        return self.mem[o]


class Block:
    __slots__ = ("start", "insns", "succs", "term", "jt", "preds")

    def __init__(self, start):
        self.start = start
        self.insns = []
        self.succs = []      # intra-procedural successor block addresses
        self.term = None     # 'jcc','jmp','ret','tail','ijmp','jt','fall','trap','tailimp'
        self.jt = None       # jump table targets
        self.preds = []

    @property
    def end(self):
        return self.insns[-1].next if self.insns else self.start


class Function:
    def __init__(self, entry):
        self.entry = entry
        self.blocks = {}
        self.calls = set()        # direct call targets
        self.bad = False          # contains invalid / suspicious instructions
        self.insn_addrs = set()
        self.has_seh = False      # writes fs:[0]
        self.landing = False


class Analyzer:
    def __init__(self, img, log=print):
        self.img = img
        self.log = log
        self.cache = {}
        self.entries = set()
        self.funcs = {}
        self.noreturn_imports = {"ExitProcess", "ExitThread", "FatalAppExitA", "TerminateProcess", "_exit", "exit", "abort"}
        self.jt_tables = set()
        self.all_insn = set()
        self.call_targets = set()
        self._ct_sorted = []

    # ---------------------------------------------------------------- decoding
    def insn(self, va):
        i = self.cache.get(va)
        if i is None and va not in self.cache:
            if not self.img.is_code(va):
                self.cache[va] = None
                return None
            i = decode(self.img.read(va, 16), va)
            self.cache[va] = i
        return i

    def import_at(self, va):
        return self.img.imports.get(va)

    def call_target_kind(self, i):
        """For call/jmp returns ('direct', va) | ('import', (dll,name)) | ('indirect', None)."""
        o = i.ops[0] if i.ops else None
        if o is None:
            return ("indirect", None)
        if o.t == "i":
            return ("direct", o.imm)
        if o.t == "m" and o.base is None and o.index is None and o.seg in (None, "ds"):
            imp = self.import_at(o.disp)
            if imp:
                return ("import", imp)
        return ("indirect", None)

    def is_noreturn_call(self, i):
        k, t = self.call_target_kind(i)
        if k == "import":
            return t[1] in self.noreturn_imports
        if k == "direct":
            # thunk "jmp [iat]"
            j = self.insn(t)
            if j and j.mn == "jmp":
                k2, t2 = self.call_target_kind(j)
                if k2 == "import":
                    return t2[1] in self.noreturn_imports
        return False

    # ----------------------------------------------------------- jump tables
    def jump_table(self, blk_insns, i, fentry):
        o = i.ops[0]
        table = None
        if o.t == "m" and o.index and o.scale == 4 and o.base is None:
            table = o.disp
            idx_reg = o.index
        elif o.t == "r":
            # mov reg, [idx*4 + table] ; jmp reg
            for p in reversed(blk_insns[:-1]):
                if p.mn == "mov" and p.ops[0].t == "r" and p.ops[0].reg == o.reg and p.ops[1].t == "m":
                    m = p.ops[1]
                    if m.index and m.scale == 4 and m.base is None:
                        table = m.disp
                        idx_reg = m.index
                    break
        if table is None or not self.img.in_image(table):
            return None
        # bound from a preceding "cmp idx, N ; ja"
        bound = None
        for p in reversed(blk_insns[:-1]):
            if p.mn == "cmp" and p.ops[0].t == "r" and p.ops[1].t == "i":
                bound = p.ops[1].imm + 1
                break
        targets = []
        n = 0
        while True:
            if bound is not None and n >= bound:
                break
            if bound is None and n >= 512:
                break
            v = self.img.u32(table + 4 * n)
            if v is None or not self.img.is_code(v):
                break
            if bound is None and (table + 4 * n) in self.jt_tables and n > 0:
                break
            targets.append(v)
            n += 1
        if not targets:
            return None
        self.jt_tables.add(table)
        return targets

    def is_tail_target(self, entry, t):
        """A direct jmp to another entry is a tail call only when the target is a
        real function start (call target / program entry) or lies outside the
        span [entry, next call-target start). Otherwise it is an ordinary
        intra-procedural jump into code that happens to also be an EH entry."""
        if t not in self.entries:
            return False
        if t in self.call_targets or t == self.img.entry or t < entry:
            return True
        import bisect
        ct = self._ct_sorted
        k = bisect.bisect_right(ct, entry)
        nxt = ct[k] if k < len(ct) else 1 << 32
        return t >= nxt

    # ------------------------------------------------------------ CFG building
    def build(self, entry):
        f = Function(entry)
        leaders = {entry}
        work = [entry]
        seen = set()
        # pass 1: discover instructions & leaders
        while work:
            va = work.pop()
            while True:
                if va in seen:
                    break
                i = self.insn(va)
                if i is None:
                    f.bad = True
                    break
                seen.add(va)
                if i.mn in SUSPICIOUS:
                    f.bad = True
                if any(op.t == "m" and op.seg == "fs" for op in i.ops) and i.mn == "mov" and i.ops[0].t == "m":
                    f.has_seh = True
                mn = i.mn
                if mn in JCC or mn in LOOPS:
                    t = i.ops[0].imm
                    if self.img.is_code(t):
                        leaders.add(t); work.append(t)
                    leaders.add(i.next)
                    va = i.next
                    continue
                if mn == "jmp":
                    k, t = self.call_target_kind(i)
                    if k == "direct" and self.img.is_code(t) and not self.is_tail_target(entry, t):
                        leaders.add(t); work.append(t)
                    elif k == "indirect":
                        blk = self._linear_back(i.addr, seen)
                        tg = self.jump_table(blk, i, entry)
                        if tg:
                            for t in tg:
                                leaders.add(t); work.append(t)
                    break
                if mn in ("ret", "retn", "int3", "ud2", "hlt"):
                    break
                if mn == "call":
                    k, t = self.call_target_kind(i)
                    if k == "direct" and self.img.is_code(t):
                        f.calls.add(t)
                        self.call_targets.add(t)
                    if self.is_noreturn_call(i):
                        break
                va = i.next
        f.insn_addrs = seen
        # pass 2: form blocks
        for L in sorted(leaders):
            if L not in seen:
                continue
            b = Block(L)
            va = L
            while True:
                i = self.insn(va)
                if i is None or va not in seen:
                    b.term = "trap"
                    break
                b.insns.append(i)
                mn = i.mn
                if mn in JCC or mn in LOOPS:
                    b.term = "jcc"
                    t = i.ops[0].imm
                    b.succs = [t, i.next] if t in seen else [i.next]
                    if t not in seen:
                        b.term = "jcc_out"
                    break
                if mn == "jmp":
                    k, t = self.call_target_kind(i)
                    if k == "direct":
                        if t in seen and not self.is_tail_target(entry, t):
                            b.term = "jmp"; b.succs = [t]
                        elif t in self.entries or self.img.is_code(t):
                            b.term = "tail"
                        else:
                            b.term = "trap"
                    elif k == "import":
                        b.term = "tailimp"
                    else:
                        tg = self.jump_table(b.insns, i, entry)
                        if tg:
                            b.term = "jt"; b.jt = tg; b.succs = sorted(set(t for t in tg if t in seen))
                        else:
                            b.term = "ijmp"
                    break
                if mn in ("ret", "retn"):
                    b.term = "ret"; break
                if mn in ("int3", "ud2", "hlt"):
                    b.term = "trap"; break
                if mn == "call" and self.is_noreturn_call(i):
                    b.term = "noret"; break
                if i.next in leaders:
                    b.term = "fall"; b.succs = [i.next]
                    break
                va = i.next
                if va not in seen:
                    b.term = "trap"; break
            f.blocks[L] = b
        for b in f.blocks.values():
            for s in b.succs:
                if s in f.blocks:
                    f.blocks[s].preds.append(b.start)
        return f

    def _linear_back(self, va, seen):
        """Instructions of the straight-line run ending at va (for jump-table pattern matching)."""
        out = []
        a = va
        # walk backwards over decoded instructions by scanning the cache
        for back in range(1, 40):
            cand = None
            for ln in range(1, 16):
                p = self.cache.get(a - ln)
                if p is not None and p.next == a and (a - ln) in seen:
                    cand = p
                    break
            if cand is None:
                break
            out.append(cand)
            a = cand.addr
        out.reverse()
        out.append(self.insn(va))
        return out

    # ------------------------------------------------------- candidate scanning
    def scan_data_pointers(self):
        cands = set()
        for s in self.img.sections:
            if s["code"]:
                continue
            va, end = s["va"], s["va"] + s["rsize"]
            for a in range(va, end - 3, 4):
                v = self.img.u32(a)
                if v and self.img.is_code(v):
                    cands.add(v)
        return cands

    def scan_code_section_pointers(self):
        """Pointer tables embedded in code sections (merged .rdata, vtables, CRT
        initializer tables). Bytes covered by decoded instructions or by jump
        tables are skipped."""
        covered = set()
        for a in self.all_insn:
            i = self.cache.get(a)
            if i:
                covered.update(range(a, a + i.size))
        for t in self.jt_tables:
            n = 0
            while True:
                v = self.img.u32(t + 4 * n)
                if v is None or not self.img.is_code(v) or n > 512:
                    break
                covered.update(range(t + 4 * n, t + 4 * n + 4))
                n += 1
        cands = set()
        for s in self.img.sections:
            if not s["code"]:
                continue
            for a in range(s["va"], s["va"] + s["rsize"] - 3, 4):
                if a in covered or a + 3 in covered:
                    continue
                v = self.img.u32(a)
                if v and self.img.is_code(v):
                    cands.add(v)
        self.log(f"code-section pointer candidates: {len(cands)}")
        return cands

    def scan_code_immediates(self, funcs):
        cands = set()
        for f in funcs:
            for a in f.insn_addrs:
                i = self.cache.get(a)
                if not i:
                    continue
                if i.mn in ("push", "mov", "lea", "cmp") or (i.mn == "mov" and i.ops[0].t == "m"):
                    for o in i.ops:
                        if o.t == "i" and self.img.is_code(o.imm):
                            cands.add(o.imm)
                        if i.mn == "mov" and o.t == "m" and o.base is None and o.index is None:
                            pass
        return cands

    def plausible(self, va):
        """Reject candidate entries that are obviously not code."""
        i = self.insn(va)
        if i is None or i.mn in SUSPICIOUS or i.mn in ("int3", "nop", "add") and i.bytes[:2] == b"\0\0":
            return False
        if i.mn == "int3":
            return False
        return True

    def run(self):
        img = self.img
        self.entries.add(img.entry)
        roots = [img.entry]
        # functions referenced by data (vtables, message maps, EH tables, callbacks)
        data_cands = self.scan_data_pointers()
        rounds = 0
        last_n = -1
        self.scanned_code = False
        pending = set(roots)
        speculative = set(c for c in data_cands if self.plausible(c))
        while pending or speculative:
            rounds += 1
            # first drain sure entries (call targets) — they are never rejected
            while pending:
                e = pending.pop()
                if e in self.funcs:
                    continue
                f = self.build(e)
                self.funcs[e] = f
                self.all_insn |= f.insn_addrs
                for t in f.calls:
                    if t not in self.funcs and t not in pending:
                        self.entries.add(t)
                        pending.add(t)
            # then speculative ones: keep only if clean
            new_spec = set()
            if speculative:
                for e in sorted(speculative):
                    if e in self.funcs:
                        continue
                    self.entries.add(e)
                    f = self.build(e)
                    if f.bad or self._overlaps_badly(e):
                        self.entries.discard(e)
                        continue
                    self.funcs[e] = f
                    self.all_insn |= f.insn_addrs
                    for t in f.calls:
                        if t not in self.funcs:
                            self.entries.add(t)
                            pending.add(t)
                speculative = set()
            if not pending and not self.scanned_code:
                self.scanned_code = True
                for cnd in self.scan_code_section_pointers():
                    if cnd not in self.funcs and self.plausible(cnd):
                        new_spec.add(cnd)
            if not pending:
                imm = self.scan_code_immediates(list(self.funcs.values()))
                for c in imm:
                    if c not in self.funcs and c not in self.entries and self.plausible(c):
                        new_spec.add(c)
                speculative = new_spec
            self.log(f"round {rounds}: {len(self.funcs)} functions")
            if len(self.funcs) == last_n and not pending and self.scanned_code:
                break
            last_n = len(self.funcs)
            if rounds > 30:
                break
        # Rebuild every function once more now that the entry set is final, so
        # direct jumps to other entries are consistently treated as tail calls.
        self._ct_sorted = sorted(self.call_targets | {self.img.entry})
        final = {}
        for e in sorted(self.funcs):
            final[e] = self.build(e)
        self.funcs = final
        self._mark_landing()
        return self.funcs

    def _overlaps_badly(self, va):
        """True if va lies strictly inside an instruction of an existing function."""
        for ln in range(1, 15):
            p = self.cache.get(va - ln)
            if p is not None and p.next > va:
                # va is in the middle of a decoded instruction of some function?
                return p.addr in self.all_insn
        return False

    def _mark_landing(self):
        """A function needs a non-local landing pad if one of its interior
        blocks is also a lifted entry (EH handler, __except body, continuation)."""
        entryset = set(self.funcs)
        self.interior_entries = set()
        for f in self.funcs.values():
            for a in f.insn_addrs:
                if a != f.entry and a in entryset:
                    f.landing = True
                    self.interior_entries.add(a)
