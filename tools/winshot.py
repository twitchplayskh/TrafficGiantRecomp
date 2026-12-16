"""Capture the top-level windows of a process (by exe name) via PrintWindow."""
import sys, ctypes, ctypes.wintypes as W, subprocess
from PIL import Image
u32, g32, k32 = ctypes.windll.user32, ctypes.windll.gdi32, ctypes.windll.kernel32
ctypes.windll.shcore.SetProcessDpiAwareness(2)
name, out = sys.argv[1].lower(), sys.argv[2]
pids = set()
for line in subprocess.run(["tasklist", "/fo", "csv", "/nh"], capture_output=True, text=True).stdout.splitlines():
    f = [x.strip('"') for x in line.split('","')]
    if f and f[0].lower() == name: pids.add(int(f[1]))
wins = []
@ctypes.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)
def cb(h, l):
    pid = W.DWORD(); u32.GetWindowThreadProcessId(h, ctypes.byref(pid))
    if pid.value in pids and u32.IsWindowVisible(h):
        r = W.RECT(); u32.GetWindowRect(h, ctypes.byref(r))
        t = ctypes.create_unicode_buffer(256); u32.GetWindowTextW(h, t, 256)
        wins.append((h, r.right - r.left, r.bottom - r.top, t.value))
    return True
u32.EnumWindows(cb, 0)
print("pids", pids, "windows", [(hex(h), w, hh, t) for h, w, hh, t in wins])
if len(sys.argv) > 3 and sys.argv[3] == "screen":
    from PIL import ImageGrab
    h, w, hh, t = sorted(wins, key=lambda x: -x[1] * x[2])[0]
    if len(sys.argv) > 4: u32.SetForegroundWindow(h)
    import time; time.sleep(0.5)
    r = W.RECT(); u32.GetWindowRect(h, ctypes.byref(r))
    ImageGrab.grab(bbox=(r.left, r.top, r.right, r.bottom), all_screens=True).save(out)
    print("saved (screen)", out, t); sys.exit(0)
for n, (h, w, hh, t) in enumerate(sorted(wins, key=lambda x: -x[1] * x[2])[:1]):
    hdc = u32.GetWindowDC(h); mdc = g32.CreateCompatibleDC(hdc); bmp = g32.CreateCompatibleBitmap(hdc, w, hh)
    g32.SelectObject(mdc, bmp); u32.PrintWindow(h, mdc, 2)
    class BIH(ctypes.Structure):
        _fields_ = [("a", W.DWORD), ("w", W.LONG), ("h", W.LONG), ("p", W.WORD), ("b", W.WORD), ("c", W.DWORD), ("s", W.DWORD), ("x", W.LONG), ("y", W.LONG), ("u", W.DWORD), ("i", W.DWORD)]
    bi = BIH(ctypes.sizeof(BIH), w, -hh, 1, 32, 0, 0, 0, 0, 0, 0)
    buf = ctypes.create_string_buffer(w * hh * 4)
    g32.GetDIBits(mdc, bmp, 0, hh, buf, ctypes.byref(bi), 0)
    Image.frombuffer("RGBA", (w, hh), buf, "raw", "BGRA", 0, 1).convert("RGB").save(out)
    print("saved", out, w, hh, t)
