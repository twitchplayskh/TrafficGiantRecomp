"""shot4k.py out.png [x0 y0 x1 y1] : DPI-aware capture of a screen region (default: primary monitor)."""
import sys, ctypes
ctypes.windll.shcore.SetProcessDpiAwareness(2)
from PIL import ImageGrab
box = tuple(int(v) for v in sys.argv[2:6]) if len(sys.argv) >= 6 else None
if box is None:
    u = ctypes.windll.user32
    box = (0, 0, u.GetSystemMetrics(0), u.GetSystemMetrics(1))
im = ImageGrab.grab(bbox=box, all_screens=True)
im.save(sys.argv[1])
print(im.size)
