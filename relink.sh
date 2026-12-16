#!/bin/sh
# Recompile runtime only and relink (fast iteration).
set -e
cd "$(dirname "$0")"
# the game folder: $TG_GAME_DIR, else the one the launcher saved (launcher.json), else Steam's default
GAME_DIR="${TG_GAME_DIR:-$(python -I -c "import json;print(json.load(open('launcher.json'))['game_dir'])" 2>/dev/null)}"
GAME_DIR="${GAME_DIR:-C:/Program Files (x86)/Steam/steamapps/common/Traffic Giant}"
CC="clang --target=i686-w64-mingw32"
for f in runtime/*.c gen/imports.c gen/ftable.c; do $CC -O2 -march=native -fno-strict-aliasing -fwrapv -Iruntime -Igen -w -c $f -o build/obj/$(basename $f .c).o; done
$CC -c runtime/bridge.S -o build/obj/bridge.o
$CC -O2 build/obj/*.o -o build/trafficgiant_recomp.exe -Wl,--image-base,0x60000000 -Wl,--disable-dynamicbase -Wl,--stack,0x400000 -mwindows -luser32 -lgdi32 -lcomdlg32 -ld3d11 -ldxgi -ldxguid -luuid -lole32 -lmfplat -lmfreadwrite -lmfuuid -lwinmm
for i in 1 2 3 4 5; do python -I tools_copyres.py "$GAME_DIR/trafficgiant.exe" build/trafficgiant_recomp.exe >/dev/null && break; sleep 2; done
