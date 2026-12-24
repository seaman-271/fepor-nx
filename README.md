# FEPoR-NX

A Switch port of Fire Emblem: Path of Radiance (USA version, `GFEE01`).

[fepor-recomp](https://github.com/haegemonia76/fepor-recomp) turns the game's code into C++ on your
PC. This repo has the Switch side: the runtime, a deko3d renderer and the scripts to build it. It
isn't an emulator.

You need your own USA disc image. There's no game code or data here and no `.nro` to download,
because a built `.nro` has the game's code in it. Please don't share yours.

This is a fan project and has nothing to do with Nintendo or Intelligent Systems.

| | |
| --- | --- |
| ![Oscar and Titania talking on the map](docs/map-talk.jpg) | ![Moving a unit on the map](docs/map-move.jpg) |
| ![Oscar fighting a bandit in chapter 2](docs/combat.jpg) | ![Titania talking to Rhys](docs/story-talk.jpg) |
| ![Mist cheering Ike on before he fights Boyd](docs/battle.jpg) | ![The chapter 1 map](docs/map.jpg) |
| ![Ike fighting a bandit, with the forecast between the HP bars](docs/forecast.jpg) | ![The same fight on the map, with battle animations off](docs/map-fight.jpg) |

## What works

It runs mostly at 60 FPS on stock clocks. It can dip while a map or battle loads. I've played the first
chapters and parts of later ones (up to around chapter 12) on a real Switch, but not the whole game, so
later chapters may still have bugs I haven't seen.

- Hit, damage and crit stay on screen during a fight, with a red x2 for a unit that attacks twice. This
  works with battle animations on or off, and can be turned off.
- L shows the range of every enemy on the map, in the same style as the game's own enemy range. It stays
  on during the enemy's turn. Enemies you mark with A show in a darker red.
- Six save states with preview pictures, separate from the normal saves
- Saves are `.gci` files, so you can move them to and from Dolphin. There are six memory cards to switch
  between.
- Buttons can be remapped, and the C-stick inverted
- L + R + Plus resets to the title without closing the game
- The logos at startup can be skipped
- Textures can be dumped and replaced
- FPS and resolution show up in Status Monitor Overlay if you have SaltyNX
- Ike no longer ends up with an inventory full of Iron Swords, a bug in the USA version

If something breaks, open an issue and attach `switch/fepor-nx/logs/game.log`.

## Widescreen

Maps and battles are 16:9 and show more on the left and right. The HUD isn't stretched. These parts
move out toward the sides of the screen instead:

- HP bars and name plates in battle, and in fights on the map
- the command menu, item and trade lists, unit window, combat forecast and place names on the map
- the portrait text boxes when units talk on the map
- the base and battle preparation menus

Conversations in front of a painted background are still 4:3. The sides can show stone borders made from
the game's own artwork, or stay black.

If you'd rather play in 4:3, set Picture to 4:3 in the Display tab. That turns off all of the above. It
changes when you restart the game or press L + R + Plus.

## Graphics

- 720p in handheld and 1080p in the dock. There's a setting for 1080p in handheld too, which is
  heavier on the GPU.
- FMVs can be played in the original 4:3, stretched to 16:9, or zoomed in to fill the screen (this
  cuts off the top and bottom). Deinterlacing can be turned on or off.
- Text has its own scaling filter, and so do portraits and icons: area (smooth, the default), nearest
  (sharp pixels) or bilinear (softer).
- Anisotropic filtering keeps the ground sharp at a distance: off, 2x, 4x (the default), 8x or 16x.
- SMAA smooths jagged edges on maps and in battles. It's off by default because it takes GPU time.
- CRT filter: scanlines and soft dark edges. Off by default.
- The original drops to 30 FPS for the big spells. The port blends frames in between to show them at 60.

All of this is in the settings menu. Hold Minus to open it, or change it to a single press in the
System tab.

## Setup

You need a Switch that can run homebrew and a USA disc image as a plain `.iso`. There are two ways to
build the port. Both give you the same port.

### In your browser

Open the [web installer](https://seaman-271.github.io/fepor-nx/) on a computer, choose your `.iso` and
press Build. It can write to your SD card directly (Chrome or Edge) or give you a `.zip`. There's
nothing to install, and your disc image isn't uploaded: the compiler runs inside the page.
[web/README.md](web/README.md) says how.

### On your PC

You need about 10 GB of free space. The first build downloads about 1.3 GB of tools and takes a few
minutes.

1. Click **Code > Download ZIP** on this page and unpack it. You need the whole folder, not just the
   build script.
2. Build it.
   - Windows 10/11: drag your `.iso` onto `build.bat`. I haven't been able to try this on a real
     Windows PC yet, so let me know if it fails.
   - Linux: install `podman` or Docker, then run `./build.sh /path/to/game.iso`
3. Copy the `switch` folder from `sd-card` to the root of your SD card.

Either way, hold R while opening a game to get the homebrew menu, then start the port.

To update, build again and replace `switch/fepor-nx/fepor-nx.nro`. Your saves and settings stay.

### If it doesn't work

- **The web installer stops or crashes:** it probably ran out of memory. Close other tabs and choose
  fewer parallel jobs.
- **WSL is missing or too old (Windows):** follow the steps it prints, then drag the `.iso` again. If
  it still fails, turn on virtualization in your BIOS.
- **"Not a plain image of the USA disc":** other regions don't work. `.rvz`, `.ciso` and `.gcz` have to
  be converted to `.iso` first. In Dolphin, right-click the game and pick Convert File.
- **It stops while compiling:** you probably ran out of memory. It needs about 4 GB free.
- **Using an existing save:** put the `.gci` in `switch/fepor-nx/saves/`.
- **Removing the build tools:** on Windows, `wsl --unregister FEPoR`. On Linux,
  `podman rmi fepor-switch-builder devkitpro/devkita64:20260219` (or `docker rmi`).

## Controls

| Switch | GameCube |
| --- | --- |
| A, B, X, Y | A, B, X, Y |
| Sticks, D-pad | Same |
| ZL / ZR | L / R |
| L | Show all enemy ranges |
| R | Z |
| Plus | Start |
| Hold Minus | Settings (or press, see above) |
| L + R + Plus | Soft reset (you lose unsaved progress) |

You can change the buttons in the Controls tab of the settings.

## Building without the script

You need devkitPro (devkitA64, libnx, deko3d, `uam`, and the `switch-ffmpeg`,
`switch-dav1d` and `switch-zlib` packages), a recent Clang with the LLVM gold plugin
(`LLVMgold.so`) of the same version, Rust (`cargo`), Python 3 and GNU make.
[tools/Containerfile](tools/Containerfile) lists the exact versions the script uses.

```bash
git clone https://github.com/haegemonia76/fepor-recomp reference/fepor-recomp
git -C reference/fepor-recomp checkout a95fa20f4b5bc9f940b438731de314ff0563d3cd
tools/prepare_game.sh /path/to/game.iso
make -C switch -j8
```

The result is `switch/fepor-nx.nro`. The generator's "not a verified version" warning is expected:
it sees `main.dol` after the 16:9 code was applied.

Useful `make` settings: `LLVMGOLD=/path/to/LLVMgold.so`, `CLANG_BIN=clang-20`, `ICON=my-icon.jpg`
(256x256 JPEG), `LTO=0`.

### Optional: your own speed profile

`switch/fepor.profdata` is a Clang profile. It says how often each function and branch runs, and every
build uses it (`PGO=0` turns it off). It has no game code in it. It needs Clang 18 or newer. To record
your own (needs CMake and `llvm-profdata`) and rebuild:

```bash
PGO_ISO=/path/to/game.iso tools/pgo_train.sh
make -C switch -j8
```

The included input script plays the start of a new game. To train battles too, set `PGO_PAD` to your
own script and `PGO_CARD` to a folder with a copy of your save.

## Layout

| Path | Contents |
| --- | --- |
| `build.bat`, `build.sh` | the one-step build for Windows and Linux |
| `switch/source/` | start-up, crash report, main loop |
| `switch/runtime/` | GameCube hardware, threads, sound, saves, graphics commands; PC test programs in `host/` |
| `switch/render/` | deko3d renderer, shaders, settings menu, input, audio output |
| `switch/port_edits.txt` | the port's own changes to the generated C++ (applied by `tools/port_edits.py`) |
| `switch/fepor.profdata` | the speed profile for the compiler |
| `tools/` | disc preparation, code generation, shader and profile tools |
| `web/` | the web installer: the same build in a browser |

## Licence

GPL-2.0-or-later, see [LICENSE](LICENSE). Other work used here is listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
