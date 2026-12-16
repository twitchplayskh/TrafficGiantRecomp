"""xref.py exe 'string' : find code referencing a string (push/mov imm), print surrounding disassembly."""
import os, sys, struct
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'lifter'))
from analysis import Image
from x86dec import decode
img = Image(sys.argv[1])
needle = sys.argv[2].encode()
o = img.mem.find(needle)
sa = img.base + o
print("string at", hex(sa))
pat = struct.pack('<I', sa)
p = 0
while True:
    p = img.mem.find(pat, p + 1)
    if p < 0: break
    va = img.base + p
    if not img.is_code(va): continue
    print("ref at", hex(va))
    a = va - int(sys.argv[3] if len(sys.argv) > 3 else 60)
    # resync by decoding from a few starts
    for start in range(a, a + 16):
        seq = []; x = start
        while x < va + 30:
            i = decode(img.read(x, 16), x)
            if not i: break
            seq.append(i); x = i.next
        if any(i.addr <= va < i.next for i in seq) and any(i.addr == va - 1 or i.addr == va - 3 or (i.addr < va < i.next) for i in seq):
            for i in seq: print("   ", i)
            break
