#!/usr/bin/env python3
"""Builds the recompiled game from the user's own trafficgiant.exe (what build.sh does, without a
shell, for the launcher).

  1. lifter/main.py turns the EXE's code into C in gen/ (and its image into gen/image.S),
  2. clang (i686-w64-mingw32) compiles gen/ and runtime/ in parallel and links them,
  3. tools_copyres.py copies the EXE's resources (icons, cursors, dialogs) into the result,
  4. the result goes to --out as trafficgiant_recomp.exe.

The game folder is only read. Progress lines: "lift", "compiling i/n", "linked", "build finished".

On macOS the same steps run natively: the lifter's output goes to --work (the app bundle stays
untouched), and tools/build_port.py compiles it for Apple Silicon and links it against the
runtime library the Mac release carries (runtime-lib/: built on GitHub, with no game code in it).

usage: build.py --game DIR [--out DIR] [--work DIR] [--relift] [--jobs N]"""
import argparse, concurrent.futures, glob, os, shutil, subprocess, sys, time

# tools\ holds dev helpers named like standard modules (dis.py): keep it off the import path
_HERE = os.path.dirname(os.path.abspath(__file__))
sys.path[:] = [p for p in sys.path if os.path.normcase(os.path.abspath(p or '.')) != os.path.normcase(_HERE)]

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE_NAME = 'trafficgiant.exe'
OUT_NAME = 'trafficgiant_recomp.exe'
CFLAGS = ['-O2', '-march=native', '-fno-strict-aliasing', '-fwrapv', '-fno-delete-null-pointer-checks',
          '-Iruntime', '-Igen', '-w']
LDFLAGS = ['-Wl,--image-base,0x60000000', '-Wl,--disable-dynamicbase', '-Wl,--stack,0x400000', '-mwindows',
           '-luser32', '-lgdi32', '-lcomdlg32', '-lkernel32', '-ld3d11', '-ldxgi', '-ldxguid', '-luuid', '-lole32',
           '-lmfplat', '-lmfreadwrite', '-lmfuuid', '-lwinmm']
NOWIN = getattr(subprocess, 'CREATE_NO_WINDOW', 0)
MAC = sys.platform == 'darwin'

def find_clang():
    """clang from a bundled toolchain (toolchain\\*\\bin) first, else from PATH; None if neither.
    On macOS: Apple's, from the Xcode Command Line Tools (it also brings the macOS SDK)."""
    if MAC:
        try:
            p = subprocess.run(['xcrun', '--find', 'clang'], capture_output=True, text=True, timeout=60)
            return p.stdout.strip() if p.returncode == 0 and p.stdout.strip() else None
        except (OSError, subprocess.TimeoutExpired):
            return None
    for p in sorted(glob.glob(os.path.join(ROOT, 'toolchain', '*', 'bin', 'clang.exe'))):
        return p
    return shutil.which('clang')

def missing_modules():
    """Python packages the lifter needs that are not installed"""
    out = []
    for m in ('capstone', 'pefile'):
        try: __import__(m)
        except ImportError: out.append(m)
    return out

def run(cmd, **kw):
    p = subprocess.run(cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                       creationflags=NOWIN, **kw)
    return p.returncode, p.stdout

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--game', required=True, help='folder with trafficgiant.exe (only read)')
    ap.add_argument('--out', default=os.path.join(ROOT, 'build'))
    ap.add_argument('--work', default=ROOT, help="where the lifter's output and the objects go")
    ap.add_argument('--relift', action='store_true', help='lift again even if gen/ is up to date')
    ap.add_argument('--jobs', type=int, default=os.cpu_count() or 4)
    a = ap.parse_args()
    exe = os.path.join(os.path.abspath(a.game), EXE_NAME)
    if not os.path.isfile(exe): sys.exit(f'no {EXE_NAME} in {a.game}')
    miss = missing_modules()
    if miss: sys.exit('missing Python packages: ' + ', '.join(miss) + f' (install with: pip install {" ".join(miss)})')
    cc = find_clang()
    if not cc and MAC: sys.exit('clang was not found: install the Xcode Command Line Tools (xcode-select --install)')
    if not cc: sys.exit('clang was not found: install LLVM MinGW (llvm-mingw) and put its bin folder on PATH')
    t0 = time.time()
    work = os.path.abspath(a.work)
    gen = os.path.join(work, 'gen')
    os.makedirs(gen, exist_ok=True)
    os.makedirs(os.path.join(work, 'build', 'obj'), exist_ok=True)

    # 1. lift (again only when the EXE, the lifter or the runtime's hand-written parts changed)
    stamp = os.path.join(gen, 'lift_stamp.txt')
    inputs = [exe] + glob.glob(os.path.join(ROOT, 'lifter', '*.py')) + glob.glob(os.path.join(ROOT, 'runtime', '*.c'))
    key = '\n'.join(f'{os.path.relpath(p, ROOT) if p != exe else EXE_NAME} {os.path.getsize(p)} {int(os.path.getmtime(p))}'
                    for p in sorted(inputs))
    try: old = open(stamp).read()
    except OSError: old = ''
    if a.relift or old != key or not os.path.exists(os.path.join(gen, 'ftable.c')):
        print('lift: converting the game code to C', flush=True)
        p = subprocess.Popen([sys.executable, '-I', '-u', os.path.join('lifter', 'main.py'), exe, gen, 'runtime'], cwd=ROOT,
                             stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, creationflags=NOWIN)
        with open(os.path.join(work, 'build', 'lift.log'), 'w') as f:
            for line in p.stdout:   # as it comes: the launcher's progress bar follows it
                f.write(line)
                print(line.rstrip('\n'), flush=True)
        if p.wait(): sys.exit('lift failed')
        with open(stamp, 'w') as f: f.write(key)
    else:
        print('lift: up to date', flush=True)

    if MAC: return build_mac(a, cc, gen, work, t0)

    # 2. compile and link
    srcs = sorted(glob.glob(os.path.join(ROOT, 'gen', '*.c'))) + sorted(glob.glob(os.path.join(ROOT, 'runtime', '*.c')))
    obj = lambda s: os.path.join(ROOT, 'build', 'obj', os.path.splitext(os.path.basename(s))[0] + '.o')
    for o in glob.glob(os.path.join(ROOT, 'build', 'obj', '*.o')):   # no stale objects in the link
        os.remove(o)
    jobs = [([cc, '--target=i686-w64-mingw32'] + CFLAGS + ['-c', s, '-o', obj(s)], s) for s in srcs]
    jobs.append(([cc, '--target=i686-w64-mingw32', '-c', 'image.S', '-o', os.path.join('..', 'build', 'obj', 'image.o')], 'gen/image.S'))
    jobs.append(([cc, '--target=i686-w64-mingw32', '-c', os.path.join('runtime', 'bridge.S'), '-o', os.path.join('build', 'obj', 'bridge.o')], 'runtime/bridge.S'))
    done, failed = 0, []
    def one(job):
        cmd, name = job
        p = subprocess.run(cmd, cwd=os.path.join(ROOT, 'gen') if name == 'gen/image.S' else ROOT,
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, creationflags=NOWIN)
        return name, p.returncode, p.stdout
    with concurrent.futures.ThreadPoolExecutor(max(1, a.jobs)) as ex:
        for name, rc, out in ex.map(one, jobs):
            done += 1
            print(f'compiling {done}/{len(jobs)}', flush=True)
            if rc: failed.append(name); print(out, flush=True)
    if failed: sys.exit('compile failed: ' + ', '.join(os.path.basename(f) for f in failed))
    tmp = os.path.join(ROOT, 'build', OUT_NAME)
    rc, out = run([cc, '--target=i686-w64-mingw32', '-O2'] + sorted(glob.glob(os.path.join(ROOT, 'build', 'obj', '*.o'))) +
                  ['-o', tmp] + LDFLAGS)
    if rc: print(out); sys.exit('link failed')
    # 3. the EXE's resources (the file can stay locked for a moment after the link)
    for i in range(5):
        rc, out = run([sys.executable, '-I', 'tools_copyres.py', exe, tmp])
        if rc == 0: break
        time.sleep(2)
    else:
        print(out); sys.exit('copying the resources failed')
    print('linked', flush=True)
    # 4. to the output folder
    if os.path.normcase(os.path.abspath(a.out)) != os.path.normcase(os.path.dirname(tmp)):
        os.makedirs(a.out, exist_ok=True)
        shutil.copy2(tmp, os.path.join(a.out, OUT_NAME))
    print(f'built {os.path.join(a.out, OUT_NAME)} in {time.time() - t0:.0f}s', flush=True)

def build_mac(a, cc, gen, work, t0):
    """2-4 on macOS: tools/build_port.py compiles gen/ and links it with the bundled runtime"""
    out = os.path.abspath(a.out)
    os.makedirs(out, exist_ok=True)
    name = 'trafficgiant_recomp'
    cmd = [sys.executable, '-I', '-u', os.path.join(ROOT, 'tools', 'build_port.py'), '--target', 'mac', '--cc', cc,
           '--gen', gen, '--obj', os.path.join(work, 'build', 'obj-mac'), '--runtime-lib', os.path.join(ROOT, 'runtime-lib'),
           '--out', os.path.join(out, name), '--jobs', str(max(1, a.jobs))]
    p = subprocess.Popen(cmd, cwd=ROOT, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    for line in p.stdout:
        if not line.startswith('built '): print(line.rstrip('\n'), flush=True)
    if p.wait(): sys.exit('build failed')
    print(f'built {os.path.join(out, name)} in {time.time() - t0:.0f}s', flush=True)

if __name__ == '__main__':
    main()
