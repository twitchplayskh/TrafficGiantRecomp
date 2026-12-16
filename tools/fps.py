"""Measure visible update rate: grab a screen region repeatedly, count changes per second.
usage: fps.py exe_name seconds"""
import sys, time, ctypes, ctypes.wintypes as W, subprocess
from PIL import ImageGrab, ImageChops
ctypes.windll.shcore.SetProcessDpiAwareness(2)
u32 = ctypes.windll.user32
name, secs = sys.argv[1].lower(), float(sys.argv[2])
pids = set()
for line in subprocess.run(["tasklist", "/fo", "csv", "/nh"], capture_output=True, text=True).stdout.splitlines():
    f = [x.strip('"') for x in line.split('","')]
    if f and f[0].lower() == name: pids.add(int(f[1]))
wins = []
@ctypes.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)
def cb(h, l):
    pid = W.DWORD(); u32.GetWindowThreadProcessId(h, ctypes.byref(pid))
    if pid.value in pids and u32.IsWindowVisible(h):
        r = W.RECT(); u32.GetWindowRect(h, ctypes.byref(r)); wins.append(r)
    return True
u32.EnumWindows(cb, 0)
r = max(wins, key=lambda r: (r.right - r.left) * (r.bottom - r.top))
cx, cy = (r.left + r.right) // 2, (r.top + r.bottom) // 3
box = (cx - 200, cy - 150, cx + 200, cy + 150)
prev = ImageGrab.grab(bbox=box, all_screens=True); t0 = time.perf_counter(); n = changes = 0
while time.perf_counter() - t0 < secs:
    cur = ImageGrab.grab(bbox=box, all_screens=True); n += 1
    if ImageChops.difference(prev, cur).getbbox(): changes += 1
    prev = cur
dt = time.perf_counter() - t0
print(f"{name}: samples/s={n/dt:.1f} visible updates/s={changes/dt:.1f}")
