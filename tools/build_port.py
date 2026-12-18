#!/usr/bin/env python3
"""Builds the portable runtime (docs/PORTING.md) and the game on it.

  --target win64   x86-64 Windows with SDL3 from third_party/SDL3-win (tests the port on a PC)
  --target mac     arm64 macOS with SDL3 from --sdl, --runtime-lib or Homebrew ($(brew --prefix sdl3))

The lifter's output (gen/) is the same for every platform; only the runtime differs. Files of
runtime/ that are not platform code are compiled into both builds (SHARED below).

Three ways to use it:
  whole build    gen/ and the runtime, linked into the game (a developer's machine)
  --make-lib     only the runtime, into a static library (the Mac release's CI build: it has
                 no game code, which is only ever made on the player's own machine)
  --runtime-lib  gen/ linked against such a library (the Mac launcher, on the player's Mac)

usage: build_port.py --target win64|mac [--out FILE] [--sdl DIR] [--ffmpeg DIR] [--gen DIR]
                     [--obj DIR] [--make-lib FILE | --runtime-lib DIR] [--jobs N]"""
import argparse, concurrent.futures, glob, os, shutil, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
SHARED = ['display.c', 'widescreen.c', 'timing.c', 'sound.c', 'seh.c', 'x87.c']   # runtime/*.c used by every platform
FFMPEG_LIBS = ['avformat', 'avcodec', 'swscale', 'swresample', 'avutil']
MAC_MIN = '11.0'


def mac_sdk():
    """The macOS SDK (the system headers and libraries). clang found with `xcrun --find clang` does
    not know where it is when run directly (only /usr/bin/clang fills it in), so it is passed on."""
    if os.environ.get('SDKROOT') and os.path.isdir(os.environ['SDKROOT']):
        return os.environ['SDKROOT']
    try:
        p = subprocess.run(['xcrun', '--sdk', 'macosx', '--show-sdk-path'], capture_output=True, text=True, timeout=60)
        if p.returncode == 0 and os.path.isdir(p.stdout.strip()):
            return p.stdout.strip()
    except (OSError, subprocess.TimeoutExpired):
        pass
    for d in ('/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk',
              '/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk'):
        if os.path.isdir(d):
            return d
    return None

def runtime_sources(ffmpeg):
    return [os.path.join(ROOT, 'runtime', f) for f in SHARED] + \
           sorted(glob.glob(os.path.join(ROOT, 'runtime', 'port', '*.c'))) + \
           [os.path.join(ROOT, 'runtime', 'port', 'vdec', 'ffmpeg.c' if ffmpeg else 'none.c')]

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--target', required=True, choices=['win64', 'mac'])
    ap.add_argument('--out', help='the game program to write')
    ap.add_argument('--sdl', help='SDL3 prefix (include/ and lib/)')
    ap.add_argument('--ffmpeg', help='FFmpeg prefix (include/ and lib/, static libraries): play the cut-scenes')
    ap.add_argument('--gen', default=os.path.join(ROOT, 'gen'), help="the lifter's output")
    ap.add_argument('--obj', help='folder for object files')
    ap.add_argument('--make-lib', metavar='FILE', help='build only the runtime, into this static library')
    ap.add_argument('--runtime-lib', metavar='DIR',
                    help='a prefix from the Mac release: lib/ (libtgport.a, FFmpeg, SDL3) and include/ (SDL3)')
    ap.add_argument('--cc', default=os.environ.get('CC', 'clang'))
    ap.add_argument('--jobs', type=int, default=os.cpu_count() or 4)
    a = ap.parse_args()
    win = a.target == 'win64'
    pre = os.path.abspath(a.runtime_lib) if a.runtime_lib else None
    sdl = a.sdl or (os.path.join(ROOT, 'third_party', 'SDL3-win') if win else pre)
    if not sdl:
        try: sdl = subprocess.run(['brew', '--prefix', 'sdl3'], capture_output=True, text=True, check=True).stdout.strip()
        except Exception: sys.exit('SDL3 not found: pass --sdl')
    tgt = ['--target=x86_64-w64-mingw32'] if win else ['-arch', 'arm64', '-mmacosx-version-min=' + MAC_MIN]
    if not win:
        sdk = mac_sdk()
        if sdk: tgt += ['-isysroot', sdk]
        else: print('warning: macOS SDK not found (are the Xcode Command Line Tools installed?)')
    obj = os.path.abspath(a.obj or os.path.join(ROOT, 'build', 'port-' + a.target))
    os.makedirs(obj, exist_ok=True)
    gen = os.path.abspath(a.gen)
    cflags = tgt + ['-O2', '-fno-strict-aliasing', '-fwrapv', '-fno-delete-null-pointer-checks', '-DRT_PORTABLE',
                    '-I' + os.path.join(ROOT, 'runtime'), '-I' + gen, '-I' + os.path.join(ROOT, 'third_party'),
                    '-I' + os.path.join(sdl, 'include'), '-w']
    if win: cflags.append('-march=native')
    if a.ffmpeg: cflags.append('-I' + os.path.join(a.ffmpeg, 'include'))

    # what to compile
    srcs = []
    if not a.make_lib: srcs += sorted(glob.glob(os.path.join(gen, '*.c')))
    if not pre: srcs += runtime_sources(a.ffmpeg)
    if not a.make_lib:
        # the guest image, embedded (symbol naming differs: Mach-O prefixes '_', x86-64 COFF does not)
        asm = os.path.join(obj, 'image.S')
        binp = os.path.join(gen, 'image.bin').replace('\\', '/')
        with open(asm, 'w') as f:
            if win: f.write(f'.section .rdata,"dr"\n.globl g_image_data\n.p2align 4\ng_image_data:\n.incbin "{binp}"\n')
            else: f.write(f'.section __DATA,__const\n.globl _g_image_data\n.p2align 4\n_g_image_data:\n.incbin "{binp}"\n')
        srcs.append(asm)
    jobs = [(s, os.path.join(obj, os.path.splitext(os.path.basename(s))[0] + '.o')) for s in srcs]
    keep = {j[1] for j in jobs}
    for o in glob.glob(os.path.join(obj, '*.o')):          # no stale objects in the link
        if o not in keep: os.remove(o)

    def one(j):
        s, o = j
        p = subprocess.run([a.cc] + cflags + ['-c', s, '-o', o], capture_output=True, text=True)
        return s, p.returncode, p.stdout + p.stderr
    failed = []
    with concurrent.futures.ThreadPoolExecutor(max(1, a.jobs)) as ex:
        for k, (s, rc, msg) in enumerate(ex.map(one, jobs), 1):
            print(f'compiling {k}/{len(jobs)}', flush=True)
            if rc: failed.append(s); print(msg, flush=True)
    if failed: sys.exit('compile failed: ' + ', '.join(os.path.basename(f) for f in failed))
    objs = [o for _, o in jobs]

    if a.make_lib:                                         # the runtime alone
        lib = os.path.abspath(a.make_lib)
        os.makedirs(os.path.dirname(lib), exist_ok=True)
        if os.path.exists(lib): os.remove(lib)
        ar = ['libtool', '-static', '-o', lib] if sys.platform == 'darwin' else ['llvm-ar', 'rcs', lib]
        p = subprocess.run(ar + objs, capture_output=True, text=True)
        if p.returncode: print(p.stdout + p.stderr); sys.exit('making the library failed')
        print(f'built {lib}')
        return

    out = os.path.abspath(a.out or os.path.join(ROOT, 'build', 'trafficgiant_recomp' + ('.exe' if win else '')))
    os.makedirs(os.path.dirname(out), exist_ok=True)
    libdir = os.path.join(sdl, 'lib')
    ff = []
    if pre:
        plib = os.path.join(pre, 'lib')
        objs.append(os.path.join(plib, 'libtgport.a'))
        if all(os.path.exists(os.path.join(plib, f'lib{n}.a')) for n in FFMPEG_LIBS):
            ff = [os.path.join(plib, f'lib{n}.a') for n in FFMPEG_LIBS]
    elif a.ffmpeg:
        ff = ['-L' + os.path.join(a.ffmpeg, 'lib')] + ['-l' + n for n in FFMPEG_LIBS]
    if win:
        link = [a.cc] + tgt + objs + ['-o', out, '-L' + libdir, '-lSDL3', '-mconsole'] + ff
    else:
        link = [a.cc] + tgt + objs + ff + ['-o', out, '-L' + libdir, '-lSDL3', '-Wl,-rpath,@executable_path']
        if not pre: link.append('-Wl,-rpath,' + libdir)
    p = subprocess.run(link, capture_output=True, text=True)
    if p.returncode: print(p.stdout + p.stderr); sys.exit('link failed')
    print('linked', flush=True)
    if win:
        shutil.copy2(os.path.join(sdl, 'bin', 'SDL3.dll'), os.path.dirname(out))
    elif pre:                                               # the game finds SDL3 next to itself
        for d in glob.glob(os.path.join(libdir, 'libSDL3*.dylib')):
            dst = os.path.join(os.path.dirname(out), os.path.basename(d))
            if os.path.lexists(dst): os.remove(dst)
            if os.path.islink(d): os.symlink(os.readlink(d), dst)
            else: shutil.copy2(d, dst)
    print(f'built {out}', flush=True)

if __name__ == '__main__':
    main()
