"""Static recompiler driver: trafficgiant.exe -> C sources in gen/.

usage: python -I main.py <exe> <outdir> [<runtime_dir>]
"""
import os
import re
import sys
import time
import collections

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from analysis import Image, Analyzer          # noqa: E402
from codegen import FuncGen, fname, hx        # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
ORDINALS = {("dsound", 1): "DirectSoundCreate", ("comctl32", 17): "InitCommonControls"}
FILES = 48


def dllkey(dll):
    return dll.lower().replace(".dll", "").replace(".drv", "")


def load_sigs():
    sigs = {}
    for line in open(os.path.join(HERE, "stdcall_sigs.txt")):
        dll, sym = line.split()
        if sym.startswith("__imp_"):
            continue
        m = re.match(r"_(\w+)@(\d+)$", sym)
        if m:
            sigs[(dll, m.group(1))] = int(m.group(2))
    return sigs


def main():
    exe, out = sys.argv[1], sys.argv[2]
    rtdir = sys.argv[3] if len(sys.argv) > 3 else os.path.join(HERE, "..", "runtime")
    os.makedirs(out, exist_ok=True)
    t0 = time.time()
    img = Image(exe)
    an = Analyzer(img)
    funcs = an.run()
    print(f"analysis: {len(funcs)} functions in {time.time() - t0:.1f}s")

    # ---- imports --------------------------------------------------------
    sigs = load_sigs()
    custom = set()
    for fn in os.listdir(rtdir):
        if fn.endswith(".c"):
            for m in re.finditer(r"\bHLE\((\w+),\s*(\w+)\)", open(os.path.join(rtdir, fn), encoding="utf-8").read()):
                custom.add((m.group(1), m.group(2)))
    imports = {}      # iat addr -> symbol
    imp_rows = []
    for iat, (dll, name) in sorted(img.imports.items()):
        dk = dllkey(dll)
        real = name
        if name.startswith("ord"):
            real = ORDINALS.get((dk, int(name[3:])), name)
        sym = f"hle_{dk}_{real}"
        imports[iat] = sym
        nbytes = sigs.get((dk, real))
        conv = "stdcall" if nbytes is not None else "cdecl"
        imp_rows.append((iat, dll, real, name, sym, nbytes if nbytes is not None else 0, conv, (dk, real) in custom))

    # thunks: functions that are just "jmp [iat]"
    thunks = {}
    for e, f in funcs.items():
        i = an.insn(e)
        if i and i.mn == "jmp" and i.ops and i.ops[0].t == "m" and i.ops[0].base is None and i.ops[0].index is None:
            if i.ops[0].disp in imports:
                thunks[e] = imports[i.ops[0].disp]
    ctx = dict(entries=set(funcs), interior=an.interior_entries, imports=imports, thunks=thunks)

    # guest functions replaced by hand-written native code: OVERRIDE(0xADDR) in runtime/*.c
    overrides = {}
    for fn in os.listdir(rtdir):
        if fn.endswith(".c"):
            for m in re.finditer(r"\bOVERRIDE\((0x[0-9A-Fa-f]+)\)", open(os.path.join(rtdir, fn), encoding="utf-8").read()):
                overrides[int(m.group(1), 16)] = "ovr_" + m.group(1)
    missing = [hex(a) for a in overrides if a not in funcs]
    if missing:
        raise SystemExit(f"OVERRIDE of addresses that are not function entries: {missing}")

    # ---- codegen ----------------------------------------------------------
    unsupported = collections.Counter()
    bodies = []
    for e in sorted(funcs):
        if e in overrides:
            bodies.append((e, f"void LIFTED {fname(e)}(CPU *c) {{ {overrides[e]}(c); }}"))
            # keep the original lifted body as ORIG_<addr> so an override can wrap it
            g = FuncGen(an, funcs[e], ctx)
            bodies.append((e, g.gen().replace(f"void LIFTED {fname(e)}(", f"void LIFTED ORIG_{fname(e)[2:]}(", 1)))
            continue
        g = FuncGen(an, funcs[e], ctx)
        bodies.append((e, g.gen()))
        for m in g.unsupported:
            unsupported[m] += 1
    print("unsupported mnemonics (functions affected):", dict(unsupported))

    with open(os.path.join(out, "funcs.h"), "w") as fh:
        fh.write('#pragma once\n#include "cpu.h"\n')
        for e in sorted(funcs):
            fh.write(f"void LIFTED {fname(e)}(CPU *c);\n")
        for row in imp_rows:
            fh.write(f"void LIFTED {row[4]}(CPU *c);\n")
        for sym in sorted(overrides.values()):
            fh.write(f"void LIFTED {sym}(CPU *c);\n")
        for e in sorted(overrides):
            fh.write(f"void LIFTED ORIG_{e:08X}(CPU *c);\n")

    per = (len(bodies) + FILES - 1) // FILES
    for k in range(FILES):
        chunk = bodies[k * per:(k + 1) * per]
        with open(os.path.join(out, f"lifted_{k:02d}.c"), "w") as fh:
            fh.write('#include "funcs.h"\n#pragma clang diagnostic ignored "-Wunused-label"\n')
            fh.write('#pragma clang diagnostic ignored "-Wunused-variable"\n#pragma clang diagnostic ignored "-Wunused-but-set-variable"\n\n')
            for e, body in chunk:
                fh.write(body)
                fh.write("\n\n")

    # function table (sorted) and interior-entry owners
    with open(os.path.join(out, "ftable.c"), "w") as fh:
        fh.write('#include "funcs.h"\n#include "rt.h"\n')
        fh.write("const FEntry g_ftable[] = {\n")
        for e in sorted(funcs):
            flag = 1 if e in an.interior_entries else 0
            fh.write(f"  {{{hx(e)}, {fname(e)}, {flag}}},\n")
        fh.write("};\nconst int g_ftable_n = sizeof g_ftable / sizeof g_ftable[0];\n")
        pairs = []
        for f in funcs.values():
            if f.landing:
                for a in f.insn_addrs:
                    if a in an.interior_entries:
                        pairs.append((a, f.entry))
        pairs.sort()
        fh.write("const u32 g_owner_pairs[][2] = {\n")
        for a, o in pairs:
            fh.write(f"  {{{hx(a)}, {hx(o)}}},\n")
        fh.write("  {0, 0}};\n")
        fh.write(f"const int g_owner_n = {len(pairs)};\n")
        fh.write(f"const u32 g_image_base = {hx(img.base)}, g_image_size = {hx(img.size)}, g_entry = {hx(img.entry)};\n")
        secs = ",\n".join(f'  {{{hx(s["va"])}, {hx(s["vsize"])}, {hx(s["chars"])}}}' for s in img.sections)
        fh.write(f"const SecInfo g_sections[] = {{\n{secs}\n}};\nconst int g_nsections = {len(img.sections)};\n")

    # import table + automatic pass-through HLE for everything not hand-written
    with open(os.path.join(out, "imports.c"), "w") as fh:
        fh.write('#include "funcs.h"\n#include "rt.h"\n\n')
        for iat, dll, real, name, sym, nb, conv, is_custom in imp_rows:
            if is_custom:
                continue
            idx = imp_rows.index((iat, dll, real, name, sym, nb, conv, is_custom))
            if conv == "stdcall":
                fh.write(f"void LIFTED {sym}(CPU *c) {{ rt_passthrough(c, {idx}, {nb // 4}, 1); }}\n")
            else:
                fh.write(f"void LIFTED {sym}(CPU *c) {{ rt_passthrough(c, {idx}, 24, 0); }}\n")
        fh.write("\nImportEntry g_imports[] = {\n")
        for iat, dll, real, name, sym, nb, conv, is_custom in imp_rows:
            ordv = int(name[3:]) if name.startswith("ord") else 0
            fh.write(f'  {{{hx(iat)}, "{dll}", "{real}", {ordv}, {sym}, {nb // 4}, {1 if conv == "stdcall" else 0}, 0}},\n')
        fh.write("};\nconst int g_nimports = sizeof g_imports / sizeof g_imports[0];\n")

    # raw image for the loader
    with open(os.path.join(out, "image.bin"), "wb") as fh:
        fh.write(img.mem)
    with open(os.path.join(out, "image.S"), "w") as fh:
        fh.write('.section .rdata,"dr"\n.globl _g_image_data\n.p2align 4\n_g_image_data:\n.incbin "image.bin"\n')

    nins = sum(len(b.insns) for f in funcs.values() for b in f.blocks.values())
    print(f"emitted {len(funcs)} functions / {nins} instructions, {len(imp_rows)} imports "
          f"({sum(1 for r in imp_rows if r[7])} hand-written HLE), {len(thunks)} import thunks, "
          f"{len(an.interior_entries)} landing entries, {time.time() - t0:.1f}s")
    missing = [f"{r[1]}!{r[2]}" for r in imp_rows if r[6] == "cdecl"]
    print("imports treated as cdecl/variadic:", missing)


if __name__ == "__main__":
    main()
