# Porting: one core, two platforms (Windows, macOS on Apple Silicon)

Goal: a native arm64 macOS build of Traffic Giant Recomp, and one codebase where a feature added
once works on both platforms.

## What the game really needs

Measured with `RECOMP_APIUSE=file` (each import's name the first time it is called) over intro
video, menus, Settings, a new endless game, zoom and drag: **117 of the 423 imports** are called,
plus the 35 hand-written HLE functions, DirectSound, DirectInput and our own DirectDraw.

- KERNEL32: heap (`HeapAlloc/Free/Size/Create`, `GlobalAlloc/Lock/Free`, `LocalAlloc/ReAlloc`),
  files (`CreateFileA`, `ReadFile`, `_lopen/_lread/_llseek/_lclose/_hread`, `OpenFile`,
  `FindFirstFileA`, `CreateFileMappingA`, `MapViewOfFile`), threads and sync (`CreateThread`,
  `ExitThread`, `ResumeThread`, `CreateEventA`, `SetEvent`, `WaitForSingleObject`, critical
  sections, `Tls*`), CRT start-up (`GetCommandLineA`, `GetStartupInfoA`, `GetStdHandle`,
  `GetFileType`, `GetEnvironmentStringsW`, code pages, `MultiByteToWideChar`, `LCMapStringW`,
  `GetStringTypeW`), time (`GetLocalTime`, `GetSystemTimeAsFileTime`), `lstr*`.
- USER32 (MFC's frame window): window classes and `CreateWindowExA`, the message queue
  (`PostMessageA`, `SendMessageA`, `DispatchMessageA`, `TranslateMessage`, accelerators),
  `SetWindowsHookExA` / `CallNextHookEx` (MFC's CBT hook), `CallWindowProcA`, `Get/SetPropA`,
  `BeginPaint/EndPaint`, `DeferWindowPos`, `GetDC/ReleaseDC`, cursor, `LoadIconA`, `LoadImageA`,
  `LoadStringA`, rect helpers.
- GDI32: only `GetDeviceCaps`, `GetObjectA`, `DeleteObject`. **No text drawing**: the game draws
  its own fonts.
- Videos: AVI, MPEG-4 Part 2 (`FMP4`) at 640x480 with MP3 audio. macOS cannot decode these, so
  the Mac build bundles a minimal FFmpeg (mpeg4 + mp3 decoders only, LGPL, as dylibs).

## Architecture

```
lifter/            x86 -> C, portable C only (no inline asm; DIV32U/DIV32S/RT_RDTSC/G2H from cpu.h)
runtime/core/      everything about the game: overrides and features (widescreen, zoom, timing,
                   sound groups, settings screens, V-Sync setting, depth-buffer repair...),
                   DirectDraw/DirectSound/DirectInput as guest-visible COM objects, and the
                   Win32 subset above, implemented in C on top of pal.h
runtime/pal/       the platform layer, as small as possible: window + input + present + audio
                   + video decode + files + threads + time. One implementation on SDL3 for both
                   platforms (pal_sdl.c), plus pal_win.c / pal_mac.c only where SDL has no answer.
```

- Guest memory: `G2H(a)` / `H2G(p)` in `runtime/cpu.h`. 32-bit Windows build: `GUEST_BASE 0`
  (guest addresses are host addresses, as before). 64-bit builds: the guest's 4 GB are reserved at
  `GUEST_BASE = 0x200000000` (a constant, so no extra load per access). The image is copied to
  `0x400000` inside it; guest heaps, stacks and the TEB are carved from it by the runtime's own
  allocator.
- The portable runtime also builds and runs as **x86-64 Windows** with SDL3. Every part of the
  Mac port except the last OS details is therefore tested on Windows first, and the Windows
  release can move to the same runtime once it matches the current one (then there is only one).
- macOS builds on GitHub Actions (`macos-14`, Apple Silicon). The release carries sources, a
  bundled Python (capstone, pefile, tkinter), SDL3 and the FFmpeg dylibs; the user's Mac lifts
  and compiles their own `trafficgiant.exe` with Apple's clang (Xcode Command Line Tools, which
  the launcher offers to install).

## Testing aids

- `RECOMP_APIUSE=file`: the imports the game calls, in first-call order.
- `RECOMP_SHOTDIR=dir`: create `dir\take` and the next presented frame is written to
  `dir\shot_N.bmp`. Tests read the game's own picture, not the desktop.

## Stages

1. **Portable lifter output** - done: no inline asm, `DIV32U/DIV32S`, `RT_RDTSC`, `G2H` in the
   SSE paths, `sse2neon.h` on arm64. The 32-bit Windows build is unchanged.
2. Runtime memory access through `G2H/H2G/GP` - the feature files (`widescreen.c`, `timing.c`,
   `sound.c`) are done; memory handed to the game comes from `rt_galloc` / `rt_gstr`.
   `ddraw.c` hands host pointers and host COM vtables to the game: it is rebuilt in stage 6 with
   guest-memory objects whose vtables point at registered native functions (the HLE convention).
   `hle.c`, `input.c`, `present.c`, `amstream.c` and `runtime.c` are the Windows platform layer.
3. **Portable core** - done (`runtime/port/core.c`, `host.c`, `pal_os.c`): 4 GB guest space at
   `GUEST_BASE`, image copy, size-class heap, handle table, per-thread CPU + TEB + stack in guest
   memory, dispatch (image functions, import markers `0xF0000000+16k`, native markers
   `0xF1000000+16k` for vtables and callbacks), landing/interior jumps, crash log.
4. **KERNEL32 subset** - done (`runtime/port/k32.c`): files (game folder seen as
   `C:\TrafficGiant`, case-insensitive), heap/Global/Local/Virtual, threads and events on SDL,
   critical sections, TLS, time, code pages, resources from the guest image, ini files, plus what
   the Steam wrapper's own CRT binds by name (`GetProcAddress` resolves anything the port has).
   The wrapper's Direct3D 9 probe is served by `runtime/port/d3d9.c`.
   Result: the x86-64 build runs the Steam wrapper and the original game's start-up up to its
   first USER32 call. `tools/build_port.py --target win64` builds it; `--target mac` for macOS.
5. **USER32 subset** - done (`runtime/port/user32.c`, `present_sdl.c`): classes, windows,
   message queue, hooks, paint, timers, real BMP loading; input from SDL, the game window
   following the virtual screen (WM_SIZE on each mode change, as on Windows).
6. **DirectDraw, DirectSound** - done. `runtime/port/ddraw.c`: guest-memory DirectDraw (surfaces
   in their own padded memory, colour-keyed and mirrored blits, flips) presenting through
   `present_sdl.c`. `dsound.c`: a software mixer on an SDL audio stream (volume, pan, frequency,
   looping). DirectInput reports itself unavailable; the game then uses window messages.
   The shared layout (`display.c`) never makes a game mode smaller than 1280 x 768 plus the UI
   strip; on a smaller window the presenter scales the frame down.
7. **Video** - written, first compiled by the Mac workflow: `runtime/port/amstream.c` (the
   multimedia-stream COM objects) on `vdec/ffmpeg.c` (FFmpeg: the AVI demuxer, mpeg4 and mp3;
   the soundtrack on its own SDL audio stream). Builds without FFmpeg use `vdec/none.c`, which
   skips the videos.
8. **x86-64 Windows build of the portable runtime** - menus, gameplay, sound and the settings
   screens work (the in-game test: endless game on Hardinsburg, the map, the minimap, the info
   panel). Videos need an FFmpeg build here too.
9. **Mac release** - written: `.github/workflows/mac.yml` builds SDL3, a minimal FFmpeg and the
   runtime library for arm64 (`build_port.py --make-lib`), link-checks it against an empty
   stand-in for the game code (`tools/link_check.py`), and packs "Traffic Giant Recomp.app"
   (`tools/make_mac_app.py`: the launcher, lifter, runtime sources, the runtime library and a
   Python with tkinter, capstone and pefile). On the player's Mac the launcher lifts their
   trafficgiant.exe and links it with Apple's clang (`build.py` -> `build_port.py --runtime-lib`)
   into ~/Library/Application Support/Traffic Giant Recomp. Arm64 specifics: landing pads use
   `RT_SETJMP` (the C library's `_setjmp`; clang has no `__builtin_setjmp` on ARM), and the
   guest's 4 GB sit at 64 GB, clear of the arm64 dyld shared cache.
10. Windows release switches to the portable runtime (later, once the Mac version is proven).
