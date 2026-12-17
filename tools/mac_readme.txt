TRAFFIC GIANT RECOMP FOR MAC (Apple Silicon)
=============================================

This is a native Apple Silicon version of Traffic Giant, made from your own copy of the
game. Nothing of the game is in this download: the launcher turns your trafficgiant.exe
into a Mac program on your Mac, once (a few minutes), and then starts it.

This Mac version is new and has only been tested by building it, not by playing it on a
Mac yet. Please report what works and what does not (see the end of this file).


WHAT YOU NEED
-------------
* A Mac with Apple Silicon (M1 or newer), macOS 11 Big Sur or newer.
* Apple's free Command Line Tools (the compiler). If they are missing, the launcher asks
  macOS to install them when you press Build. You can also install them yourself: open
  Terminal and run
      xcode-select --install
* The game's files: the Steam release of Traffic Giant (the Windows version; it is the
  only one the recomp supports). Steam on a Mac does not install Windows-only games, so:
    - copy the whole "Traffic Giant" folder from a Windows PC's Steam library
      (Steam\steamapps\common\Traffic Giant) to your Mac, for example into your
      Applications or Documents folder, or
    - if you use CrossOver or Whisky with Steam in it, the launcher finds the game there.
  The launcher only reads this folder; the game keeps its saves and options in it.


FIRST START
-----------
1. Unzip the download and move "Traffic Giant Recomp.app" into Applications.
2. The app is not from the App Store and not notarized by Apple, so macOS stops it the
   first time. Either
     - right-click (or Control-click) the app, choose Open, then Open again, or
     - try to open it, then go to System Settings > Privacy & Security and press
       "Open Anyway" next to the message about Traffic Giant Recomp.
   If macOS says the app "is damaged", run this in Terminal once, then open it again:
       xattr -dr com.apple.quarantine "/Applications/Traffic Giant Recomp.app"
3. In the launcher, pick the game folder (the one with trafficgiant.exe in it) if it was
   not found, and press Build & Play.

The build and the launcher's settings go to
    ~/Library/Application Support/Traffic Giant Recomp
Delete that folder to remove everything the launcher made.


REPORTING BUGS
--------------
Open an issue on the project's GitHub page and say it is the Mac version. Please attach
    ~/Library/Application Support/Traffic Giant Recomp/game/recomp.log
and, if the build failed, the text the launcher showed. In Finder, press Cmd+Shift+G and
paste the path to get there.
