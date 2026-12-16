"""Post a key press or click to the windows of a process.
usage: sendkey.py exe (esc | key VK | click x y | rclick x y | vclick x y W H | wheel x y delta | rdrag x0 y0 dx dy steps | ldrag x0 y0 x1 y1 steps | realdrag x0 y0 x1 y1 steps)
realdrag: real left button (SendInput), only while the game window is in the foreground (DirectInput reads the real mouse).
vclick: (x, y) in the game's virtual W x H display, mapped into the aspect-correct viewport on the primary monitor."""
import sys, ctypes, ctypes.wintypes as W, subprocess, time
u32 = ctypes.windll.user32
ctypes.windll.shcore.SetProcessDpiAwareness(2)
name = sys.argv[1].lower()
pids = set()
for line in subprocess.run(["tasklist", "/fo", "csv", "/nh"], capture_output=True, text=True).stdout.splitlines():
    f = [x.strip('"') for x in line.split('","')]
    if f and f[0].lower() == name: pids.add(int(f[1]))
wins = []
@ctypes.WINFUNCTYPE(W.BOOL, W.HWND, W.LPARAM)
def cb(h, l):
    pid = W.DWORD(); u32.GetWindowThreadProcessId(h, ctypes.byref(pid))
    if pid.value in pids and u32.IsWindowVisible(h): wins.append(h)
    return True
u32.EnumWindows(cb, 0)
for h in wins:
    if sys.argv[2] == "esc":
        u32.PostMessageW(h, 0x100, 0x1B, 0x00010001); time.sleep(0.05); u32.PostMessageW(h, 0x101, 0x1B, 0xC0010001)
    elif sys.argv[2] == "key":
        vk = int(sys.argv[3], 0)
        u32.PostMessageW(h, 0x100, vk, 1); time.sleep(0.05); u32.PostMessageW(h, 0x101, vk, 0xC0000001)
    elif sys.argv[2] == "wheel":      # screen coordinates; WM_MOUSEWHEEL carries them
        x, y, d = int(sys.argv[3]), int(sys.argv[4]), int(sys.argv[5])
        u32.PostMessageW(h, 0x20A, (d & 0xFFFF) << 16, (y << 16) | x)
    elif sys.argv[2] == "realdrag":
        if u32.GetForegroundWindow() not in wins: print("game window not in the foreground: nothing sent"); break
        x0, y0, x1, y1, n = (int(v) for v in sys.argv[3:8])
        pt = W.POINT(0, 0); u32.ClientToScreen(h, ctypes.byref(pt))
        def btn(flag): u32.mouse_event(flag, 0, 0, 0, 0)
        u32.SetCursorPos(pt.x + x0, pt.y + y0); time.sleep(0.3)
        btn(0x0002); time.sleep(0.3)
        for k in range(1, n + 1):     # relative moves: DirectInput sees mouse motion, not cursor warps
            u32.mouse_event(0x0001, (x1 - x0) // n, (y1 - y0) // n, 0, 0); time.sleep(0.05)
        time.sleep(0.3); btn(0x0004); time.sleep(0.2)
        break
    elif sys.argv[2] == "ldrag":      # client coordinates: left button down at (x0,y0), real cursor moved to (x1,y1), up
        x0, y0, x1, y1, n = (int(v) for v in sys.argv[3:8])
        pt = W.POINT(0, 0); u32.ClientToScreen(h, ctypes.byref(pt))
        u32.SetCursorPos(pt.x + x0, pt.y + y0); time.sleep(0.2)
        u32.PostMessageW(h, 0x200, 0, (y0 << 16) | x0); time.sleep(0.1); u32.PostMessageW(h, 0x201, 1, (y0 << 16) | x0); time.sleep(0.2)
        for k in range(1, n + 1):
            x, y = x0 + (x1 - x0) * k // n, y0 + (y1 - y0) * k // n
            u32.SetCursorPos(pt.x + x, pt.y + y); u32.PostMessageW(h, 0x200, 1, (y << 16) | x); time.sleep(0.05)
        time.sleep(0.3); u32.PostMessageW(h, 0x202, 0, (y1 << 16) | x1)
    elif sys.argv[2] == "rdrag":      # client coordinates: right button down, move in steps, up
        x, y, dx, dy, n = (int(v) for v in sys.argv[3:8])
        pt = W.POINT(x, y); u32.ClientToScreen(h, ctypes.byref(pt)); u32.SetCursorPos(pt.x, pt.y); time.sleep(0.2)
        u32.PostMessageW(h, 0x200, 0, (y << 16) | x); time.sleep(0.1); u32.PostMessageW(h, 0x204, 2, (y << 16) | x); time.sleep(0.2)
        for k in range(1, n + 1):     # the game warps the cursor back to where the drag began each frame
            u32.SetCursorPos(pt.x + dx // n, pt.y + dy // n)
            u32.PostMessageW(h, 0x200, 2, ((y + dy // n) << 16) | (x + dx // n)); time.sleep(0.05)
        time.sleep(0.2); u32.PostMessageW(h, 0x205, 0, ((y + dy) << 16) | (x + dx))
    else:
        x, y = int(sys.argv[3]), int(sys.argv[4])
        if sys.argv[2] == "vclick":
            W_, H_ = int(sys.argv[5]), int(sys.argv[6]); mw, mh = u32.GetSystemMetrics(0), u32.GetSystemMetrics(1)
            s = min(mw / W_, mh / H_); ox, oy = (mw - W_ * s) / 2, (mh - H_ * s) / 2
            x, y = int(ox + (x + 0.5) * s), int(oy + (y + 0.5) * s)
        lp = (y << 16) | x
        dn, up, mk = (0x204, 0x205, 2) if sys.argv[2] == "rclick" else (0x201, 0x202, 1)
        u32.PostMessageW(h, 0x200, 0, lp); u32.PostMessageW(h, dn, mk, lp); time.sleep(0.05); u32.PostMessageW(h, up, 0, lp)
print("sent to", [hex(h) for h in wins])
