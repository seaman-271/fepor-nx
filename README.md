# FEPoR-Switch

A native Nintendo Switch port of *Fire Emblem: Path of Radiance* (USA, `GFEE01`). The game's
code is translated to C++ on your PC by [fepor-recomp](https://github.com/haegemonia76/fepor-recomp),
then built with a new C++ runtime and a deko3d renderer. It is not an emulator and needs no JIT.

**You need your own USA disc image.** This repository contains no game code, no game data and no
ready-to-run `.nro`: a built `.nro` contains code translated from your disc, so please do not share it.
This is an unofficial fan project, not affiliated with or endorsed by Nintendo or Intelligent Systems.

## Features

- Native 720p in handheld mode and 1080p in the dock
- 60 FPS target at stock clock speeds; the game's drop to 30 FPS after a late frame is removed
- True 16:9 with a rearranged, unstretched interface ([details](#made-for-widescreen))
- Sharper picture than the original at the same art style ([details](#graphics))
- Saves as Dolphin-style `.gci` files
- Settings menu, soft reset, optional "skip intro logos", and texture dumping and replacement
- Frame rate and resolution for Status Monitor Overlay when SaltyNX is installed

## Made for widescreen

The original game is 4:3. This port does not stretch that picture; it shows more of the world and
moves the interface to fit:

- **Wider view:** maps and battles show more to the left and right, at the correct proportions.
- **Nothing is stretched:** text, portraits, icons and windows keep their original shape.
- **Interface at the screen edges:** the health bars and names in battle, and the menus, item lists,
  unit panels, combat forecast and place names on the map, sit at the sides of the 16:9 screen
  instead of floating where the 4:3 picture ended.
- **Conversations on the map** use the full width, with each text box on its speaker's side.
- **Full-width fades and backgrounds:** screen darkening covers the whole screen, and portraits are
  cut off at their frames as intended.
- **Movies your way:** original 4:3, stretched to 16:9, or zoomed to fill the screen.

## Graphics

**Better than the original**

- Drawn at 1280x720 in handheld mode and 1920x1080 in the dock, one pixel for each screen pixel,
  where the GameCube drew at most 640x528. 1080p in handheld mode is optional.
- Cleaner text, portraits and icons: they are scaled by area, so letters keep an even thickness and
  edges do not shimmer. Nearest and bilinear scaling can be chosen in the settings.
- Movies are deinterlaced, which removes the comb lines around moving things (can be turned off).
- Smoother motion: the game no longer drops to 30 FPS after a single late frame.
- Small flaws in the original art's joins are closed, such as a line through the level-up window.
- Your own replacement textures can be loaded.

**True to the original**

- Fog, light falloff, weapon highlights, shadows and texture detail levels follow the GameCube
  hardware, so scenes keep their intended colours and mood.
- No blur filter, no resolution drops to gain speed, and no repeated frames counted as FPS.

## Status

The author has played from the prologue into Chapter 2 on real hardware. Most scenes there run at
60 FPS; short drops still happen, mainly while scenes load. Later chapters are untested. Please
report problems with `logs/game.log` attached.

## Setup

You need a Switch that runs homebrew, your own **USA** disc image as a plain `.iso`, an internet
connection and about 10 GB of free disk space. The build tools are downloaded for you the first time.

**1. Get this project:** click **Code > Download ZIP** on this page and unpack it.

**2. Build it:**

- **Windows 10/11:** drag your `.iso` onto `build.bat`.
- **Linux:** install `podman` (or Docker), open a terminal in the folder and run
  `./build.sh /path/to/game.iso`

The first build downloads about 1.3 GB and then compiles for a few minutes.
`build.bat` is new and has not been tested on a real Windows PC yet: if it fails, please open an issue with the
text from its window.

**3. Copy it:** when it is done, copy the `switch` folder from `sd-card` to the top of your SD card.

**4. Play:** hold R while opening any game to get the homebrew menu, then start the port.

<details>
<summary>Something went wrong?</summary>

- **"WSL is missing or too old" (Windows):** follow the three steps on screen once, then drag the
  `.iso` again. If it still fails, turn on virtualization in your PC's BIOS/UEFI settings.
- **"Not a plain image of the USA disc":** other regions do not work. Convert `.rvz`, `.ciso` or
  `.gcz` files to `.iso` in Dolphin (right-click the game > Convert File).
- **The build stops while compiling:** close other programs; it needs about 4 GB of free memory.
- **To free the space afterwards:** Windows: `wsl --unregister FEPoR`. Linux:
  `podman rmi fepor-switch-builder devkitpro/devkita64:20260219` (or `docker rmi ...`).
- **To bring a save:** put its `.gci` file (as exported by Dolphin) in `switch/fepor-nx/saves/`.

</details>

## Controls

| Switch | Game |
| --- | --- |
| A, B, X, Y | A, B, X, Y |
| Left / right stick, D-pad | Control stick / C-stick, D-pad |
| ZL / ZR | L / R |
| R | Z |
| Plus | Start |
| Hold Minus for half a second | Settings menu |
| L + R + Plus | Soft reset (unsaved progress is lost) |

## Building without the script

For developers. You need devkitPro (devkitA64, libnx, deko3d, `uam`, and the `switch-ffmpeg`,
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

### Optional: profile-guided build

The builds measured on the console used a Clang profile. The default build has none and may be
slower. To make a profile (also needs CMake and `llvm-profdata`), then rebuild:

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
| `tools/` | disc preparation, code generation, shader and profile tools |

## Licence

GPL-2.0-or-later, see [LICENSE](LICENSE). Other work used here is listed in
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
