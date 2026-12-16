"""refs.py exe hexval [hexval...] : list instructions (in lifted functions) whose text mentions any value."""
import os, sys, pickle
sys.path.insert(0, os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'lifter'))
from analysis import Image
from x86dec import decode
img = Image(sys.argv[1])
funcs = pickle.load(open(os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), 'build', 'funcs.pkl'), 'rb'))
pats = ['0x%x' % int(v, 16) for v in sys.argv[2:]]
seen = set()
for e, ins in sorted(funcs.items()):
    for x in ins:
        if x in seen: continue
        seen.add(x)
        t = str(decode(img.read(x, 16), x))
        if any(p in t for p in pats): print('%08x %08x  %s' % (e, x, t))
