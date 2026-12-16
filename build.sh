#!/bin/sh
# Build the recompiled executable. Usage: ./build.sh [game_exe]
set -e
cd "$(dirname "$0")"
# the game folder: $TG_GAME_DIR, else the one the launcher saved (launcher.json), else Steam's default
GAME_DIR="${TG_GAME_DIR:-$(python -I -c "import json;print(json.load(open('launcher.json'))['game_dir'])" 2>/dev/null)}"
GAME_DIR="${GAME_DIR:-C:/Program Files (x86)/Steam/steamapps/common/Traffic Giant}"
EXE="${1:-$GAME_DIR/trafficgiant.exe}"
CC="clang --target=i686-w64-mingw32"
CFLAGS="-O2 -march=native -fno-strict-aliasing -fwrapv -fno-delete-null-pointer-checks -Iruntime -Igen -w"
if [ -z "$SKIPGEN" ]; then
    mkdir -p build
    python -I lifter/main.py "$EXE" gen runtime > build/lift.log 2>&1 || { cat build/lift.log; echo "lift failed"; exit 1; }
    grep -vE "^round" build/lift.log
fi
mkdir -p build/obj
ls gen/*.c runtime/*.c | xargs -P "$(nproc)" -I{} sh -c '$0 $1 -c "{}" -o "build/obj/$(basename {} .c).o"' "$CC" "$CFLAGS"
(cd gen && $CC -c image.S -o ../build/obj/image.o)
$CC -c runtime/bridge.S -o build/obj/bridge.o
$CC -O2 build/obj/*.o -o build/trafficgiant_recomp.exe \
    -Wl,--image-base,0x60000000 -Wl,--disable-dynamicbase -Wl,--stack,0x400000 -mwindows \
    -luser32 -lgdi32 -lcomdlg32 -lkernel32 -ld3d11 -ldxgi -ldxguid -luuid -lole32 -lmfplat -lmfreadwrite -lmfuuid -lwinmm
for i in 1 2 3 4 5; do python -I tools_copyres.py "$EXE" build/trafficgiant_recomp.exe && break; sleep 2; done
echo built build/trafficgiant_recomp.exe
