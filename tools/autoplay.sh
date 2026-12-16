#!/bin/sh
# Smoke test: launch recompiled game, navigate menus into an endless game, capture frames.
S="${1:-$TEMP}"; T="$(cd "$(dirname "$0")" && pwd)"
cd "${TG_GAME_DIR:-$(python -I -c "import json;print(json.load(open('$T/../launcher.json'))['game_dir'])")}"
(RECOMP_TRACEW=1 RECOMP_NOBOX=1 timeout 400 "$T/../build/"trafficgiant_recomp.exe &)
sleep 12; python -I $T/sendkey.py trafficgiant_recomp.exe esc >/dev/null
sleep 10; python -I $T/sendkey.py trafficgiant_recomp.exe click 450 200 >/dev/null
sleep 5;  python -I $T/sendkey.py trafficgiant_recomp.exe click 380 540 >/dev/null
sleep 5;  python -I $T/sendkey.py trafficgiant_recomp.exe click 340 540 >/dev/null
sleep 5;  python -I $T/sendkey.py trafficgiant_recomp.exe click 340 540 >/dev/null
sleep 25; python -I $T/winshot.py trafficgiant_recomp.exe "$S/g1.png" screen >/dev/null
sleep 5

tasklist | grep -i trafficgiant_recomp >/dev/null && echo ALIVE || echo DEAD
grep -a "host exc\|trap" recomp.log | head -3
taskkill //F //IM trafficgiant_recomp.exe >/dev/null 2>&1
