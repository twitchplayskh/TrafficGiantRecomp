#!/bin/sh
# Smoke test for the native 4K display: intro -> menus (800x600 virtual) -> endless game.
S="${1:-$TEMP}"; T="$(cd "$(dirname "$0")" && pwd)"; K="python -I $T/sendkey.py trafficgiant_recomp.exe"
cd "${TG_GAME_DIR:-$(python -I -c "import json;print(json.load(open('$T/../launcher.json'))['game_dir'])")}"
(RECOMP_STATS=1 RECOMP_NOBOX=1 timeout 400 "$T/../build/"trafficgiant_recomp.exe &)
sleep 10; $K esc >/dev/null
sleep 8;  python -I $T/shot4k.py "$S/m1.png" >/dev/null
$K vclick 450 200 800 600 >/dev/null
sleep 5;  $K vclick 380 540 800 600 >/dev/null
sleep 5;  $K vclick 340 540 800 600 >/dev/null
sleep 5;  $K vclick 340 540 800 600 >/dev/null
sleep 30; python -I $T/shot4k.py "$S/g1.png" >/dev/null
tasklist | grep -i trafficgiant_recomp >/dev/null && echo ALIVE || echo DEAD
