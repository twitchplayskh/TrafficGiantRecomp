"""dis.py exe addr [count] : disassemble the lifted function(s) containing addr (around it)."""
import sys, pickle, os
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'lifter'))
from analysis import Image, Analyzer
from x86dec import decode
cache = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'build', 'funcs.pkl')
img = Image(sys.argv[1])
if os.path.exists(cache):
    funcs = pickle.load(open(cache, 'rb'))
else:
    an = Analyzer(img, log=lambda *a: None); fs = an.run()
    funcs = {e: sorted(f.insn_addrs) for e, f in fs.items()}
    pickle.dump(funcs, open(cache, 'wb'))
a = int(sys.argv[2], 16); n = int(sys.argv[3]) if len(sys.argv) > 3 else 40
owners = [e for e, ins in funcs.items() if a in set(ins)]
print("owners:", [hex(e) for e in owners])
if owners:
    ins = funcs[min(owners, key=lambda e: len(funcs[e]))]
    k = ins.index(a)
    for x in ins[max(0, k - n): k + n]:
        i = decode(img.read(x, 16), x)
        print(("=> " if x == a else "   ") + str(i))
