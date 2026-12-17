#!/usr/bin/env python3
"""Launcher updates from the GitHub releases of the Traffic Giant recomp.

REPO is the GitHub repository (owner/name) whose releases it offers; TGIANT_UPDATE_REPO overrides it.

The launcher asks GitHub for the latest release (latest_release). When its version is newer
than VERSION, it offers the update; on yes it downloads the release zip (download) and unpacks
it into <install>\\update\\new (unpack), copies the bundled Python to <install>\\update\\py and
starts this file from the NEW release with that copy (start_apply), then quits. That process
waits for the launcher to exit, copies the new files over the install (apply), removes files
the old release had and the new one has not (manifest.txt), and starts "Traffic Giant Recomp.exe"
again. The next launcher removes the update folder.

What's new: when the update is chosen, the launcher keeps the release notes it got from GitHub in
<install>\\update-notes.json (save_notes). The apply process, once the update is in, makes sure
that file names the version just installed (note_installed: an older launcher saves no notes),
and the launcher of that version shows the notes once (take_notes; release_notes fetches them
by tag when none were kept) and removes the file.

While it runs, the apply process keeps its pid in <install>\\update.lock and works from
<install>\\update-applying, moved out of update\\ first thing (a launcher started meanwhile
clears update\\). It checks the update against its manifest.txt before touching anything, and
copies tools\\ first, so such a launcher is soon the new one: that one sees the lock, says the
update is being installed and closes (applying).

Kept by an update: game\\ (the built game and its settings), launcher.json, build\\, gen\\.
The game is built again after an update: the launcher's build stamp carries the version.

usage (run by the launcher): updater.py --apply --src NEWDIR --dst INSTALL --pid PID"""
import json, os, re, shutil, subprocess, sys, time, urllib.request, zipfile

REPO = os.environ.get('TGIANT_UPDATE_REPO', 'twitchplayskh/TrafficGiantRecomp')   # 'owner/name' of the GitHub repository
API = os.environ.get('TGIANT_UPDATE_API') or f'https://api.github.com/repos/{REPO}/releases/latest'   # override: testing
PAGE = f'https://github.com/{REPO}/releases'
AGENT = 'TrafficGiant-Recomp-Launcher'
APPLYING, LOCK = 'update-applying', 'update.lock'
NOTES = 'update-notes.json'
KEEP = ('game', 'build', 'gen', 'update', 'launcher.json', APPLYING, LOCK, 'update.log', NOTES)   # top-level names an update never touches
MANIFEST = 'manifest.txt'

def parse_version(v):
    """'v1.2.0' / '1.2' -> (1, 2, 0); None when it is not a version"""
    m = re.match(r'\s*v?(\d+)(?:\.(\d+))?(?:\.(\d+))?\s*$', v or '')
    return tuple(int(x or 0) for x in m.groups()) if m else None

def newer(remote, local):
    r, l = parse_version(remote), parse_version(local)
    return bool(r and l and r > l)

def latest_release(timeout=10):
    """{'version', 'url', 'size', 'name', 'notes', 'page'} of the latest published release, or None"""
    req = urllib.request.Request(API, headers={'User-Agent': AGENT, 'Accept': 'application/vnd.github+json'})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        rel = json.load(r)
    if rel.get('draft') or rel.get('prerelease'): return None
    zips = [a for a in rel.get('assets', []) if a.get('name', '').lower().endswith('.zip')]
    if not zips: return None
    mine = '-mac' if sys.platform == 'darwin' else '-win'   # this platform's zip
    asset = next((a for a in zips if mine in a['name'].lower()), zips[0])
    return {'version': (rel.get('tag_name') or '').lstrip('vV'), 'url': asset['browser_download_url'],
            'size': asset.get('size', 0), 'name': asset['name'], 'notes': rel.get('body') or '',
            'page': rel.get('html_url') or PAGE}

def release_notes(version, timeout=10):
    """(notes, page) of the release tagged with version (with or without a 'v'), or None"""
    for tag in (version, 'v' + version):
        url = f'https://api.github.com/repos/{REPO}/releases/tags/{tag}'
        req = urllib.request.Request(url, headers={'User-Agent': AGENT, 'Accept': 'application/vnd.github+json'})
        try:
            with urllib.request.urlopen(req, timeout=timeout) as r: rel = json.load(r)
        except Exception:
            continue
        return rel.get('body') or '', rel.get('html_url') or PAGE
    return None

def whats_new(body):
    """the part of release notes that says what changed: up to the second heading (the notes go
    on with how to update and install)"""
    out, heads = [], 0
    for line in (body or '').replace('\r\n', '\n').split('\n'):
        if line.startswith('#'):
            heads += 1
            if heads > 1: break
        out.append(line)
    return '\n'.join(out).strip()

# ---------------------------------------------------------------- what's new after an update
def save_notes(install, rel):
    """keeps the notes of the release about to be installed, for its launcher to show"""
    try:
        with open(os.path.join(install, NOTES), 'w', encoding='utf-8') as f:
            json.dump({'version': rel['version'], 'notes': rel.get('notes') or '', 'page': rel.get('page') or PAGE}, f)
    except OSError:
        pass

def installed_version(install):
    """the VERSION of the launcher in install, or None"""
    try:
        with open(os.path.join(install, 'tools', 'launcher.py'), encoding='utf-8') as f:
            m = re.search(r"^VERSION = '([^']+)'", f.read(), re.M)
        return m.group(1) if m else None
    except OSError:
        return None

def note_installed(install):
    """after an update went in: the notes file names the version now installed"""
    v = installed_version(install)
    if not v: return
    p = os.path.join(install, NOTES)
    try:
        with open(p, encoding='utf-8') as f: old = json.load(f)
    except (OSError, ValueError):
        old = {}
    if isinstance(old, dict) and old.get('version') == v: return
    try:
        with open(p, 'w', encoding='utf-8') as f: json.dump({'version': v, 'notes': '', 'page': PAGE}, f)
    except OSError:
        pass

def take_notes(install, version):
    """{'version', 'notes', 'page'} when version was just installed by an update (once: the file
    is removed), else None; a file for another version (an update that failed) goes too"""
    if applying(install): return None
    p = os.path.join(install, NOTES)
    try:
        with open(p, encoding='utf-8') as f: d = json.load(f)
    except (OSError, ValueError):
        return None
    try: os.remove(p)
    except OSError: pass
    return d if isinstance(d, dict) and d.get('version') == version else None

def download(url, dst, progress=None):
    """downloads url to dst; progress(done, total) is called as it goes"""
    req = urllib.request.Request(url, headers={'User-Agent': AGENT})
    with urllib.request.urlopen(req, timeout=60) as r, open(dst + '.part', 'wb') as f:
        total = int(r.headers.get('Content-Length') or 0); done = 0
        while True:
            b = r.read(1 << 20)
            if not b: break
            f.write(b); done += len(b)
            if progress: progress(done, total)
    os.replace(dst + '.part', dst)

def unpack(zpath, dst):
    """unpacks the release zip into dst; returns the folder that holds 'Traffic Giant Recomp.exe'"""
    if os.path.exists(dst): shutil.rmtree(dst)
    with zipfile.ZipFile(zpath) as z:
        root = os.path.realpath(dst)
        for n in z.namelist():   # no paths that leave the folder
            if not os.path.realpath(os.path.join(dst, n)).startswith(root + os.sep):
                raise ValueError(f'bad path in the update: {n}')
        z.extractall(dst)
    for dp, dn, fn in os.walk(dst):
        if 'Traffic Giant Recomp.exe' in fn and os.path.exists(os.path.join(dp, 'tools', 'launcher.py')): return dp
    raise ValueError('the update has no "Traffic Giant Recomp.exe"')

def start_apply(install, new):
    """starts the NEW release's updater with a copy of the bundled Python, which waits for this
    process to end; the caller quits right after"""
    upd = os.path.join(install, 'update')
    py_src = os.path.dirname(sys.executable)
    py = os.path.join(upd, 'py')
    if os.path.exists(py): shutil.rmtree(py)
    shutil.copytree(py_src, py, ignore=shutil.ignore_patterns('__pycache__', 'tcl', 'tkinter', 'site-packages'))
    exe = os.path.join(py, 'pythonw.exe' if os.path.exists(os.path.join(py, 'pythonw.exe')) else 'python.exe')
    subprocess.Popen([exe, os.path.join(new, 'tools', 'updater.py'), '--apply', '--src', new, '--dst', install,
                      '--pid', str(os.getpid())], cwd=upd, close_fds=True,
                     creationflags=getattr(subprocess, 'DETACHED_PROCESS', 0) | getattr(subprocess, 'CREATE_NO_WINDOW', 0))

def pid_alive(pid):
    import ctypes
    k = ctypes.windll.kernel32
    h = k.OpenProcess(0x00100000, False, pid)   # SYNCHRONIZE
    if not h: return False
    alive = k.WaitForSingleObject(h, 0) == 0x102   # WAIT_TIMEOUT: still running
    k.CloseHandle(h)
    return alive

def applying(install):
    """True while an apply process is installing an update into install"""
    try:
        with open(os.path.join(install, LOCK)) as f: pid = int(f.read().strip() or 0)
    except (OSError, ValueError): return False
    return pid > 0 and pid_alive(pid)

def cleanup(install):
    """the launcher removes what an earlier update left (the updater's Python copy, the zip),
    never while an update is being installed"""
    if applying(install): return
    for name in ('update', APPLYING):
        p = os.path.join(install, name)
        if os.path.exists(p): shutil.rmtree(p, ignore_errors=True)
    try: os.remove(os.path.join(install, LOCK))
    except OSError: pass

# ---------------------------------------------------------------- the apply process
def wait_pid(pid, timeout=60):
    import ctypes
    k = ctypes.windll.kernel32
    h = k.OpenProcess(0x00100000, False, pid)   # SYNCHRONIZE
    if h:
        k.WaitForSingleObject(h, int(timeout * 1000)); k.CloseHandle(h)

def files_of(top):
    out = []
    for dp, dn, fn in os.walk(top):
        if os.path.normcase(os.path.abspath(dp)) == os.path.normcase(os.path.abspath(top)):
            dn[:] = [d for d in dn if d not in KEEP]
        dn[:] = [d for d in dn if d != '__pycache__']
        for f in fn:
            rel = os.path.relpath(os.path.join(dp, f), top)
            if rel not in KEEP: out.append(rel)
    return out

def same(a, b):
    if not os.path.exists(b) or os.path.getsize(a) != os.path.getsize(b): return False
    with open(a, 'rb') as fa, open(b, 'rb') as fb:
        while True:
            x, y = fa.read(1 << 20), fb.read(1 << 20)
            if x != y: return False
            if not x: return True

def copy_retry(s, d):
    os.makedirs(os.path.dirname(d), exist_ok=True)
    for i in range(20):   # a file may stay locked for a moment after the launcher exits
        try: shutil.copy2(s, d); return
        except PermissionError:
            if i == 19: raise
            time.sleep(0.5)

def apply(src, dst, log):
    # tools\ first: a launcher started while this runs is then the new one and waits (applying)
    new = sorted(files_of(src), key=lambda r: r.split(os.sep)[0] != 'tools')
    # the update must be whole before anything is touched: a file missing from it would
    # otherwise count as removed by the new release and be deleted from the install
    listed = os.path.join(src, MANIFEST)
    if not os.path.isfile(listed): raise RuntimeError('the update is incomplete (no manifest.txt)')
    with open(listed, encoding='utf-8') as f: names = [r for r in (l.strip() for l in f) if r]
    missing = [r for r in names if not os.path.isfile(os.path.join(src, r))]
    if missing: raise RuntimeError(f'the update is incomplete: {len(missing)} files are missing, e.g. {missing[0]}')
    old_manifest = os.path.join(dst, MANIFEST)
    old = [l.strip() for l in open(old_manifest, encoding='utf-8')] if os.path.exists(old_manifest) else []
    n = 0
    for rel in new:
        s, d = os.path.join(src, rel), os.path.join(dst, rel)
        if not same(s, d): copy_retry(s, d); n += 1
    log(f'{n} of {len(new)} files changed\n')
    gone = set(os.path.normcase(r) for r in old) - set(os.path.normcase(r) for r in names + new)
    for rel in sorted(gone):
        p = os.path.join(dst, rel)
        if rel.split(os.sep)[0] in KEEP or not os.path.isfile(p): continue
        try: os.remove(p); log(f'removed {rel}\n')
        except OSError as e: log(f'could not remove {rel}: {e}\n')

def main():
    import argparse
    ap = argparse.ArgumentParser()
    ap.add_argument('--apply', action='store_true'); ap.add_argument('--src'); ap.add_argument('--dst')
    ap.add_argument('--pid', type=int, default=0)
    a = ap.parse_args()
    if not a.apply: sys.exit(__doc__)
    logf = open(os.path.join(a.dst, 'update.log'), 'w', encoding='utf-8')   # outside update\, which the launcher removes
    log = lambda t: (logf.write(t), logf.flush())
    log(f'--- update {time.ctime()}: {a.src} -> {a.dst}\n')
    lock = os.path.join(a.dst, LOCK)
    with open(lock, 'w') as f: f.write(str(os.getpid()))
    # first of all, the update out of update\, which a launcher started meanwhile clears (all
    # launchers up to 1.1.0 do, without looking at the lock)
    src, moved = a.src, os.path.join(a.dst, APPLYING)
    for i in range(20):
        try:
            if os.path.exists(moved): shutil.rmtree(moved)
            os.rename(a.src, moved); src = moved; break
        except OSError as e:
            if i == 19: log(f'could not move the update ({e}); installing from where it is\n')
            else: time.sleep(0.25)
    if a.pid: wait_pid(a.pid)
    try:
        apply(src, a.dst, log); log('update applied\n')
        note_installed(a.dst)
    except Exception as e:
        log(f'update FAILED: {e!r}\n')
        import ctypes
        ctypes.windll.user32.MessageBoxW(None, f'The update could not be installed:\n{e}\n\nDownload the release again from\n{PAGE}',
                                         'Traffic Giant Recomp', 0x10)
    if src == moved: shutil.rmtree(moved, ignore_errors=True)
    try: os.remove(lock)
    except OSError: pass
    exe = os.path.join(a.dst, 'Traffic Giant Recomp.exe')
    if os.path.exists(exe): subprocess.Popen([exe], cwd=a.dst, close_fds=True)

if __name__ == '__main__':
    main()
