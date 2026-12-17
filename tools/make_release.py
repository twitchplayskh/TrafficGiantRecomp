#!/usr/bin/env python3
"""Makes the two things that go to GitHub, with nothing of the game in either:

  --repo DIR   the source repository: lifter, runtime, tools, scripts and docs. Nothing
               generated from the game (gen/, build/, game/) and no built program.
  --release DIR [--zip FILE]
               the launcher release: "Traffic Giant Recomp.exe", the lifter and runtime sources,
               a Python with capstone, pefile and tkinter, and the i686 part of llvm-mingw. The
               user's own trafficgiant.exe is turned into the game on their PC.

Every file of the game's own that goes in is checked against 32-byte samples of each section of
trafficgiant.exe (--exe), and the run fails if any of them turns up.

usage: make_release.py --repo DIR
       make_release.py --release DIR [--zip FILE] [--python DIR] [--toolchain DIR] [--exe FILE]"""
import argparse, glob, json, os, shutil, struct, subprocess, sys, zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))

def game_dir():
    try: return json.load(open(os.path.join(ROOT, 'launcher.json')))['game_dir']
    except (OSError, ValueError, KeyError): return r'C:\Program Files (x86)\Steam\steamapps\common\Traffic Giant'

ap = argparse.ArgumentParser()
ap.add_argument('--repo', help='write the source repository here')
ap.add_argument('--release', help='write the launcher release folder here')
ap.add_argument('--zip', help='also pack the release folder into this zip (the file to upload)')
ap.add_argument('--python', default=os.path.dirname(sys.executable),
                help='a Python 3 install (with capstone and pefile) to bundle as python\\ (default: this one)')
ap.add_argument('--toolchain', help='an llvm-mingw folder to bundle as toolchain\\ (default: the one clang on PATH is in)')
ap.add_argument('--exe', default=os.path.join(game_dir(), 'trafficgiant.exe'),
                help='the game EXE, only to check the output for pieces of it')
a = ap.parse_args()
if not a.repo and not a.release: ap.error('give --repo and/or --release')

SKIP_DIRS = {'__pycache__'}
def files_under(d, exts=None):
    for p in sorted(glob.glob(os.path.join(ROOT, d, '**', '*'), recursive=True)):
        if os.path.isfile(p) and not SKIP_DIRS & set(os.path.relpath(p, ROOT).split(os.sep)) and \
           (exts is None or os.path.splitext(p)[1].lower() in exts):
            yield os.path.relpath(p, ROOT)

def fresh(d):
    d = os.path.abspath(d)
    if os.path.exists(d) and os.listdir(d): sys.exit(f'{d} is not empty')
    os.makedirs(d, exist_ok=True)
    return d

def cp(rel, out, copied, dst_rel=None):
    dst = os.path.join(out, dst_rel or rel)
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    shutil.copy2(os.path.join(ROOT, rel), dst); copied.append(dst)

# ------------------------------------------------------------------ the check for the game's bytes
def samples():
    if not os.path.exists(a.exe): sys.exit(f'cannot check: {a.exe} not found (pass --exe)')
    d = open(a.exe, 'rb').read()
    pe = struct.unpack_from('<I', d, 0x3c)[0]
    nsec, optsz = struct.unpack_from('<H', d, pe + 6)[0], struct.unpack_from('<H', d, pe + 20)[0]
    out, s = [], pe + 24 + optsz
    for _ in range(nsec):
        vsz, va, rsz, rptr = struct.unpack_from('<IIII', d, s + 8); s += 40
        for o in range(rptr, rptr + rsz - 32, 1024):
            c = d[o:o + 32]
            if len(set(c)) >= 12: out.append(c)   # not padding or runs of one byte
    return out

def check(copied, where):
    smp = samples()
    bad = []
    for p in copied:
        data = open(p, 'rb').read()
        n = sum(1 for c in smp if c in data)
        if n: bad.append((p, n))
    if bad:
        for p, n in bad: print(f'CONTAINS GAME BYTES: {p} ({n} samples)')
        sys.exit(1)
    print(f'{where}: {len(copied)} files checked, none holds any of {len(smp)} samples of the game')

# what both have: the recompiler and the launcher
SOURCE = list(files_under('lifter', {'.py', '.txt'})) + list(files_under('runtime')) + \
         list(files_under('assets')) + ['tools_copyres.py'] + \
         [os.path.join('tools', f) for f in ('build.py', 'launcher.py', 'updater.py', 'game.sha256',
                                             'launcher_stub.c', 'launcher_stub.rc', 'make_icon.py', 'make_release.py')]

# ------------------------------------------------------------------ the repository
if a.repo:
    out, copied = fresh(a.repo), []
    extra = ['build.sh', 'relink.sh', 'README.md', os.path.join('tests', 'mftest.c'),
             os.path.join('third_party', 'sse2neon.h'), os.path.join('.github', 'workflows', 'mac.yml')] + \
            [p for p in files_under('docs')] + \
            [p for p in files_under('tools') if p not in SOURCE and os.path.splitext(p)[1] in ('.py', '.sh', '.c', '.rc', '.txt')]
    for rel in sorted(set(SOURCE + extra)):
        if os.path.exists(os.path.join(ROOT, rel)): cp(rel, out, copied)
    with open(os.path.join(out, '.gitignore'), 'w', newline='\n') as f:
        f.write('''# made from the game's EXE: never commit
build/
gen/
game/
*.exe
*.o
*.pkl

# local settings, logs, screenshots
launcher.json
recomp.ini
*.log
*.png
!assets/*.png
!docs/images/*
__pycache__/

# bundled by tools/make_release.py and the Mac workflow, not part of the source
python/
toolchain/
dist/
release/
runtime-lib/
deps/
third_party/SDL3-win/
*.zip
''')
    with open(os.path.join(out, '.gitattributes'), 'w', newline='\n') as f:
        f.write('* text=auto\n*.sh text eol=lf\n*.ico binary\n*.png binary\n')
    check(copied, out)

# ------------------------------------------------------------------ the release
if a.release:
    out, copied = fresh(a.release), []
    for rel in SOURCE: cp(rel, out, copied)
    # the launcher program: starts tools\launcher.py with the bundled Python, no console window
    tc = a.toolchain or os.path.dirname(os.path.dirname(shutil.which('clang') or sys.exit('clang not found (pass --toolchain)')))
    binp = lambda n: os.path.join(tc, 'bin', n + '.exe')
    res = os.path.join(out, 'launcher_res.o')
    subprocess.run([binp('i686-w64-mingw32-windres'), os.path.join(ROOT, 'tools', 'launcher_stub.rc'), '-O', 'coff', '-o', res], check=True)
    stub = os.path.join(out, 'Traffic Giant Recomp.exe')
    subprocess.run([binp('i686-w64-mingw32-clang'), '-O2', '-municode', '-mwindows', '-s',
                    os.path.join(ROOT, 'tools', 'launcher_stub.c'), res, '-o', stub], check=True)
    os.remove(res); copied.append(stub)
    with open(os.path.join(out, 'README.txt'), 'w', newline='\r\n') as f:
        f.write(open(os.path.join(ROOT, 'tools', 'release_readme.txt'), encoding='utf-8').read())
    copied.append(os.path.join(out, 'README.txt'))
    check(copied, out)

    # llvm-mingw holds four targets; only i686 (32-bit Windows) is used
    def skip(d, names):
        rel = os.path.relpath(d, tc).replace(os.sep, '/')
        other = lambda n: any(n.startswith(t) for t in ('x86_64-', 'aarch64-', 'armv7-', 'arm64ec-'))
        if rel == '.':      # the other targets' sysroots, docs, the bundled lldb Python, busybox
            return {n for n in names if n in ('share', 'python', 'busybox') or other(n)}
        if rel == 'bin':    # the other targets' drivers; debugger, language server, formatters
            unused = ('lldb', 'liblldb', 'libpython', 'clangd', 'clang-tidy', 'clang-format', 'git-clang-format',
                      'libclang_rt.asan', 'analyze-build', 'intercept-build', 'scan-build')
            return {n for n in names if other(n) or n.startswith(unused)}
        if rel.startswith('lib/clang/') and rel.endswith('/lib'):
            return {n for n in names if n != 'windows'}
        if rel.startswith('lib/clang/') and rel.endswith('/lib/windows'):
            return {n for n in names if 'i386' not in n}
        return set()
    shutil.copytree(tc, os.path.join(out, 'toolchain', os.path.basename(os.path.normpath(tc))), ignore=skip)

    # Python: the installed one, without its tests, docs and other packages; capstone and pefile kept
    py, src = os.path.join(out, 'python'), a.python
    os.makedirs(py)
    for f in os.listdir(src):
        if f.lower().endswith(('.exe', '.dll')) or f == 'LICENSE.txt': shutil.copy2(os.path.join(src, f), py)
    shutil.copytree(os.path.join(src, 'DLLs'), os.path.join(py, 'DLLs'), ignore=shutil.ignore_patterns('*_test*', '*.pdb'))
    shutil.copytree(os.path.join(src, 'tcl'), os.path.join(py, 'tcl'), ignore=shutil.ignore_patterns('*demos*', 'tix*'))
    KEEP_SITE = ('capstone', 'pefile', 'ordlookup', 'peutils')
    def lskip(d, names):
        rel = os.path.relpath(d, os.path.join(src, 'Lib'))
        s = {n for n in names if n in ('__pycache__', 'test', 'tests', 'idle_test', 'idlelib', 'ensurepip',
                                       'turtledemo', 'venv', 'pydoc_data', 'lib2to3')}
        if rel == 'site-packages':
            s |= {n for n in names if not n.lower().startswith(KEEP_SITE)}
        return s
    shutil.copytree(os.path.join(src, 'Lib'), os.path.join(py, 'Lib'), ignore=lskip)
    # only the paths listed here: no user site-packages, no registry, no PYTHONPATH
    ver = next(f for f in os.listdir(py) if f.lower().startswith('python3') and f.lower().endswith('.dll') and f.lower() != 'python3.dll')
    with open(os.path.join(py, ver[:-4] + '._pth'), 'w') as f:
        f.write('Lib\nDLLs\n.\nLib\\site-packages\n')

    with open(os.path.join(out, 'NOTICES.txt'), 'w', newline='\r\n') as f:
        f.write('Bundled third-party software and where its licence text is in this folder\n\n')
        parts = [('Python (Python Software Foundation License; includes Tcl/Tk and other notices)', 'python/LICENSE.txt'),
                 ('Tcl/Tk', 'python/tcl/*/license.terms'),
                 ('Capstone (BSD 3-Clause)', 'python/Lib/site-packages/capstone-*.dist-info/*LICENSE*'),
                 ('pefile (MIT)', 'python/Lib/site-packages/pefile-*.dist-info/*LICENSE*'),
                 ('llvm-mingw: LLVM (Apache 2.0 with LLVM exception), mingw-w64 and others', 'toolchain/*/LICENSE.TXT')]
        for what, pat in parts:
            fl = sorted(glob.glob(os.path.join(out, pat))) + sorted(glob.glob(os.path.join(out, pat.replace('-*.dist-info/*', '-*.dist-info/licenses/*'))))
            f.write(f'{what}\n' + ''.join(f'    {os.path.relpath(p, out)}\n' for p in dict.fromkeys(fl)) + '\n')

    # every file of the release: an update removes the files of the old release the new one lacks
    def release_files():
        for dp, dn, fn in os.walk(out):
            dn[:] = [d for d in dn if d not in ('build', 'gen', 'game', 'update', '__pycache__')]
            for f in fn:
                if f != 'launcher.json': yield os.path.relpath(os.path.join(dp, f), out)
    with open(os.path.join(out, 'manifest.txt'), 'w', encoding='utf-8') as f:
        f.write('\n'.join(sorted(set(release_files()) | {'manifest.txt'})) + '\n')

    if a.zip:
        top = os.path.splitext(os.path.basename(a.zip))[0]
        n = 0
        with zipfile.ZipFile(a.zip, 'w', zipfile.ZIP_DEFLATED, compresslevel=9) as z:
            for rel in release_files():
                z.write(os.path.join(out, rel), os.path.join(top, rel)); n += 1
        print(f'{a.zip}: {n} files, {os.path.getsize(a.zip) / (1 << 20):.0f} MB')
