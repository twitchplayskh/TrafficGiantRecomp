# Traffic Giant static recompiler: technical notes

Lifts `trafficgiant.exe` (PE32, i386, MFC + a later MSVC D3D9 wrapper) to C, then
compiles it with Clang (`--target=i686-w64-mingw32 -O2 -march=native`) into
`build/trafficgiant_recomp.exe`. The guest x86 code never runs natively: the
original image is mapped at `0x400000` non-executable and used for data only.

## Launcher

`Traffic Giant Recomp.exe` (built from `tools/launcher_stub.c`) opens `tools/launcher.py`, the
same launcher as the Tropico recomp's, with Traffic Giant's text and icon:

- It **detects** the game: the saved choice (`launcher.json`), else the Steam install (any
  Steam library, found through `appmanifest_672710.acf`), else a GOG install, else Browse.
  It never changes or deletes the install.
- It checks `trafficgiant.exe` against `tools/game.sha256` (the Steam release).
- **Build & Play** runs `tools/build.py --game DIR --out game`. That script does what
  build.sh does, without a shell: lift (skipped when nothing changed), compile, link and copy
  the resources. It takes about 40 s. The game then starts from `game\trafficgiant_recomp.exe`,
  with the game folder as its working directory. Afterwards the button says **Play**;
  **Rebuild** lifts and compiles again.
- The build needs Python 3 with `capstone` and `pefile`, and clang (llvm-mingw, from
  `toolchain\*\bin` or PATH). Without a bundled `python\` folder the exe uses the installed
  `pythonw.exe`.
- Command line: `python tools/launcher.py --game DIR [--build|--rebuild] [--play]`.
- Updates: `tools/updater.py` offers each newer GitHub release of `REPO`
  (`TGIANT_UPDATE_REPO` overrides it; `TGIANT_NO_UPDATE=1` turns it off). Only a release folder
  (one with the bundled `python\`) updates itself.
- Releases: `python tools/make_release.py --release dist\TrafficGiantRecomp-X.Y.Z-win --zip
  dist\TrafficGiantRecomp-X.Y.Z-win.zip` (and `--repo DIR` for the source tree). It bundles this
  Python with capstone and pefile and the i686 part of llvm-mingw, and fails if any file holds
  bytes of `trafficgiant.exe`. Bump `VERSION` in `tools/launcher.py` and the `.rc` first.
- The icon is our own art: `tools/make_icon.py` writes `assets/launcher.ico` and `assets/launcher.png`.
- Rebuild the exe after changing the stub or the icon:
  `windres tools/launcher_stub.rc -O coff -o build/launcher_stub.res -F pe-x86-64 && clang -O2 -municode -mwindows tools/launcher_stub.c build/launcher_stub.res -o "Traffic Giant Recomp.exe"`

## Build / run

```
sh build.sh            # lift + compile + link (~1 min); SKIPGEN=1 skips lifting
sh relink.sh           # runtime-only rebuild
```

Run with the game folder as working directory:

```powershell
Start-Process .\build\trafficgiant_recomp.exe -WorkingDirectory "C:\Program Files (x86)\Steam\steamapps\common\Traffic Giant"
```

Logs go to `build/recomp.log` (or `recomp_parent.log`). Env vars: `RECOMP_TRACE=1` (every API call,
callback, landing), `RECOMP_TRACEAPI=Name1,Name2` (trace only those imports), `RECOMP_STATS=1`
(per-second counters incl. presents), `RECOMP_NOBOX=1` (no error dialogs), `RECOMP_MONITOR=n`
(use `\\.\DISPLAYn` instead of the largest monitor), `RECOMP_RES=WxH` (override the native
game resolution), `RECOMP_UISCALE=n` (in-game UI scale, default monitor height / 1080, so 2 at
4K; 1 turns it off), `RECOMP_UIBAR=n` (height of the game's bottom UI strip, default 160), `RECOMP_SCROLLRATE=n`
(edge-scroll steps per second, default 60; `frame` = the original one step per frame),
`RECOMP_SCROLLSTEP=2` (full-size scroll steps instead of half), `RECOMP_UPTIMECLOCK=1` (the
original uptime-based clock, to reproduce the vehicle bug), `RECOMP_CLOCKPROF=1` (who reads
the game clock), `RECOMP_FAKECURSOR=x,y` (pin the cursor position the game sees, for tests), `RECOMP_WIDEUI=0|1`
(override the saved "Widescreen split UI" setting), `RECOMP_RAWFRAME=1` (show the game's frame
as it is, without the UI composition), `RECOMP_DUMPIFC=dir` (dump the UI scripts the game loads),
`RECOMP_DRAGSPEED=k` (right-drag scrolling: screen pixels per pixel of mouse movement, default 1),
`RECOMP_ZOOMX=f` (the extra zoom level's magnification, 1.1-3, default 1.5).
`RECOMP_LOCKCURSOR=0` (or `recomp.ini [input] LockCursor=0`) lets the mouse leave the game's
monitor. By default it is held there while the game is in front and let go on Alt+Tab.

The exe finds the game folder by itself when it is not started from it (a double-click in
`build\` or `game\`): `recomp.ini [paths] GameDir`, the exe's own folder, then Traffic Giant
in each Steam library. It saves the folder it found as GameDir; without a game folder it says
so instead of crashing.

## Layout

| Path | Role |
|---|---|
| `lifter/x86dec.py` | Capstone wrapper -> compact instruction model |
| `lifter/analysis.py` | Function discovery (recursive descent, call targets, pointer scans of data *and* code sections, code immediates), jump-table recovery, per-function CFG, EH/continuation "interior entry" detection |
| `lifter/flags.py` | Per-instruction flag def/use and CFG backward liveness |
| `lifter/codegen.py` | x86 -> C translation (integer, string ops, x87 via opcode decoding, SSE/SSSE3/SSE4.2 subset) |
| `lifter/main.py` | Driver; writes `gen/` (48 C files, function table, import table, image blob) |
| `runtime/cpu.h` | CPU state, memory macros, lazy-flag evaluators, x87 helpers, string-op shortcuts |
| `runtime/runtime.c` | Loader, O(1) dispatch, host<->guest bridges, landing pads, VEH, diagnostics |
| `runtime/bridge.S` | Native call bridge and host->guest callback entry (asm) |
| `runtime/hle.c` | Hand-written HLE (see below) |
| `runtime/ddraw.c` | Native DirectDraw 1/2/4/7 (surfaces, blitter, flip chain), replaces the Steam D3D9 wrapper |
| `runtime/present.c` | Monitor selection, display virtualisation, D3D11 presenter (sharp-bilinear scaling) |
| `runtime/widescreen.c` | Display options added to the game: "Widescreen split UI", the 1920x1080 / 2560x1440 resolutions, the extra zoom level, mouse-wheel zoom |
| `runtime/input.c` | Mouse / window-geometry translation between the game's virtual mode and the real monitor |
| `runtime/amstream.c` | Native multimedia-stream video player (Media Foundation video + waveOut audio) |
| `tools/` | `winshot.py`, `sendkey.py`, `fps.py`, `autoplay.sh` smoke-test helpers |

## Translation / optimisations

* **Register caching**: guest registers are C locals, spilled only around calls/exits.
* **Lazy flags + CFG liveness**: 205,618 flag-defining instructions, flags live after only
  36,416 (17.7%); the rest emit no flag code. Live flags are kept as `(cc_op, dst, src, aux)`
  locals with constant `cc_op`, so clang folds `cmp/test + jcc` into one native compare,
  even across blocks.
* **Rewrites**: zero idioms; `rep movs/stos` -> `memmove`/`memset`; `repne scasb` -> `memchr`;
  import thunks called directly; jump tables -> C `switch` on the index; unresolved
  indirect jumps -> local `switch` over the function's blocks with runtime fallback;
  `div/idiv` as inline native instructions.
* **Dispatch**: indirect calls use a direct guest-address -> function map (O(1)).
* **Exceptions**: guest SEH chain lives in a per-thread fake TEB; `RaiseException`/
  `RtlUnwind` are emulated; catch/`__except` continuations land via setjmp/longjmp into the
  owning lifted frame.

Coverage: 7,778 functions / ~573k instructions; every reachable mnemonic is translated
(the only `unsupported` hits are 3 `enter` instructions in data misdecoded as code).

## Native display (4K)

The Steam build draws through a bolted-on DirectDraw-to-D3D9 wrapper (guest code at
`0x598000+`). The recompiler bypasses it: `OVERRIDE(0xADDR)` in `runtime/*.c` replaces a whole
guest function with native code (the lifter emits `F_ADDR` as a call to `ovr_0xADDR`, and keeps
the lifted body as `ORIG_ADDR` so an override can wrap it: `ORIG(004A6970)(c)`).
Overridden: `0x5051a6` DirectDrawCreateEx, `0x5985b0` resolution table, `0x59a300`
CoCreateInstance hook (AMMultiMediaStream), `0x59a3c0` PeekMessage hook.

* The desktop mode never changes. The game window covers the target monitor (the largest
  one by default, physical pixels via per-monitor DPI awareness) and the game's frame is
  scaled into an aspect-correct viewport: 640x480 videos and 800x600 menus are pillarboxed
  at 4:3, the in-game mode is native 1:1 apart from the UI strip (see UI scaling).
* The game's widescreen resolution slot (slot 3 of the table its options use, re-anchored by
  height) is the default and is filled from the monitor's native size (it is labelled 3840 x 2160).
* Resolutions: Settings > Graphic/sound has 800 x 600, 1024 x 768, 1920 x 1080, 2560 x 1440 and
  the monitor's size (sizes larger than the monitor are left out). 1920 x 1080 and 2560 x 1440
  are slot 3 at another render size: the game renders at that size (plus the strip's 160 rows)
  and the presenter scales the picture to the monitor (2x and 1.5x on a 4K monitor). The UI
  scale is the render height / 1080 (1 at 1080p and 1440p, 2 at 4K), so the strip is the same
  size on screen at 1080p and 4K and three quarters of it at 1440p; cursors follow (UI scale times
  the presenter's scale). The choice is saved in `build/recomp.ini` (`[display] Resolution` =
  1080, 1440 or 0 for the monitor's size) and can be changed in game. On a slot change the game
  carries its UI across by the difference between the old and new slot's size; between two of
  our sizes, which are both slot 3, it saw none (the strip's header stayed at the old height and
  drew outside a smaller frame). For that return to the game, slot 0 (640x480, used only by the
  intro) holds the old size and is made the old slot (`0x4f1dc0`, `0x4f9b30`).
* UI scaling: the game draws the city and its 1280x160 UI strip (anchored bottom-left) into one
  software frame, so the UI cannot be told apart at the DirectDraw level; it can by position. The
  game is run at the monitor size plus 160 rows (3840x2320): the map's clip rect ends at
  "height - 160", so the map fills the monitor's 2160 rows and the strip gets the extra rows to
  itself (the map never draws there). The presenter composes the picture from the two parts
  in one of two layouts:
  * classic: map rows 0-1839 1:1, the strip under them at 2x (1280x160 -> 2560x320). The map's
    hidden rows 1840-2159 are drawn by the game but not shown;
  * widescreen split UI (default): the whole map 1:1, the strip cut at x=660 (between the green
    information panel and the minimap) and drawn at 2x in the bottom-left (icons + information
    panel) and bottom-right (minimap + the three camera views) corners, the map visible between
    them.
  The mouse mapping is piecewise to match, so the UI buttons and the map both take clicks where
  they are drawn. All the game's windows dock into the strip. The view's centre is moved to the
  middle of the visible map (zooming keeps that point). The pause menu (Esc) is the 800x600 menu
  screen, pillarboxed like the main menu.
* "Widescreen split UI" is a checkbox added to Settings > Graphic/sound (under Left-hand
  traffic). The screen is built from a UI script (`fe_grafik.ifc` in the game's archive); while it
  loads, lines are appended to it (a `CheckButton=` and its `TextField=` label for this and for
  each added resolution; the slot-3 box moves to a second column and the first column's labels
  are narrowed so they do not paint over it) and the screen's name->handler table gets entries
  bound to native handlers registered at spare guest addresses (`rt_register_fn`). The
  resolution boxes behave as one radio group with the game's own (its handlers are wrapped). OK commits it with the other options; it is saved in
  `build/recomp.ini` (`[display] WidescreenSplitUI`). The game mode is the same in both layouts,
  so the switch applies on Continue without moving anything in the game.
* Zoom: the mouse wheel zooms in and out one level per notch (the minimap's +/- buttons'
  functions). One level closer than the game's closest is added: the game's map view is made
  1.5x smaller than the screen area and the presenter enlarges it to fill the area; the mouse
  mapping and edge scrolling follow. When the game sets a mode (returning from a menu) it builds
  its renderer from the view, so the full view is used for that and the extra level comes back
  on the next frame.
* Cursors: the game's own cursors (resources 0x97-0x9D, real Windows cursors) are loaded at
  their 32x32 resource size and enlarged by how large the UI appears on the monitor
  (nearest-neighbour; 64x64 at 4K and at 1080p on a 4K monitor, hotspot scaled too); `SetCursor`
  picks the size in use, so a resolution change applies at once. System cursors are left to
  Windows' DPI scaling.
* Surfaces are DIB sections in host memory; the game writes them directly after `Lock`.
  Blits, colour keys, colour fill, stretch and mirroring are done in C. `Flip` (and full-screen
  blits to the primary) present immediately; partial updates are presented from the idle loop.
* Presentation: 16-bit frames are uploaded as an `R16_UINT` texture, unpacked from RGB565 in a
  pixel shader and scaled with sharp-bilinear filtering onto a flip-model swap chain.
  V-Sync is a box on the Graphics screen (`recomp.ini [display] VSync`, default on;
  `RECOMP_VSYNC=0/1` overrides). On, each frame waits for the monitor's refresh. Off, frames
  are shown at once (`DXGI_PRESENT_ALLOW_TEARING` where the system supports it, which the log
  reports) and DirectDraw's `WaitForVerticalBlank` no longer waits.
  GDI `StretchDIBits` is the fallback if D3D11 is unavailable.
* Coordinates: mouse messages, `GetCursorPos`/`SetCursorPos`/`ClipCursor`, `GetMessagePos`,
  `WindowFromPoint`, client/window rects, `ClientToScreen`/`ScreenToClient`/`MapWindowPoints`
  and `GetSystemMetrics(SM_C?SCREEN)` are translated between the virtual mode and the
  monitor, so the game sees exactly the fullscreen geometry it was written for.
* Videos: a native `IAMMultiMediaStream`/`IDirectDrawMediaStream`/`IDirectDrawStreamSample`
  decodes the MPEG-4 AVIs with Media Foundation into the game's surface on schedule; the
  soundtrack is decoded to PCM and streamed through `waveOut`.

## Settings menu: Graphics and Sound

* The Settings menu's "Graphics/Sound" entry is now "Graphics", with a new "Sound" entry under
  it. The menu picture gets a matching bracket and lines for the new row.
* Graphics no longer has the sound box. The white square painted under it in the background is
  blended into the map around it.
* Sound is the graphics screen (`fe_grafik.ifc`) with its graphics options hidden. It has the
  "Sound effects on" box and five volume levels (0-100, steps of 10, arrow buttons). Each arrow
  click plays a sound of that group at the new level. OK saves to `recomp.ini [sound]`
  (`Master`, `Interface`, `Traffic`, `Vehicles`, `Ambience`); Cancel restores the levels.
* The game plays up to 7 sounds at once, one per DirectSound channel. `runtime/sound.c` adds
  master + group attenuation (20·log10 of the level, in hundredths of a dB) to the volume of every
  play call (`0x4fbda0`). Groups by channel: Interface = 0, Traffic = 1 (city noise),
  Vehicles = 2, 5, 6, Ambience = 3, 4. `RECOMP_SOUNDLOG=1` logs each play.
* Script lines are added in the archive-read hook, only to the script's own entry. The bitmaps
  the script names are read while it is parsed, and their headers must stay untouched.
  `RECOMP_DUMPIFC=<folder>` writes every UI script as it is loaded.

## HLE layer

All 423 imports (13 DLLs) have an HLE entry. Kinds:

* **Emulated**: `GetModuleHandleA`, `GetProcAddress` (returns HLE markers), SEH
  (`RaiseException`, `RtlUnwind`, unhandled filter), `Interlocked*`, `ExitProcess`,
  `RegisterClassA`/`GetClassInfoA`/`Get|SetWindowLongA`/`GetClassLongA` (callback and
  HINSTANCE translation), `GetOpenFileNameA`/`GetSaveFileNameA` (hook wrapping).
* **Marshalled pass-through** (generated): stdcall arguments come from the guest stack using
  exact sizes from the import libraries, `HINSTANCE` 0x400000 maps to the recompiled module
  (which carries the original resources), callback parameters become host thunks, and results
  are unwrapped.
* **COM** (DirectInput, DirectSound, other `CoCreateInstance` classes): host objects
  are called through the generic native bridge. Guest-implemented COM objects handed to the
  host are bound lazily: the non-executable guest image makes a host call into it fault, and
  the VEH redirects it into a host->guest thunk.

## Status / known limits

* Boots, plays the intro video, runs all menus, loads a city and runs the simulation
  (2+ min smoke test, no faults). With the native display: intro videos pillarboxed with audio,
  menus at 4:3, gameplay at 3840x2160, about 210 presented frames/s in game
  (`tools/autoplay4k.sh`).
* Visible update rate in game ≈ 2.9/s versus ≈ 2.5/s for the original exe, measured with
  `tools/fps.py`. The car "stop-motion" is the game's own tick rate, not translation overhead.
* `lock` prefixes are not atomic (except the Interlocked APIs); x87 uses 64-bit doubles
  (the CRT runs at 53-bit precision, so results match).
* One intermittent NULL dereference in lifted code was seen once in an early run and not
  reproduced since.
* Reported crashes of the original (Steam discussions and reviews) not reproduced here: crashes
  or freezes while building rail track (S-Bahn, monorail, suspension railway; workaround: hide
  traffic and pedestrians in the information panel's eye tab), saves that will not load with
  about 20 lines, and crashes in year 10 or after hours of play. The rail types concerned are
  only available years into a game, and laying track needs real mouse input (the game reads
  buttons through DirectInput), so the test scripts cannot reach them yet. A host fault now logs
  the guest functions on the host stack (`recomp_parent.log`, "host stack:"), which locates a
  crash in the original code when one happens.

## Timing fixes

`runtime/timing.c`. The main loop is `0x4f85c0`. Every pass is a frame. A simulation tick runs
when the game clock (`0x44a570`, object `[0x56c7f0]`) is 100 ms past the last one (10 ticks/s
at speed 1). Between ticks, vehicles are placed per frame by interpolating along their
current segment against the clock (`0x4d8650`, called from `0x4359e0`).

* **Vehicles moving at "1 fps".** The clock is built on `timeGetTime()`, i.e. Windows uptime,
  and its constructor counts it twice. The interpolation loads the clock as unsigned, but the
  segment start time with `fisub`/`fidiv dword`, i.e. signed. After ~12.4 days of uptime the
  values pass 2^31: the progress fraction is then millions, it is clamped to 1, and every
  vehicle sits at the end of its segment until the next one starts. That is the snapping. A
  driver update "fixed" it because it meant a reboot. Fix: the game's `timeGetTime` counts from
  launch (`HLE(winmm, timeGetTime)`). The game only uses its differences, and the clock now
  stays below 2^31 for ~12 days of continuous play. Measured on one vehicle: t was 13,338,408
  per frame before, and 0.40, 0.52, 0.63, 0.75 ... after.
* **Edge scrolling speed.** `0x4f8a60` moved the view by `2 << zoom` tiles on every frame the
  cursor touched an edge, so the speed was the frame rate (~240 steps/s here). It is
  reimplemented (same edges, corners and bounds) on a real-time step clock: 60 steps/s of half
  the original size (44 px horizontal, 28 px vertical), i.e. the original speed at 30 fps with
  smaller jumps. The picture shift is still the game's `0x4f8fb0`.
* **Right-button drag speed.** `0x4f8cd0` runs every frame while the right button is held: it
  takes the cursor's offset from where the drag began, warps the cursor back, and moved the view
  by `offset % 10` tiles per axis - the remainder, not a scaled distance, so each small movement
  became up to 9 tiles (200-400 px) per frame, more often the higher the frame rate. It is
  reimplemented to move the picture by the mouse's movement (1 screen pixel per pixel,
  `RECOMP_DRAGSPEED`), in the original's direction, whatever the frame rate; fractions of a tile
  carry over to the next frame, and movement into a map bound is dropped.
* **Freeze while right-dragging.** The renderer's depth buffer keeps, in each entry's low 6
  bits, how many pixels from there share its depth (counting down to 1). The sprite drawers
  (`0x47b0a0` and others) skip ahead by that count, so an entry of 0 made them loop forever.
  Such entries turned up while dragging the map at the closest zoom levels. Before each redraw
  pass (`0x4a0020`) a 0 count inside the clip rectangle is made 1 ("this pixel alone", which
  never draws wrongly). `RECOMP_ZLOG=1` logs each repair.
* While the cursor is outside the game's monitor, or the game is not in front, the game sees
  the last position it had, instead of a position clamped to the screen edge (which
  scrolled the map forever while the mouse was on another monitor).
