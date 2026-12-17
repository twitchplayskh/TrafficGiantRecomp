#!/usr/bin/env python3
"""Traffic Giant recomp launcher: builds the game from the user's own copy, then starts it.

Nothing of the original game is shipped. The launcher
  1. finds the game folder (saved choice, the Steam install, a GOG install, or the user picks it),
  2. checks that its trafficgiant.exe is the version the recomp was made for (SHA-256),
  3. runs tools/build.py: the EXE's code is lifted to C, compiled and linked;
     trafficgiant_recomp.exe goes to <this folder>\\game,
  4. starts game\\trafficgiant_recomp.exe in the game folder (the game reads its data from there).
The game folder is not changed by the launcher or the build; the game itself keeps its saves and
options there, as the original does.

On macOS the launcher runs inside "Traffic Giant Recomp.app": the build uses Apple's clang (the
Xcode Command Line Tools) and goes to ~/Library/Application Support/Traffic Giant Recomp, and the
game is a native Apple Silicon program on the runtime library the app carries.

usage: launcher.py                     window
       launcher.py --game DIR [--build] [--play] [--rebuild]     no window"""
import argparse, glob, hashlib, json, os, subprocess, sys, threading

# tools\ holds dev helpers named like standard modules (dis.py): keep it off the import path
_HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:] = [p for p in sys.path if os.path.normcase(os.path.abspath(p or '.')) != os.path.normcase(_HERE)]

def _updater():
    """tools/updater.py, loaded by file name (tools\\ is not on the import path)"""
    import importlib.util
    if 'updater' not in sys.modules:
        spec = importlib.util.spec_from_file_location('updater', os.path.join(_HERE, 'updater.py'))
        m = importlib.util.module_from_spec(spec); sys.modules['updater'] = m; spec.loader.exec_module(m)
    return sys.modules['updater']

VERSION = '1.0.0'   # this release; the launcher offers any newer GitHub release (tools/updater.py)

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
MAC = sys.platform == 'darwin'
# where builds and settings go: next to the launcher on Windows; on macOS outside the app bundle
WORK = os.path.join(os.path.expanduser('~'), 'Library', 'Application Support', 'Traffic Giant Recomp') if MAC else ROOT
GAME_SHA = os.path.join(ROOT, 'tools', 'game.sha256')   # the trafficgiant.exe the recomp is made for
EXE_NAME, OUT_NAME = 'trafficgiant.exe', 'trafficgiant_recomp' if MAC else 'trafficgiant_recomp.exe'
STEAM_APPID = '672710'
OUT = os.path.join(WORK, 'game')
SETTINGS = os.path.join(WORK, 'launcher.json')
STAMP = os.path.join(OUT, 'build_stamp.json')

def recipe_sha():
    """the SHA-256 of the supported trafficgiant.exe (Steam release)"""
    try:
        with open(GAME_SHA) as f: return f.read().split()[0].lower()
    except (OSError, IndexError):
        return None

def file_sha(p):
    h = hashlib.sha256()
    with open(p, 'rb') as f:
        for b in iter(lambda: f.read(1 << 20), b''): h.update(b)
    return h.hexdigest()

def tree_sha():
    """the inputs of a build that ship with the launcher: rebuilt when any of them changes"""
    h = hashlib.sha256()
    files = [GAME_SHA] + sorted(glob.glob(os.path.join(ROOT, 'runtime', '**', '*.*'), recursive=True)) + \
            sorted(glob.glob(os.path.join(ROOT, 'lifter', '*.*'))) + \
            [os.path.join(ROOT, 'tools', 'build.py'), os.path.join(ROOT, 'tools_copyres.py'),
             os.path.join(ROOT, 'tools', 'build_port.py')] + \
            sorted(glob.glob(os.path.join(ROOT, 'runtime-lib', 'lib', '*.a')))
    for p in files:
        if os.path.isfile(p):
            h.update(os.path.relpath(p, ROOT).encode()); h.update(str(os.path.getsize(p)).encode())
            h.update(str(int(os.path.getmtime(p))).encode())
    return h.hexdigest()

# ---------------------------------------------------------------- finding the game
def steam_game_dirs(steams):
    """Traffic Giant's folder in each Steam library of these Steam installs (by the app manifest)"""
    import re
    libs, found = [], []
    for steam in steams:
        libs.append(steam)
        vdf = os.path.join(steam, 'steamapps', 'libraryfolders.vdf')
        if os.path.exists(vdf):
            libs += [p.replace('\\\\', '\\') for p in re.findall(r'"path"\s+"([^"]+)"', open(vdf, errors='replace').read())]
    for l in dict.fromkeys(os.path.normpath(x) for x in libs):
        acf = os.path.join(l, 'steamapps', f'appmanifest_{STEAM_APPID}.acf')
        name = 'Traffic Giant'
        if os.path.exists(acf):
            m = re.search(r'"installdir"\s+"([^"]+)"', open(acf, errors='replace').read())
            if m: name = m.group(1)
        found.append(os.path.join(l, 'steamapps', 'common', name))
    return found

def mac_candidates():
    """macOS: Steam's own library (the game is a Windows one, so it is there only when Steam was made
    to fetch it), Steam inside CrossOver or Whisky bottles, and a copy in Applications or Documents"""
    home = os.path.expanduser('~')
    steams = [os.path.join(home, 'Library', 'Application Support', 'Steam')]
    for bottles in (os.path.join(home, 'Library', 'Application Support', 'CrossOver', 'Bottles'),
                    os.path.join(home, 'Library', 'Containers', 'com.isaacmarovitz.Whisky', 'Bottles')):
        for b in sorted(glob.glob(os.path.join(bottles, '*'))):
            steams += glob.glob(os.path.join(b, 'drive_c', 'Program Files*', 'Steam'))
    found = steam_game_dirs(steams)
    for d in ('/Applications', os.path.join(home, 'Applications'), os.path.join(home, 'Documents'),
              os.path.join(home, 'Games'), os.path.join(home, 'Desktop'), os.path.join(home, 'Downloads')):
        found.append(os.path.join(d, 'Traffic Giant'))
    return found

def candidates():
    """installed copies of Traffic Giant: Steam (any library, by its app manifest) and GOG"""
    if MAC:
        return [p for p in dict.fromkeys(os.path.normpath(p) for p in mac_candidates())
                if os.path.exists(os.path.join(p, EXE_NAME))]
    found = []
    try:
        import winreg, re
        for root, key in ((winreg.HKEY_LOCAL_MACHINE, r'SOFTWARE\WOW6432Node\GOG.com\Games'),
                          (winreg.HKEY_LOCAL_MACHINE, r'SOFTWARE\GOG.com\Games')):
            try:
                k = winreg.OpenKey(root, key)
            except OSError:
                continue
            for i in range(winreg.QueryInfoKey(k)[0]):
                try:
                    g = winreg.OpenKey(k, winreg.EnumKey(k, i))
                    name = winreg.QueryValueEx(g, 'gameName')[0]
                    path = winreg.QueryValueEx(g, 'path')[0]
                    if 'traffic giant' in name.lower(): found.append(path)
                except OSError:
                    pass
        steams = []
        for root, key, val in ((winreg.HKEY_CURRENT_USER, r'Software\Valve\Steam', 'SteamPath'),
                               (winreg.HKEY_LOCAL_MACHINE, r'SOFTWARE\WOW6432Node\Valve\Steam', 'InstallPath'),
                               (winreg.HKEY_LOCAL_MACHINE, r'SOFTWARE\Valve\Steam', 'InstallPath')):
            try: steams.append(winreg.QueryValueEx(winreg.OpenKey(root, key), val)[0])
            except OSError: pass
        found += steam_game_dirs(steams)
    except ImportError:
        pass
    return [p for p in dict.fromkeys(os.path.normpath(p) for p in found) if os.path.exists(os.path.join(p, EXE_NAME))]

def where_found(d):
    """'Steam' / 'GOG' / '' for a game folder, for the status line"""
    n = os.path.normcase(d)
    if os.sep + 'steamapps' + os.sep in n: return 'Steam'
    return 'GOG' if 'gog' in n else ''

def load_settings():
    try: return json.load(open(SETTINGS))
    except Exception: return {}
def save_settings(s):
    os.makedirs(WORK, exist_ok=True)
    json.dump(s, open(SETTINGS, 'w'), indent=1)

def mac_tools_missing():
    """macOS: True when the Xcode Command Line Tools (clang and the macOS SDK) are not installed"""
    if not MAC: return False
    try:
        return subprocess.run(['xcode-select', '-p'], capture_output=True, timeout=30).returncode != 0 or \
               subprocess.run(['xcrun', '--find', 'clang'], capture_output=True, timeout=60).returncode != 0
    except (OSError, subprocess.TimeoutExpired):
        return True

def check_game(d):
    """(ok, message) for a game folder"""
    exe = os.path.join(d, EXE_NAME)
    if not os.path.exists(exe): return False, f'No {EXE_NAME} in this folder.'
    want, have = recipe_sha(), file_sha(exe)
    if have != want:
        return False, (f'This {EXE_NAME} is a version the recomp does not support '
                       f'(SHA-256 {have[:16]}..., expected {(want or "?")[:16]}...). Use the Steam release.')
    return True, f'Supported version of {EXE_NAME}.'

def is_built(d):
    try: st = json.load(open(STAMP))
    except Exception: return False
    return st.get('exe') == recipe_sha() and st.get('tree') == tree_sha() and st.get('version') == VERSION and \
        os.path.exists(os.path.join(OUT, OUT_NAME))

def build(d, log, rebuild=False):
    """runs the build, sending its output lines to log(); returns True on success"""
    os.makedirs(OUT, exist_ok=True)
    py = sys.executable   # the console Python (pythonw has no standard handles of its own), without a window
    if os.path.basename(py).lower() == 'pythonw.exe' and os.path.exists(os.path.join(os.path.dirname(py), 'python.exe')):
        py = os.path.join(os.path.dirname(py), 'python.exe')
    cmd = [py, '-u', os.path.join(ROOT, 'tools', 'build.py'), '--game', d, '--out', OUT]
    if MAC: cmd = [py, '-I'] + cmd[1:] + ['--work', WORK]
    if rebuild: cmd.append('--relift')
    if mac_tools_missing():
        log('The Xcode Command Line Tools are needed to build the game (Apple\'s free compiler).\n'
            'Install them from the window that opens (or run: xcode-select --install), then press Build again.\n')
        try: subprocess.Popen(['xcode-select', '--install'])
        except OSError: pass
        return False
    log('building: this takes a few minutes\n')
    p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, cwd=ROOT,
                         env=dict(os.environ, PYTHONUNBUFFERED='1'),
                         creationflags=getattr(subprocess, 'CREATE_NO_WINDOW', 0))
    for line in p.stdout: log(line)
    if p.wait():
        log('build failed\n'); return False
    remember_game_dir(d)
    json.dump({'exe': recipe_sha(), 'tree': tree_sha(), 'version': VERSION}, open(STAMP, 'w'))
    log('build finished\n')
    return True

def remember_game_dir(d):
    """game\\recomp.ini [paths] GameDir: the exe finds the game folder by it when it is started
    some other way than from here"""
    os.makedirs(OUT, exist_ok=True)
    if MAC:
        with open(os.path.join(OUT, 'recomp.ini'), 'w') as f: f.write(f'[paths]\nGameDir={os.path.normpath(d)}\n')
        return
    try:
        import ctypes
        ctypes.windll.kernel32.WritePrivateProfileStringW('paths', 'GameDir', os.path.normpath(d),
                                                          os.path.join(OUT, 'recomp.ini'))
    except Exception:
        pass

def play(d):
    """the game reads its data (and keeps its saves) relative to its working folder: the game folder"""
    remember_game_dir(d)
    subprocess.Popen([os.path.join(OUT, OUT_NAME)], cwd=d)

# ---------------------------------------------------------------- window
def progress_of(line):
    """(fraction 0..1, phase text) for a line of build output, or None"""
    import re
    if line.startswith('lift: up to date'): return 0.30, 'Compiling'
    if line.startswith('lift:'): return 0.03, 'Converting the game code (reading your trafficgiant.exe)'
    m = re.match(r'round (\d+):', line)
    if m: return 0.03 + 0.10 * min(int(m.group(1)), 8) / 8, 'Converting the game code'
    if line.startswith('analysis:'): return 0.15, 'Converting the game code'
    if line.startswith('emitted'): return 0.30, 'Compiling'
    m = re.match(r'compiling (\d+)/(\d+)', line)
    if m: return 0.30 + 0.62 * int(m.group(1)) / int(m.group(2)), 'Compiling'
    if line.startswith('linked'): return 0.97, 'Finishing'
    if line.startswith('build finished'): return 1.0, 'Ready'
    return None

def gui():
    try:   # sharp text on high-DPI screens
        import ctypes; ctypes.windll.shcore.SetProcessDpiAwareness(2)
    except Exception:
        pass
    import tkinter as tk
    from tkinter import filedialog, ttk, font as tkfont

    BG, CARD, FIELD, LINE = '#12151b', '#1b2029', '#232a35', '#2c3441'
    TEXT, MUTED, ACCENT, ACCENT_HI, OK, BAD = '#eef1f6', '#8b95a5', '#ff7a45', '#ff946a', '#4cd290', '#ff5d6c'
    s = load_settings()
    root = tk.Tk()
    root.title('Traffic Giant Recomp')
    root.configure(bg=BG)
    root.minsize(760, 480)
    ico = os.path.join(ROOT, 'assets', 'launcher.ico')
    if MAC: ico = ''                      # the app bundle has the icon
    if os.path.exists(ico): root.iconbitmap(ico)
    sc = 1.0 if MAC else root.winfo_fpixels('1i') / 96.0   # Tk on macOS counts in points already
    root.geometry(f'{int(820 * sc)}x{int(520 * sc)}')
    try:   # dark title bar (Windows 10 20H1+ / 11)
        import ctypes
        hwnd = ctypes.windll.user32.GetParent(root.winfo_id())
        v = ctypes.c_int(1)
        ctypes.windll.dwmapi.DwmSetWindowAttribute(hwnd, 20, ctypes.byref(v), 4)
    except Exception:
        pass
    fams = tkfont.families()
    fam = 'Helvetica Neue' if MAC else 'Segoe UI Variable Text' if 'Segoe UI Variable Text' in fams else 'Segoe UI'
    fs = 1.3 if MAC else 1.0              # macOS points are smaller than Windows' at the same size
    fonts = {}   # a Font that is garbage-collected is deleted in Tk too: keep every one alive
    F = lambda size, w='normal': fonts.setdefault((size, w), tkfont.Font(root, family=fam, size=round(size * fs), weight=w))
    st = ttk.Style(); st.theme_use('clam')
    st.configure('.', background=BG, foreground=TEXT, font=F(10))
    st.configure('Card.TFrame', background=CARD)
    st.configure('Card.TLabel', background=CARD, foreground=TEXT)
    st.configure('Muted.TLabel', background=BG, foreground=MUTED, font=F(9))
    st.configure('CardMuted.TLabel', background=CARD, foreground=MUTED, font=F(9))
    st.configure('Title.TLabel', background=BG, foreground=TEXT, font=F(22, 'bold'))
    st.configure('Sub.TLabel', background=BG, foreground=MUTED, font=F(10))
    st.configure('Phase.TLabel', background=BG, foreground=TEXT, font=F(10))
    st.configure('TEntry', fieldbackground=FIELD, foreground=TEXT, bordercolor=LINE, lightcolor=LINE,
                 darkcolor=LINE, insertcolor=TEXT, padding=8)
    st.configure('Ghost.TButton', background=FIELD, foreground=TEXT, bordercolor=LINE, lightcolor=FIELD,
                 darkcolor=FIELD, focuscolor=FIELD, padding=(16, 8), font=F(10))
    st.map('Ghost.TButton', background=[('disabled', CARD), ('active', LINE)], foreground=[('disabled', MUTED)])
    st.configure('Accent.TButton', background=ACCENT, foreground='#1a0f0a', bordercolor=ACCENT, lightcolor=ACCENT,
                 darkcolor=ACCENT, focuscolor=ACCENT, padding=(28, 12), font=F(12, 'bold'))
    st.map('Accent.TButton', background=[('disabled', LINE), ('active', ACCENT_HI)],
           foreground=[('disabled', MUTED)], bordercolor=[('disabled', LINE)])
    st.configure('Link.TButton', background=BG, foreground=MUTED, borderwidth=0, focuscolor=BG, padding=0, font=F(9))
    st.map('Link.TButton', background=[('active', BG)], foreground=[('active', TEXT)])
    st.configure('Bar.Horizontal.TProgressbar', troughcolor=FIELD, background=ACCENT, bordercolor=FIELD,
                 lightcolor=ACCENT, darkcolor=ACCENT, thickness=int(8 * sc))

    pad = int(28 * sc)
    wrap = ttk.Frame(root, padding=(pad, pad, pad, int(20 * sc))); wrap.pack(fill='both', expand=True)
    # header
    head = ttk.Frame(wrap); head.pack(fill='x')
    png = os.path.join(ROOT, 'assets', 'launcher.png')
    if os.path.exists(png):
        img = tk.PhotoImage(file=png)
        k = max(1, round(img.width() / (64 * sc)))
        img = img.subsample(k, k); root._img = img
        ttk.Label(head, image=img).pack(side='left', padx=(0, int(16 * sc)))
    ht = ttk.Frame(head); ht.pack(side='left', fill='x')
    ttk.Label(ht, text='Traffic Giant Recomp', style='Title.TLabel').pack(anchor='w')
    ttk.Label(ht, text='Native 4K, widescreen split UI and smooth scrolling, built from your own copy of the game.',
              style='Sub.TLabel').pack(anchor='w')
    # game folder card
    card = ttk.Frame(wrap, style='Card.TFrame', padding=int(18 * sc)); card.pack(fill='x', pady=(int(24 * sc), 0))
    ttk.Label(card, text='GAME FOLDER', style='CardMuted.TLabel').pack(anchor='w')
    row = ttk.Frame(card, style='Card.TFrame'); row.pack(fill='x', pady=(int(6 * sc), int(10 * sc)))
    game = tk.StringVar(value=s.get('game_dir') or next(iter(candidates()), ''))
    ent = ttk.Entry(row, textvariable=game, font=F(10)); ent.pack(side='left', fill='x', expand=True)
    def browse():
        d = filedialog.askdirectory(title='Folder with trafficgiant.exe', initialdir=game.get() or None)
        if d: game.set(os.path.normpath(d)); refresh()
    bbrowse = ttk.Button(row, text='Browse', style='Ghost.TButton', command=browse)
    bbrowse.pack(side='left', padx=(int(10 * sc), 0))
    srow = ttk.Frame(card, style='Card.TFrame'); srow.pack(fill='x')
    dot = tk.Canvas(srow, width=int(10 * sc), height=int(10 * sc), bg=CARD, highlightthickness=0); dot.pack(side='left')
    status = tk.StringVar()
    ttk.Label(srow, textvariable=status, style='Card.TLabel').pack(side='left', padx=(int(8 * sc), 0))
    # progress
    prog = ttk.Frame(wrap); prog.pack(fill='x', pady=(int(22 * sc), 0))
    phase = tk.StringVar(value='')
    ttk.Label(prog, textvariable=phase, style='Phase.TLabel').pack(anchor='w')
    pbar = ttk.Progressbar(prog, style='Bar.Horizontal.TProgressbar', maximum=1000)
    log = tk.Text(wrap, height=8, bg=CARD, fg=MUTED, insertbackground=TEXT, relief='flat', font=('Consolas', 9),
                  padx=10, pady=8, state='disabled', highlightthickness=0)
    shown = [False]
    def toggle():
        shown[0] = not shown[0]
        if shown[0]: log.pack(fill='both', expand=True, pady=(int(10 * sc), 0), before=bottom); blink.configure(text='Hide details')
        else: log.pack_forget(); blink.configure(text='Show details')
    blink = ttk.Button(prog, text='Show details', style='Link.TButton', command=toggle)
    # bottom bar
    bottom = ttk.Frame(wrap); bottom.pack(side='bottom', fill='x')
    ttk.Label(bottom, text=f'Version {VERSION}. Unofficial. Not affiliated with the makers of Traffic Giant.\nThe build goes into '
              'this folder; your game install is not changed.', style='Muted.TLabel', justify='left').pack(side='left')
    bmain = ttk.Button(bottom, text='Play', style='Accent.TButton'); bmain.pack(side='right')
    brebuild = ttk.Button(bottom, text='Rebuild', style='Ghost.TButton'); brebuild.pack(side='right', padx=(0, int(10 * sc)))

    busy = [False]
    def put(t):
        def f():
            log.configure(state='normal'); log.insert('end', t); log.see('end'); log.configure(state='disabled')
            p = progress_of(t.rstrip('\n'))
            if p: pbar['value'] = int(p[0] * 1000); phase.set(p[1])
            if t.startswith('build failed'): phase.set('The build failed. Show details for what went wrong.')
        root.after(0, f)
    def set_dot(c):
        dot.delete('all'); dot.create_oval(0, 0, int(10 * sc) - 1, int(10 * sc) - 1, fill=c, outline=c)
    def refresh():
        d = game.get().strip()
        ok, msg = check_game(d) if d else (False, 'Traffic Giant was not found. Choose the folder it is installed in.')
        built = ok and is_built(d)
        set_dot(OK if ok else BAD)
        src = where_found(d) if ok else ''
        found = f'{src} install found. ' if src else ''
        status.set((found + ('Ready to play.' if built else 'The first start builds the game (a few minutes).'))
                   if ok else msg)
        st_ = 'disabled' if busy[0] else 'normal'
        bmain.configure(text='Play' if built else 'Build & Play', state=st_ if ok else 'disabled')
        brebuild.configure(state=st_ if built else 'disabled')
        bbrowse.configure(state=st_)
        if ok: s['game_dir'] = d; save_settings(s)
    def start_build(rebuild, then_play):
        busy[0] = True; refresh()
        pbar['value'] = 0; phase.set('Starting')
        pbar.pack(fill='x', pady=(int(8 * sc), int(4 * sc))); blink.pack(anchor='w')
        def run():
            ok = build(game.get().strip(), put, rebuild)
            def done():
                busy[0] = False; refresh()
                if ok and then_play: play(game.get().strip()); root.destroy()
            root.after(0, done)
        threading.Thread(target=run, daemon=True).start()
    def main_action():
        d = game.get().strip()
        if is_built(d): play(d); root.destroy()
        else: start_build(False, True)
    bmain.configure(command=main_action)
    brebuild.configure(command=lambda: start_build(True, False))
    ent.bind('<FocusOut>', lambda e: refresh()); ent.bind('<Return>', lambda e: refresh())
    refresh()

    # ------------------------------------------------------------ updates
    def offer_update(rel):
        if busy[0]: root.after(2000, lambda: offer_update(rel)); return   # not in the middle of a build
        dlg = tk.Toplevel(root); dlg.title('Update available'); dlg.configure(bg=BG); dlg.transient(root)
        dlg.resizable(False, False)
        if os.path.exists(ico): dlg.iconbitmap(ico)
        fr = ttk.Frame(dlg, padding=int(24 * sc)); fr.pack(fill='both', expand=True)
        ttk.Label(fr, text='Update available', style='Title.TLabel').pack(anchor='w')
        size = f' ({rel["size"] / (1 << 20):.0f} MB)' if rel.get('size') else ''
        how = ('Download the new "Traffic Giant Recomp.app" and put it in place of this one.\n'
               'The game is then built again once (a few minutes).\nYour saves and settings are kept.') if MAC else \
              (f'The launcher downloads it{size}, installs it and starts again.\n'
               'The game is then built again once (a few minutes).\nYour saves and settings are kept.')
        ttk.Label(fr, text=f'Version {rel["version"]} is out. You have version {VERSION}.\n\n' + how,
                  style='Sub.TLabel', justify='left').pack(anchor='w', pady=(int(10 * sc), int(18 * sc)))
        brow = ttk.Frame(fr); brow.pack(fill='x')
        def go():
            dlg.destroy()
            if MAC:
                import webbrowser; webbrowser.open(rel['page'])
            else: start_update(rel)
        ttk.Button(brow, text='Download' if MAC else 'Update now', style='Accent.TButton', command=go).pack(side='right')
        ttk.Button(brow, text='Not now', style='Ghost.TButton', command=dlg.destroy).pack(side='right', padx=(0, int(10 * sc)))
        def notes():
            import webbrowser; webbrowser.open(rel['page'])
        ttk.Button(brow, text="What's new", style='Link.TButton', command=notes).pack(side='left')
        dlg.update_idletasks()
        dlg.geometry(f'+{root.winfo_rootx() + (root.winfo_width() - dlg.winfo_width()) // 2}'
                     f'+{root.winfo_rooty() + (root.winfo_height() - dlg.winfo_height()) // 3}')
        dlg.grab_set(); dlg.focus_set()
    def start_update(rel):
        updater = _updater()
        busy[0] = True; refresh()
        pbar['value'] = 0; phase.set('Downloading the update')
        pbar.pack(fill='x', pady=(int(8 * sc), int(4 * sc))); blink.pack(anchor='w')
        def prog_(done, total):
            def f():
                if total: pbar['value'] = int(done * 1000 / total)
                phase.set(f'Downloading the update: {done >> 20} of {total >> 20} MB' if total else
                          f'Downloading the update: {done >> 20} MB')
            root.after(0, f)
        def run():
            try:
                upd = os.path.join(ROOT, 'update'); os.makedirs(upd, exist_ok=True)
                zp = os.path.join(upd, rel['name'])
                put(f'downloading {rel["url"]}\n')
                updater.download(rel['url'], zp, prog_)
                root.after(0, lambda: phase.set('Unpacking the update'))
                new = updater.unpack(zp, os.path.join(upd, 'new'))
                os.remove(zp)
                put('starting the installer; the launcher restarts\n')
                updater.save_notes(ROOT, rel)   # shown by the new launcher (show_notes)
                updater.start_apply(ROOT, new)
                root.after(0, root.destroy)
            except Exception as e:
                err = str(e)
                def fail():
                    busy[0] = False; refresh()
                    phase.set('The update failed: ' + err[:120]); put(f'update failed: {err}\n')
                root.after(0, fail)
        threading.Thread(target=run, daemon=True).start()
    def show_notes(info):
        """the window the launcher opens once after an update: what changed in this version"""
        if busy[0]: root.after(2000, lambda: show_notes(info)); return
        updater = _updater()
        dlg = tk.Toplevel(root); dlg.title("What's new"); dlg.configure(bg=BG); dlg.transient(root)
        if os.path.exists(ico): dlg.iconbitmap(ico)
        fr = ttk.Frame(dlg, padding=int(24 * sc)); fr.pack(fill='both', expand=True)
        ttk.Label(fr, text=f'Updated to version {VERSION}', style='Title.TLabel').pack(anchor='w')
        body = updater.whats_new(info.get('notes') or '')
        if not body:
            ttk.Label(fr, text='The update is installed. The notes for this version are on its release page.',
                      style='Sub.TLabel').pack(anchor='w', pady=(int(10 * sc), int(18 * sc)))
        else:
            box = ttk.Frame(fr, style='Card.TFrame', padding=int(14 * sc))
            box.pack(fill='both', expand=True, pady=(int(14 * sc), int(18 * sc)))
            txt = tk.Text(box, wrap='word', bg=CARD, fg=TEXT, relief='flat', borderwidth=0, highlightthickness=0,
                          font=F(10), width=64, height=14, padx=0, pady=0, cursor='arrow',
                          spacing1=int(2 * sc), spacing3=int(2 * sc))
            bar = ttk.Scrollbar(box, orient='vertical', command=txt.yview)
            txt.configure(yscrollcommand=bar.set)
            txt.pack(side='left', fill='both', expand=True)
            txt.tag_configure('h', font=F(13, 'bold'), spacing1=int(4 * sc), spacing3=int(6 * sc))
            txt.tag_configure('b', font=F(10, 'bold'))
            txt.tag_configure('li', lmargin1=int(6 * sc), lmargin2=int(22 * sc))
            # a little Markdown: headings, **bold**, - bullets, `code`
            import re
            for line in body.split('\n'):
                line = line.rstrip()
                if not line and txt.compare('end-1c', '==', '1.0'): continue   # nothing yet: no blank lines first
                if line.startswith('#'):
                    h = line.lstrip('#').strip()
                    if h.lower().startswith("what's new"): continue   # the window's title says it
                    txt.insert('end', h + '\n', 'h'); continue
                tags = ()
                if re.match(r'\s*[-*] ', line):
                    line = '\u2022  ' + re.sub(r'^\s*[-*] ', '', line); tags = ('li',)
                for k, part in enumerate(re.split(r'\*\*(.+?)\*\*', line.replace('`', ''))):
                    txt.insert('end', part, tags + (('b',) if k % 2 else ()))
                txt.insert('end', '\n', tags)
            while txt.get('end-2c') == '\n' and txt.get('end-3c') == '\n': txt.delete('end-2c')
            txt.configure(state='disabled')
            txt.update_idletasks()
            n = (txt.count('1.0', 'end-1c', 'displaylines') or (14,))[0] + 1
            txt.configure(height=max(3, min(n, 18)))   # as tall as the notes, up to a point
            txt.update_idletasks()
            if txt.yview() != (0.0, 1.0): bar.pack(side='right', fill='y', before=txt)   # only when they do not fit
        brow = ttk.Frame(fr); brow.pack(fill='x')
        ttk.Button(brow, text='OK', style='Accent.TButton', command=dlg.destroy).pack(side='right')
        def page():
            import webbrowser; webbrowser.open(info.get('page') or updater.PAGE)
        ttk.Button(brow, text='Full release notes', style='Link.TButton', command=page).pack(side='left')
        dlg.update_idletasks()
        dlg.geometry(f'+{root.winfo_rootx() + (root.winfo_width() - dlg.winfo_width()) // 2}'
                     f'+{root.winfo_rooty() + (root.winfo_height() - dlg.winfo_height()) // 3}')
        dlg.grab_set(); dlg.focus_set()
    def notes_after_update(info):
        if not info.get('notes'):   # installed from a launcher that kept none: ask GitHub
            try:
                updater = _updater()
                got = updater.release_notes(VERSION)
                if got: info = dict(info, notes=got[0], page=got[1])
            except Exception:
                pass
        root.after(0, lambda: show_notes(info))
    def check_updates():
        try:
            updater = _updater()
            rel = updater.latest_release()
            if rel and updater.newer(rel['version'], VERSION): root.after(0, lambda: offer_update(rel))
        except Exception:
            pass   # offline, rate-limited, GitHub down: try again next start
    if MAC and is_release() and update_source() and not os.environ.get('TGIANT_NO_UPDATE'):
        threading.Thread(target=check_updates, daemon=True).start()   # offered as a download
    elif is_release() and update_source() and not os.environ.get('TGIANT_NO_UPDATE'):
        updater = _updater()
        if updater.applying(ROOT):   # started again while an update is being installed
            root.destroy()
            import ctypes
            ctypes.windll.user32.MessageBoxW(None, 'Traffic Giant Recomp is installing an update.\n\n'
                                             'It starts again by itself when the update is installed.',
                                             'Traffic Giant Recomp', 0x40)
            return
        updater.cleanup(ROOT)
        info = updater.take_notes(ROOT, VERSION)   # just updated: say what is new
        if info: threading.Thread(target=notes_after_update, args=(info,), daemon=True).start()
        threading.Thread(target=check_updates, daemon=True).start()
    root.mainloop()

def update_source():
    """True once the GitHub repository for updates is set (tools/updater.py REPO)"""
    try:
        updater = _updater()
        return bool(updater.REPO)
    except Exception:
        return False

def is_release():
    """True when running from a release folder with its bundled Python (the only setup updates replace)"""
    py = os.path.join(ROOT, 'python', 'bin') if MAC else os.path.join(ROOT, 'python')
    return os.path.normcase(os.path.dirname(os.path.abspath(sys.executable))) == os.path.normcase(py)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--game'); ap.add_argument('--build', action='store_true')
    ap.add_argument('--rebuild', action='store_true'); ap.add_argument('--play', action='store_true')
    a = ap.parse_args()
    if not a.game: return gui()
    d = os.path.abspath(a.game)
    ok, msg = check_game(d); print(msg)
    if not ok: sys.exit(1)
    if (a.build or a.rebuild) and (a.rebuild or not is_built(d)):
        if not build(d, lambda t: print(t, end=''), a.rebuild): sys.exit(1)
    if a.play:
        if not is_built(d): sys.exit('not built yet: run with --build')
        play(d)

if __name__ == '__main__':
    main()
