# FEPoR-Switch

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
| ![Mist cheering Ike on before he fights Boyd](docs/battle.jpg) | ![The chapter 1 map](docs/map.jpg) |

Screenshots are from a Switch, taken on earlier builds.

## What works

I've played from the prologue into chapter 2 on a real Switch. It runs at 60 FPS most of the time
at stock clocks, with some drops, mostly while things load. I haven't tested anything past that.

- 720p handheld, 1080p docked
- 16:9
- Saves as `.gci` files, the same kind Dolphin uses
- Soft reset, skipping the intro logos, texture dumping and replacement
- Shows FPS and resolution in Status Monitor Overlay if you have SaltyNX

If something breaks, open an issue and attach `switch/fepor-nx/logs/game.log`.

## Widescreen

The picture isn't stretched. You see more of the map and the battlefield on both sides, and the 2D
parts keep their shape.

- In battle, the health bars and names sit near the sides of the screen.
- On the map, so do the menus, item lists, unit info, combat forecast and place names.
- When units talk on the map, the text boxes move out to the sides.
- Movies are 4:3 by default. You can stretch or zoom them in the settings.

## Graphics

Different from the GameCube:

- Rendered at 720p or 1080p instead of 480p. You can also turn on 1080p in handheld mode.
- Text, portraits and icons are scaled with an area filter, which keeps letters even. Nearest and
  bilinear are in the settings.
- Movies are deinterlaced. You can turn that off.
- The original drops to 30 FPS as soon as one frame is late. This one doesn't.
- The thin line in the level-up window is gone.

Fog, lighting and shadows are meant to look like the original. If they don't, that's a bug.

## Setup

You need a Switch that can run homebrew, a USA disc image as a plain `.iso`, and about 10 GB of free
space on your PC. The first build downloads about 1.3 GB of tools and takes a few minutes.

1. Click **Code > Download ZIP** on this page and unpack it. You need the whole folder, not just the
   build script.
2. Build it.
   - Windows 10/11: drag your `.iso` onto `build.bat`. I haven't been able to try this on a real
     Windows PC yet, so let me know if it fails.
   - Linux: install `podman` or Docker, then run `./build.sh /path/to/game.iso`
3. Copy the `switch` folder from `sd-card` to the root of your SD card.
4. Hold R while opening a game to get the homebrew menu, then start the port.

### If it doesn't work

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
| R | Z |
| Plus | Start |
| Hold Minus | Settings |
| L + R + Plus | Soft reset (you lose unsaved progress) |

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

### Optional: profile-guided build

My own builds use a Clang profile. The default build doesn't, so it may run a bit slower. To make a
profile (needs CMake and `llvm-profdata`) and rebuild:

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
