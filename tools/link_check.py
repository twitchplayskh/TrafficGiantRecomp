#!/usr/bin/env python3
"""Links the portable runtime library (tools/build_port.py --make-lib) into a whole program, with
an empty stand-in for the game code: the release build has no game code (it is only ever made on
the player's machine), and this still shows a symbol the runtime needs that no library has.

The symbols the lifted code defines (the function and import tables, the image, the originals of
overridden functions: g_*, F_*, ORIG_*) get empty definitions; anything else undefined fails.

usage: link_check.py --target win64|mac --lib DIR [--cc clang]     (DIR: lib/ with libtgport.a ...)"""
import argparse, glob, os, re, subprocess, sys, tempfile

GEN = re.compile(r'^_?(g_\w+|F_[0-9A-F]{8}\w*|ORIG_[0-9A-F]{8})$')
FFMPEG_LIBS = ['avformat', 'avcodec', 'swscale', 'swresample', 'avutil']

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--target', required=True, choices=['win64', 'mac'])
    ap.add_argument('--lib', required=True, help='prefix with lib/: libtgport.a, SDL3 and maybe FFmpeg')
    ap.add_argument('--sdl', help='SDL3 prefix when it is not under --lib')
    ap.add_argument('--cc', default=os.environ.get('CC', 'clang'))
    a = ap.parse_args()
    win = a.target == 'win64'
    lib = os.path.join(os.path.abspath(a.lib), 'lib')
    sdl = os.path.join(os.path.abspath(a.sdl), 'lib') if a.sdl else lib
    tgt = ['--target=x86_64-w64-mingw32'] if win else ['-arch', 'arm64', '-mmacosx-version-min=11.0']
    ff = [os.path.join(lib, f'lib{n}.a') for n in FFMPEG_LIBS if os.path.exists(os.path.join(lib, f'lib{n}.a'))]
    whole = ['-Wl,--whole-archive', os.path.join(lib, 'libtgport.a'), '-Wl,--no-whole-archive'] if win else \
            ['-Wl,-all_load', os.path.join(lib, 'libtgport.a')]
    tmp = tempfile.mkdtemp()
    out = os.path.join(tmp, 'check' + ('.exe' if win else ''))

    def link(extra):
        cmd = [a.cc] + tgt + extra + whole + ff + ['-L' + sdl, '-lSDL3', '-o', out]
        if win: cmd.insert(1, '-Wl,--error-limit=0')
        p = subprocess.run(cmd, capture_output=True, text=True)
        return p.returncode, p.stdout + p.stderr

    rc, msg = link([])
    if rc == 0: print('link check: links without the game code?'); return
    # lld: "undefined symbol: NAME"; ld64: '  "_NAME", referenced from:'
    names = set(re.findall(r'undefined symbol: (\S+)', msg)) | set(re.findall(r'^\s+"(_\S+)", referenced from', msg, re.M))
    if not names: print(msg); sys.exit('link check: the link failed for another reason')
    gen = sorted(n for n in names if GEN.match(n))
    other = sorted(names - set(gen))
    if other:
        print('link check: undefined symbols no library defines:\n  ' + '\n  '.join(other))
        sys.exit(1)
    stub = os.path.join(tmp, 'gen_stub.c')
    with open(stub, 'w') as f:
        for n in gen:
            c = n[1:] if not win and n.startswith('_') else n          # Mach-O adds a leading '_'
            f.write(f'char {c}[16] __attribute__((aligned(16)));\n')
    rc, msg = link([stub])
    if rc: print(msg); sys.exit('link check: the link with the stand-in failed')
    print(f'link check: ok ({len(gen)} symbols come from the game code)')

if __name__ == '__main__':
    main()
