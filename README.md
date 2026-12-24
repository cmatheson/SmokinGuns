Smokin' Guns Unofficial Builds
======

In 2013 I used to play this game at work every day and loved it.  It's getting
hard to run on modern Windows and Linux.  This is an attempt to make unofficial
builds as well as some minor improvements.

This is an **unofficial** project.  It is not made or endorsed by the
Smokin' Guns team, who hold the Smokin' Guns name.  The official game is at
<https://www.smokin-guns.org>.

Download
----

**[Latest release](https://github.com/jewel/SmokinGuns/releases/latest)**

Each build is a single file with the whole game inside.  There is nothing else
to download or install:

* Linux (x86_64): [smokinguns-linux-x86_64](https://github.com/jewel/SmokinGuns/releases/latest/download/smokinguns-linux-x86_64).
  Mark it executable and run it.
* Windows (x86_64):
  [smokinguns-windows-x86_64.exe](https://github.com/jewel/SmokinGuns/releases/latest/download/smokinguns-windows-x86_64.exe)
* macOS (Apple Silicon and Intel):
  [smokinguns-macos.zip](https://github.com/jewel/SmokinGuns/releases/latest/download/smokinguns-macos.zip).  The app
  isn't notarized, so macOS blocks it the first time: try to open it, then go
  to System Settings > Privacy & Security and click Open Anyway.  (Before
  macOS 15, right-click it and pick Open instead.)

Version: 0.1.3.2

Changes from the official Smokin' Guns 1.1 (2012)
----

**Engine**

* Rebased onto the current ioquake3, with SDL 2, CMake, 64-bit builds and
  years of engine bug fixes.
* One self-contained file per platform: the game data and game modules are
  packed into the executable.  The Linux build runs on older distributions
  too.
* Settings are kept in the standard per-user folders (XDG on Linux).

**Graphics and display**

* Desktop fullscreen and resizable windows that handle HiDPI screens.
* The graphics settings are now just a Windowed/Fullscreen switch.
* Widescreen support: Hor+ field of view, and the menus and HUD keep their
  proportions on 16:10, 16:9 and ultrawide screens.
* Gamma and brightness work without changing the desktop's gamma.
* Console text is sized to the screen.

**Controls and gameplay**

* New default key binds and raw mouse input.
* Weapons switch right away from the mouse wheel and number keys, and the
  weapon list is shown briefly when you do.
* Zoom sensitivity matches the zoom.
* Steadier movement: fixed 125 Hz physics and a 250 fps cap.
* Riding out wifi stalls of up to 2 seconds without freezing the player.
* 44.1 kHz sound.

**Multiplayer**

* Push-to-talk voice chat to everyone (T) or your team (V).
* LAN servers show up in the server browser.
* 64 players by default.
* A join window when a map starts, with your name, face, the team rosters
  and team buttons.  Players who pick a team during buy time play that round.
* The host can change the settings, bots, map and gametype of a running game
  from Game Setup in the in-game menu.
* When the host leaves, everyone is disconnected instead of being left
  waiting.

**Bots**

* Bots can play Bank Robbery: robbers blow open safes, carry the gold out and
  escape; defenders guard.  A learned policy drives the defender bots.
* Rebuilt bot maps for the Bank Robbery maps.  Maps where robber bots still
  don't work are marked "(bots broken)" in Create Server.
* Many fixes for bots getting stuck, looping, or opening doors and trapdoors
  at the wrong time.

Building
----

The release builds need the game data from the official Smokin' Guns 1.1.
`scripts/fetch-data.sh` downloads it into `SmokinGuns.orig`, from the unmodified
copy kept in this repository's
[gamedata-1.1 release](https://github.com/jewel/SmokinGuns/releases/tag/v1.1)
or, failing that, from <https://www.smokin-guns.org/downloads>.

* Linux: `scripts/release-chroot.sh` builds in a Debian bullseye chroot.
* Windows: `scripts/build-windows.sh` cross-builds with MinGW-w64.
* macOS: `scripts/build-release.sh` on a Mac with Xcode's command line tools,
  CMake and Ninja (`brew install cmake ninja`).  The app runs on both Apple
  Silicon and Intel.

The results land in `dist/`.

Making a release
----

1. Bump `PROJECT_VERSION` in `cmake/identity.cmake`.
2. Tag the commit with the version, e.g. `v0.1.3.0`, and push the tag.
3. GitHub Actions builds Linux, Windows and macOS and attaches them to a draft
   release.  When GitHub has no macOS runner free, that build is retried by
   itself; the zip from a Mac can also be attached by hand with
   `gh release upload v0.1.3.0 dist/smokinguns-macos.zip`.
4. Try the builds, then publish the draft with "Set as the latest release"
   ticked: the download links above go to whichever release that is.

License
----

The engine and game code are GPL v2 (see `COPYING.txt`).  The game data comes
from the official Smokin' Guns 1.1 release and is under the Smokin' Guns
license.  This is built on [ioquake3](https://github.com/ioquake/ioq3); its
original README is in `README.ioquake3.md`.
