# Traffic Giant Recomp

An unofficial static recompilation of **Traffic Giant** (JoWooD, 2000) for modern Windows.
The game's x86 code is translated to C and compiled into a new native program, with a new
display layer, so the game runs smoothly at native 4K and widescreen resolutions.

**This repository contains no part of the game.** You need your own copy of Traffic Giant
(the Steam release). The launcher turns it into the recompiled game on your PC.

## Original vs. recomp

Same city, same moment, same zoom level. The original game tops out at 1920x1080; the recomp
draws the whole picture at your monitor's own resolution, here 3840x2160. The yellow box is
everything the original shows.

![How much of the city the original and the recomp show](docs/images/compare_view.jpg)

The bottom control bar: in the original it stops short of the screen edge. The recomp splits it
to both edges (the city shows between the halves) and scales it to the resolution.

![The original control bar and the widescreen split UI](docs/images/compare_ui.jpg)

A new zoom level closer than the original's closest, on the mouse wheel:

![The original's closest zoom and the new extra zoom level](docs/images/compare_zoom.jpg)

Full screenshots: [original at 1920x1080](docs/images/original_1080p.jpg) ·
[recomp at 3840x2160](docs/images/recomp_4k.jpg)

## Features

- **Native resolutions.** 3840 x 2160 (or your monitor's own size), 2560 x 1440 and
  1920 x 1080, sharp scaling, no desktop mode change. Menus and videos stay at 4:3.
- **Widescreen split UI**: the bottom control strip is split to the screen edges instead of
  stretched. The UI is scaled to match the resolution.
- **Extra zoom level**, **mouse-wheel zoom**, smooth right-drag scrolling.
- **Graphics and Sound settings**: the old "Graphics/Sound" screen is now two screens. Sound
  has separate volume levels for Master, Interface, Traffic noise, Vehicles and Ambience.
- **V-Sync** on/off on the Graphics screen.
- The mouse stays on the game's monitor while the game is in front (Alt+Tab lets it go).
- **Fixes**: vehicle movement timing, a freeze while right-dragging the map at close zoom,
  crashes when started outside the game folder.
- Native DirectDraw, DirectSound and video playback (Media Foundation): no D3D9 wrapper.

## Install (players)

1. Download `TrafficGiantRecomp-<version>-win.zip` from
   [Releases](https://github.com/twitchplayskh/TrafficGiantRecomp/releases) and unpack it anywhere.
2. Start **Traffic Giant Recomp.exe**.
3. It finds your Steam install (or press **Browse**), checks the game version, then
   **Build & Play** makes the recompiled game. That takes about a minute, once.
   Afterwards the button just says **Play**.

The release bundles everything the build needs (Python with capstone and pefile, and the
32-bit part of the llvm-mingw Clang toolchain). Your game folder is only read: the game is
built into the `game` folder next to the launcher. The launcher offers new releases itself.

### Mac (Apple Silicon, in testing)

Download `TrafficGiantRecomp-<version>-mac.zip`, move **Traffic Giant Recomp.app** to
Applications and open it with right-click > **Open** (the app is not notarized). It needs
Apple's Command Line Tools (it asks macOS to install them) and the game's files from the
Steam release, copied from a Windows PC. The launcher builds a native arm64 game from your
`trafficgiant.exe`, the same way as on Windows; `READ ME FIRST.txt` in the zip has the details.

## Building from source

Requirements: Windows 10/11, Python 3.11+ with `pip install capstone pefile`, and
[llvm-mingw](https://github.com/mstorsjo/llvm-mingw) (`clang` on PATH), plus your own
`trafficgiant.exe` (Steam release, SHA-256 in `tools/game.sha256`).

```powershell
python tools/launcher.py                                    # the launcher window
python tools/build.py --game "C:\...\Traffic Giant"          # or just build: build\trafficgiant_recomp.exe
```

or from Git Bash: `sh build.sh` (lift, compile and link), `sh relink.sh` (runtime changes only).
The scripts find the game through `TG_GAME_DIR`, else the folder saved by the launcher.
Run the result with the game folder as its working directory.

Making a release: `python tools/make_release.py --release dist\TrafficGiantRecomp-1.0.0-win --zip dist\TrafficGiantRecomp-1.0.0-win.zip`.

## How it works

| Path | Role |
|---|---|
| `lifter/` | Disassembles `trafficgiant.exe` (Capstone), finds functions and jump tables, and writes C for each function into `gen/` |
| `runtime/` | Hand-written C: CPU state and helpers, loader and dispatch, the HLE layer for all 423 Windows imports, native DirectDraw and D3D11 presenter, input, sound, video, the added options and fixes |
| `tools/` | Launcher, build script, updater, release script, test helpers |

The original code never runs natively: its image is mapped for data only and every function
runs as compiled C. Single functions are replaced with native code (`OVERRIDE(0xADDR)` in
`runtime/`) where the game is changed or fixed.
Full notes: [docs/TECHNICAL.md](docs/TECHNICAL.md).

## Legal

Traffic Giant is the property of its respective owners. This project is not affiliated with
or endorsed by them, and distributes no game code or data: everything made from the game is
created locally from your own copy. Buy the game on Steam.
