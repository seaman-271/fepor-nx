# FEPoR-Switch

A Nintendo Switch port of *Fire Emblem: Path of Radiance* (USA, `GFEE01`), built
from the static recompilation of the PC project
[fepor-recomp](https://github.com/haegemonia76/fepor-recomp).

**Status:** the US disc image is checked (its `main.dol` matches the
fepor-recomp version table), its 9,307 functions are generated and the 37 C++
units compile for the Switch CPU, the PC reference runs headless and its frame
regression passes the four new-game scenes and both chapter 1 save scenes
(with a documented slow-VM save-pad variant), the chapter 1 memory card save is
checked, the Switch bring-up shell and AOT probe passed on a Switch Lite (test
pattern, 59 fps, clean exit), and the portable C++ runtime boots the recompiled
game headless on the PC with and without the card. Its new GX decoder and CPU
software renderer (P3 first slice) pass the four new-game reference scenes by
frame comparison on the PC. The TEV combiner's GLSL 460 generator for deko3d's
shader compiler (`uam`) is validated: every shader variant from the scripted
new-game and chapter 1 save runs, plus synthetic states for unvisited branches,
compiles with 0 warnings. The Switch game build now exists: `fepor-nx-game.nro`
(runtime + the 37 generated units + a deko3d renderer that runs the TEV
combiner in one generic shader) builds and links, and the producer side of its
frame queue passes a PC check (`fepor-queue-test`). It has not run on a Switch
yet; the first console test is the next step.
[docs/PORT_PLAN.md](docs/PORT_PLAN.md) has the architecture, the porting phases
and their exit tests.

You supply your own disc image. This repository contains no game code or data,
and generated game code is never committed.

## How it fits together

```
PC (build time)
  GFEE01 disc ──► fepor-recomp analyse + generate ──► out/generated/unit_NNNN.cpp, dispatch.cpp, functions.h
                                                         │
Switch build                                                 ▼
  Clang (--target=aarch64-none-elf) ── generated units ──┐
  devkitA64 g++ ── switch shell + new C++ runtime ───────┼──► ld (libnx switch.specs) ──► fepor-nx.nro
  libnx, libdeko3d, libstdc++ ───────────────────────────┘

On the Switch (target state)
  core 1: guest threads (recompiled SDK and game code) ──► GX FIFO ──► decoder ──► Frame
  core 0: deko3d renderer (EFB, TEV shaders, copies, present)
```

- **Code generator and analysis** come from fepor-recomp and run on the PC.
  Its C++ output only calls the small `fepor_*` C ABI in
  `switch/include/fepor/ppc.h`.
- **Runtime**: fepor-recomp's runtime is Rust with SDL/wgpu/winit, so the Switch
  port gets a new C++ runtime (guest memory, threads, hardware devices, GX
  decoder) and a deko3d renderer. It follows the design of fepor-recomp's
  modules and the MKDD-NX notes.
- **No JIT on the Switch**: homebrew has no executable-memory mapping by
  default (JIT needs kernel patches), so the C++ ahead-of-time backend is the
  path. Its code needs Clang (`ext_vector_type`, `[[clang::musttail]]`);
  `tools/switch-clang` wraps Clang for `aarch64-none-elf`.

## Repository layout

| path | what |
| --- | --- |
| `docs/PORT_PLAN.md` | inventory, target architecture, phases and exit tests, risks |
| `docs/RUNTIME_MAP.md` | fepor-recomp source files and what each becomes on the Switch |
| `switch/source/main.cpp` | Switch bring-up shell: SD folders, applet check, deko3d device/swapchain and test pattern |
| `switch/source/log.h`, `log.cpp` | buffered logger (SD writes can stall for about 250 ms) |
| `switch/aot/` | Clang AOT probe: a generated-code-style function plus a host-side check |
| `switch/include/fepor/` | `ppc.h`, `dispatch.h` copied from fepor-recomp (GPL-2.0-or-later) |
| `switch/third_party/fepor/` | `fp.cpp`, `guest_shim.cpp` copied from fepor-recomp |
| `switch/runtime/` | portable C++ runtime (`src/`: machine, devices, scheduler, full GX decoder, CPU software renderer, TEV -> GLSL generator) and PC headless harness (`host/`, `CMakeLists.txt`) |
| `tools/switch-clang` | Clang cross-compile wrapper using devkitA64's headers |
| `tools/gen_game.sh` | runs the analysis and C++ generation for a `main.dol` (or disc image) into `out/` |
| `tools/pc-ref.sh` | runs the PC reference headless (software Vulkan) and its frame regression |
| `tools/rt-check.sh` | runs the runtime host new-game script, dumps PPM frames and compares them with the goldens |
| `tools/rt-compare.py` | compares runtime frames with the reference goldens (same PSNR method and scene rectangles as upstream `regress.py`) |
| `tools/tev-check.sh` | dumps every TEV -> GLSL shader variant of the scripted new-game and save runs (plus synthetic branches) and compiles each with `uam` |
| `THIRD_PARTY_NOTICES.md` | attribution and licences |
| `reference/fepor-recomp/` | upstream clone for reading (git-ignored) |

## Current results (GFEE01)

The US disc image is checked (`game.iso`, 1,459,978,240 bytes, SHA-1
`2f80ed4b…355c`, recorded here but not matched to an outside list; its
`main.dol` SHA-1 is `9d00d7d4…8851`). All 4,077 disc files extract, and
`fepor-recomp` reports `verified: Fire Emblem: Path of Radiance (US) (GFEE01)`
from the game ID and `main.dol` hash in its version table. The analysis found
9,307 functions; generation made 37 C++ units with 2 HLE hooks and 0 runtime
traps, and all 38 files compile for AArch64 with Clang 18.1.3.

The PC reference build (`fepor-game` 0.3.5, Cranelift JIT, headless on software
Vulkan) runs the game: all 9,307 functions compile, and the upstream frame
regression passes the warning, title, difficulty and prologue-field scenes
(99.0 / 42.6 / 34.3 / 47.7 dB). The chapter 1 memory card (`MemoryCardA.USA.raw`,
16 MiB, 128 Mbit, one save `GFEE01 FIREEMBLEM8J`) is checked with
`fepor-recomp card-info` (header, directory and BAT checksums ok). With it,
the Chapter 1 banner scene (`chapter-list`) passes the regression (34.4 dB at
speed 1, 38.1 dB at speed 0.25). The victory-terms map scene (`victory-map`) is
captured from a save run; with a documented slow-VM variant of the save pad (one
extra `A` press at frame 8700, `FEPOR_REGRESS_SAVE_EXTRA=A@8700+6`), the save
check passes both scenes: chapter-list 34.4 dB (needs 25) and victory-map
27.8 dB (needs 20). The unmodified save script does not reach the victory-terms
screen on this VM (best 18.3 dB) because its pad presses are timed by wall-clock
retraces and drift at software-render speed (about 37-45 frames/s). All six
goldens are in `out/ref/goldens/` (git-ignored). Full numbers and the
command options are in
[docs/PORT_PLAN.md](docs/PORT_PLAN.md#pc-reference-2026-12-17);
the PC build recipe and `tools/pc-ref.sh` are there too.

The portable C++ runtime (`switch/runtime/`, about 8,000 lines) builds with the 37
generated units into a PC headless executable in about 34 s at `-O0` (the GX
decoder and software renderer build at `-O2`). It boots the game headless with
and without the card, with no unresolved calls. The boot DI reads are the same
33 disc commands in the same order as the PC reference, and a scripted new-game
run prints the same 8 GX "stream out of step" messages as the reference does at
the same point.

The portable runtime also loads the chapter 1 card: a 45 s run with the save
pad from `regress.py` (`FEPOR_PAD`, the `SAVE` string) and
`--card out/cards/MemoryCardA.USA.raw` reports
`retraces=2701 game_frames=2167 switches=3067515 draws=75376 copies=2167
unknown=0`, no crash, and the source card is unchanged (the host copies it to
`out/cards/work.raw`).

The P3 first slice adds the full GX decoder (`src/gx.cpp`: CP/XF/BP registers,
display lists, TLUT loads, CPU vertex transform with lighting and texture
coordinates, render-state snapshots) and a CPU software renderer for the PC
(`src/render.cpp`: 640x528 EFB, clipping, perspective-correct interpolation,
depth, culling, alpha test, blending, scissor, TEV stages, all GX texture
formats with palettes, EFB-to-texture copies and PPM frame dumps).
`tools/rt-check.sh` runs the upstream new-game button sequence for 200 s, dumps
every 10th frame to git-ignored `out/rt-frames/new/` and compares them with the
reference goldens. Because the CPU renderer runs at about 15 frames/s, the check
sets `FEPOR_PAD_CLOCK=frames` (pad times count presented game frames, not
retraces, as the 60 fps reference does) and halves the pad times. Result:
warning 67.6 dB (needs 30) at frame 130, title 43.3 dB (22) at frame 1380,
difficulty 31.1 dB (25) at frame 2210, prologue-field 19.6 dB (18) at frame
2910; exit 0. The save scenes are not yet matched with the runtime renderer (a
90 s card run reached the chapter 1 tactical map, not the banner or
victory-terms screens). Full details are in
[docs/PORT_PLAN.md](docs/PORT_PLAN.md#p3-gx-decoder-software-renderer-and-tev-to-glsl-2026-12-17).

The TEV combiner now has its GLSL 460 generator for deko3d's `uam` compiler
(`switch/runtime/src/tev_glsl.cpp`, a port of `tev.rs`): the same stage
formulas, swap tables, KONST selectors, compare modes and alpha test, with the
registers in a std140 uniform block and passthrough vertex shaders for 0..8
texture coordinate sets. The host option `FEPOR_DUMP_TEV=dir` writes each new
shader variant; `tools/tev-check.sh` runs the scripted new-game sequence (90 s,
counting sink) and the chapter 1 save sequence (230 s, with the card), adds
synthetic states for branches those runs do not reach
(`switch/runtime/host/tev_selftest.cpp`), and compiles each shader with
`uam -s vert|frag`. Fresh result: 25 + 5 shader variants from the new-game run,
47 + 5 from the save run, 29 + 9 synthetic; `120 shaders compile with uam, 0
warnings (102,656 bytes of DKSH)`, exit 0. The deko3d renderer is the next
piece that uses them.

The Switch renderer (`switch/render/`) takes the GX stream from the guest
threads as a queue of draw/copy/clear/present events (`frame_queue.cpp`), decodes
textures into immutable snapshots on the producer side, and replays the events
on the main thread with deko3d (`render_dk.cpp`): EFB RGBA8 + Z24S8 scaled
1x/2x/3x (`kEfbScale`; 1 is the default because 2x did not fit the Switch
screen and slowed the GPU down). The picture is 4:3: the XFB rectangle is
fitted to the screen with its own aspect ratio (letterboxed on a 16:9
display), and the MINUS menu only changes the internal resolution. Draws use
a generic TEV fragment shader
(`shaders/fepor.frag`) with a one-stage fast path (`fepor1.frag` +
`fepor1.vert`: one interpolated colour pair and one UV set, texture bound to
`tex0`) and two small specialised shaders: `fepor_fast.frag` for the common
one-stage UI formulas (texture x vertex colour, vertex colour only, alpha
masked/fade variants) and `fepor_shadow.frag` for the two-stage EFB-copy edge
shadow. A generic vertex shader (`shaders/fepor.vert`) and 32 EFB copy images
on a 640-wide canvas (copy samples wrap in copy space and clamp to the copied
rectangle so the rest of the canvas cannot bleed in; RGB565 copies force
opaque alpha) complete the set; `uam` compiles 10 DKSH shaders at build time
(41,984 bytes) and `tools/embed_shaders.py` embeds
them in the NRO. The renderer also keeps a compiled shader cache on the SD
card: `sdmc:/switch/FEPoR-Switch/shaders/<name>.dksh` holds each embedded
DKSH module behind a 24-byte header (magic, version, size, FNV-1a 64 hash of
the embedded bytes). A cache file that matches the build is loaded from the
SD card; otherwise it is written from the embedded copy, which is always used
as the fallback. The `render: shaders ok (cache ...: N hit, N written, N
failed)` line shows the result; a missing or read-only folder never blocks
boot. GX interrupt polls submit
buffered commands to the worker without waiting for it, so the guest CPU and
GX decode overlap; the state snapshot pool is larger than the event queue, with room for the renderer batch. The `render: timing:` log line shows renderer busy %, guest
time blocked in the event queue and present time; `render: guest timing:` shows
guest time in the GX FIFO decode, vertex decode and draw-event build (texture
snapshots included).

Not done yet: full save/battle scene parity with the runtime renderer, the GX
FIFO desync during battle scenes (`gx: command 0xc0/0xc1 is not valid here`),
UI render glitches, and enough speed for 60 fps at stock clocks (battle scenes
run about 20 fps, FMV about 7.5 fps).

## Build the bring-up shell

Needs devkitPro with devkitA64, libnx, deko3d and the tools package
(`nacptool`, `elf2nro`), plus Clang 18 or newer for `aot` (not needed for the
plain shell). Tested with Clang 18.1.3.

```sh
export DEVKITPRO=/opt/devkitpro
export CLANG_BIN=clang-18          # or any clang >= 15 on PATH; not needed for plain shell

make -C switch                     # fepor-nx.nro: shell only
make -C switch aot                 # fepor-nx-aotprobe.nro: shell + Clang AOT probe
make -C switch test-host           # run the AOT probe on the PC (uses clang++)
```

Both NROs cross-compile and link here with devkitA64 GCC 15.2 and Clang 18.1.3,
and the host probe passes. Both ran on a Switch Lite on 2026-12-17: title
takeover, deko3d swapchain 1280x720 with 3 images, four color quadrants on
screen (top-left red, top-right green, bottom-left blue, bottom-right white),
about 59 fps, and clean exit with `+` (resources freed). The probe NRO wrote
`aot probe: ok (code 0)`, so Clang-built code runs on the console. A Switch
Lite cannot test the dock/undock path.

To run a build, copy `switch/fepor-nx.nro` (or `fepor-nx-aotprobe.nro`) to
`sdmc:/switch/FEPoR-Switch/fepor-nx.nro` and start it from hbmenu with title
takeover (hold R while starting a game). `+` exits. The log is
`sdmc:/switch/FEPoR-Switch/logs/fepor.log` and `boot.txt` holds the build
stamp. If deko3d setup fails, the shell shows an error on screen with a
pointer to the log.

## Run the game on the Switch

`make -C switch game GEN_DIR=../out/generated` builds `switch/fepor-nx-game.nro`
(about 43 MB; it needs the generated units in `out/generated` and `uam` from the
devkitPro tools package, and python3). Copy it and the disc to the SD card:

```
sdmc:/switch/FEPoR-Switch/fepor-nx-game.nro
sdmc:/switch/FEPoR-Switch/game.iso
sdmc:/switch/FEPoR-Switch/saves/MemoryCardA.USA.raw   (optional; a blank card is made when missing)
sdmc:/switch/FEPoR-Switch/shaders/*.dksh              (written at boot; checked and refreshed on later boots)
```

Start it from hbmenu with title takeover (hold R while starting a game). The
run log is `sdmc:/switch/FEPoR-Switch/logs/game.log`; the renderer writes one
line every 2 s (fps, draws, copies, textures with the new/hit counts of the
window, image descriptors, texture resets, copy clobbers, skipped events,
multi-stage draws, the last pad value and the queue depth). Button changes log
`input: hid <mask> -> gc <mask>`, `audio:` lines show the audout state and
sample counts, and the first draws that use two or more texture maps log their
maps, snapshots, image descriptors and first vertex.

Controls: A/B/X/Y = GameCube A/B/X/Y (same as the prompts), Plus = START,
ZL and L = GameCube L, ZR = GameCube R, R = GameCube Z, left stick = main
stick, right stick = C stick, D-pad = D-pad. **MINUS exits.**

Sound goes to libnx `audout` (48 kHz stereo); the 32 kHz GameCube AI/AX stream
is resampled on the renderer thread. Renderer speed: the generic draw path
keeps the last vertex/state uniform blocks and the last bound rasterizer,
colour, blend, colour-write, depth, scissor, attribute and shader state per
frame slot and only binds what changed; the image pool is 128 MB; indirect
calls use a 4096-entry lookup cache in front of the dispatch-table binary
search. Known
limits: the generic TEV shaders
(up to 16 stages in a loop; the small shaders cover only the listed UI
formulas), 32 EFB copy image slots (a copy clobber is counted in the log),
textures reload when the 128 MB image pool fills, no
movie deinterlacing, no wide mode/FSR/filters, and the EFB peek the lens/sun
test uses is not available (the runtime falls back to far Z / 0).

## Generate the C++ units

Needs the `fepor-recomp` source in `reference/fepor-recomp` (git clone) and a
Rust toolchain. `tools/gen_game.sh` builds the `fepor-recomp` command-line tool
when it is missing, checks the `main.dol` hash, runs the analysis and emits the
C++ into `out/`:

```sh
tools/gen_game.sh /path/to/main.dol              # also takes a disc image or extracted folder
make -C switch gen-check                         # compile every unit for AArch64 (no link yet)
```

Output: `out/analysis.txt`, `out/generated/{functions.h, unit_NNNN.cpp,
dispatch.cpp}`, and the logs `out/analyze.log` and `out/generate.log`. The
script accepts a bare `main.dol`: it wraps it in a minimal extracted-disc
folder (`out/dol_input/`) with the `GFEE01` ID, because `fepor-recomp` reads the
game ID from `sys/boot.bin`.

## Run the portable runtime headless (P2/P3)

Needs Clang 18 (or newer), CMake 3.25+, Ninja and the generated units in
`out/generated`:

```sh
cmake -S switch/runtime -B build-rt -G Ninja -DCMAKE_CXX_COMPILER=clang++-18
cmake --build build-rt
./build-rt/fepor-rt-host --iso out/game.iso --seconds 20
./build-rt/fepor-queue-test --iso out/game.iso --seconds 25   # Switch renderer producer check
```

Options: `--iso PATH` (default `out/game.iso`), `--card PATH` (memory card
`.raw` for slot A; it is copied to `out/cards/work.raw` and the source file is
not changed), `--seconds N`, `--frames N`. Environment: `FEPOR_PAD`
(pad script, by retrace count; `FEPOR_PAD_CLOCK=frames` counts presented game
frames instead), `FEPOR_TRACE=hw,calls,irq,vi,di,switch,gxstats`,
`FEPOR_WATCHDOG=N`. The GX software renderer is on by default;
`FEPOR_RENDER=off` uses the counting sink only. `FEPOR_DUMP_FRAMES=dir` and
`FEPOR_DUMP_EVERY=n` dump presented frames as `frame_%05u.ppm` (608x448).
`FEPOR_DUMP_TEV=dir` writes every new TEV shader variant as `frag_<key>.glsl`
and `vert_<n_uv>.glsl` (used by `tools/tev-check.sh`).

The frame check needs the reference goldens in `out/ref/goldens/` and numpy with
Pillow (in `/tmp/pytools` on this VM):

```sh
PYTHONPATH=/tmp/pytools tools/rt-check.sh      # 200 s run + compare; frames in out/rt-frames/new/
PYTHONPATH=/tmp/pytools tools/rt-compare.py --frames out/rt-frames/new \
    --scenes warning,title,difficulty,prologue-field
```

The last line of the host reports retraces, game frames, thread switches and GX
counts.

The TEV -> GLSL check needs `uam` 1.1.0 (devkitPro tools) and the generated
units; it builds the shaders with the selftest target too:

```sh
UAM=/path/to/uam tools/tev-check.sh   # 90 s + 230 s host runs; shaders in out/rt-tev/
```

It dumps every TEV shader variant of the new-game and chapter 1 save scripts
(`FEPOR_DUMP_TEV`), adds synthetic combiner states from `fepor-tev-selftest`
and fails on any `uam` warning or error.

## What is needed next

Please test `fepor-nx-game.nro` on the Switch Lite (see "Run the game on the
Switch") and send the screen result and `logs/game.log`. The chapter 1 card is
received and checked, and the bring-up tests are complete.

## Licence

GPL-2.0-or-later. See [LICENSE](LICENSE) and
[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
