#!/usr/bin/env python3
"""Makes "Traffic Giant Recomp.app", the Mac release (run on macOS, by the GitHub workflow
.github/workflows/mac.yml). Like the Windows release it holds nothing of the game: the player's
own trafficgiant.exe is turned into the game on their Mac.

  Contents/MacOS/Traffic Giant Recomp   starts the launcher with the bundled Python
  Contents/Resources/
    tools/ lifter/ runtime/            the launcher, the lifter and the runtime's sources and headers
    third_party/sse2neon.h             the SSE intrinsics on NEON, for the lifted code
    runtime-lib/                       the runtime built for Apple Silicon (tools/build_port.py
                                       --make-lib) with FFmpeg and SDL3: lib/ and include/
    python/                            a Python with tkinter, capstone and pefile
    AppIcon.icns

usage: make_mac_app.py --runtime-lib DIR --python DIR --out DIR [--version V]"""
import argparse, glob, os, plistlib, shutil, stat, subprocess, sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
NAME = 'Traffic Giant Recomp'
TOOLS = ['launcher.py', 'build.py', 'build_port.py', 'updater.py', 'game.sha256']
SKIP = {'__pycache__', '.DS_Store'}

LAUNCH = '''#!/bin/sh
# Traffic Giant Recomp: the launcher, on the Python inside this app
RES="$(cd "$(dirname "$0")/../Resources" && pwd)"
exec "$RES/python/bin/python3" -I "$RES/tools/launcher.py" "$@"
'''

def copytree(src, dst):
    shutil.copytree(src, dst, symlinks=True, ignore=lambda d, names: [n for n in names if n in SKIP or n.endswith('.pyc')])

def icns(png, out):
    """AppIcon.icns from the launcher's PNG (sips and iconutil come with macOS)"""
    s = out + '.iconset'
    os.makedirs(s, exist_ok=True)
    for size in (16, 32, 128, 256, 512):
        for k, suffix in ((1, ''), (2, '@2x')):
            subprocess.run(['sips', '-z', str(size * k), str(size * k), png, '--out',
                            os.path.join(s, f'icon_{size}x{size}{suffix}.png')], check=True, capture_output=True)
    subprocess.run(['iconutil', '-c', 'icns', s, '-o', out], check=True)
    shutil.rmtree(s)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--runtime-lib', required=True, help='prefix with lib/ (libtgport.a, FFmpeg, SDL3) and include/')
    ap.add_argument('--python', required=True, help='a relocatable Python (python-build-standalone "install_only")')
    ap.add_argument('--out', required=True, help='folder to write the app into')
    ap.add_argument('--version', default='')
    a = ap.parse_args()
    app = os.path.join(os.path.abspath(a.out), NAME + '.app')
    if os.path.exists(app): shutil.rmtree(app)
    con = os.path.join(app, 'Contents')
    res = os.path.join(con, 'Resources')
    os.makedirs(os.path.join(con, 'MacOS'))
    os.makedirs(os.path.join(res, 'tools'))

    # the sources the player's Mac builds from
    copytree(os.path.join(ROOT, 'lifter'), os.path.join(res, 'lifter'))
    copytree(os.path.join(ROOT, 'runtime'), os.path.join(res, 'runtime'))
    for t in TOOLS: shutil.copy2(os.path.join(ROOT, 'tools', t), os.path.join(res, 'tools', t))
    os.makedirs(os.path.join(res, 'third_party'))
    shutil.copy2(os.path.join(ROOT, 'third_party', 'sse2neon.h'), os.path.join(res, 'third_party'))
    os.makedirs(os.path.join(res, 'assets'))
    shutil.copy2(os.path.join(ROOT, 'assets', 'launcher.png'), os.path.join(res, 'assets'))
    for f in ('README.md', 'LICENSE'):
        if os.path.exists(os.path.join(ROOT, f)): shutil.copy2(os.path.join(ROOT, f), res)
    # the prebuilt runtime and Python
    copytree(os.path.abspath(a.runtime_lib), os.path.join(res, 'runtime-lib'))
    copytree(os.path.abspath(a.python), os.path.join(res, 'python'))
    for p in glob.glob(os.path.join(res, 'runtime-lib', 'lib', '*')):   # only what the build links
        if os.path.isdir(p) or not (p.endswith('.a') or '.dylib' in p):
            shutil.rmtree(p) if os.path.isdir(p) and not os.path.islink(p) else os.remove(p)

    # the program and its description
    exe = os.path.join(con, 'MacOS', NAME)
    with open(exe, 'w') as f: f.write(LAUNCH)
    os.chmod(exe, os.stat(exe).st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    icns(os.path.join(ROOT, 'assets', 'launcher.png'), os.path.join(res, 'AppIcon.icns'))
    ver = a.version.lstrip('vV') or '1.0.0'
    with open(os.path.join(con, 'Info.plist'), 'wb') as f:
        plistlib.dump({
            'CFBundleName': NAME, 'CFBundleDisplayName': NAME, 'CFBundleExecutable': NAME,
            'CFBundleIdentifier': 'io.github.trafficgiantrecomp.launcher', 'CFBundlePackageType': 'APPL',
            'CFBundleShortVersionString': ver, 'CFBundleVersion': ver, 'CFBundleIconFile': 'AppIcon',
            'LSMinimumSystemVersion': '11.0', 'LSArchitecturePriority': ['arm64'],
            'NSHighResolutionCapable': True, 'LSApplicationCategoryType': 'public.app-category.simulation-games',
        }, f)
    # an ad-hoc signature over everything inside (Apple Silicon runs nothing unsigned)
    subprocess.run(['codesign', '--force', '--deep', '--sign', '-', app], check=True)
    print(f'made {app}')

if __name__ == '__main__':
    main()
