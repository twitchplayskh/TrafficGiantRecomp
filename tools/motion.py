"""motion.py out.txt secs x0 y0 x1 y1 : grab a screen region repeatedly and report how often it changes."""
import sys, time, ctypes
ctypes.windll.shcore.SetProcessDpiAwareness(2)
from PIL import ImageGrab, ImageChops
secs = float(sys.argv[2]); box = tuple(int(v) for v in sys.argv[3:7])
prev = None; grabs = changes = 0; t0 = time.time(); stamps = []
while time.time() - t0 < secs:
    im = ImageGrab.grab(bbox=box)
    grabs += 1
    if prev is not None:
        d = ImageChops.difference(im, prev).getbbox()
        if d: changes += 1; stamps.append(round(time.time() - t0, 2))
    prev = im
dur = time.time() - t0
open(sys.argv[1], 'w').write("grabs/s=%.1f changes/s=%.1f\n%s\n" % (grabs / dur, changes / dur, stamps[:40]))
print(open(sys.argv[1]).read())
