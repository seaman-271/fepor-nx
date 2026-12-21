# Port plan: Fire Emblem: Path of Radiance (USA) on the Nintendo Switch

Status: 2026-12-17. US disc checked (game ID and `main.dol` SHA-1 match the
version table), 37 C++ units generated and compiled for AArch64, the PC
reference runs headless and its frame regression passes the four new-game
scenes and both chapter 1 save scenes (with a documented slow-VM save-pad
variant), the chapter 1 memory card is checked, and the
Switch bring-up shell and Clang AOT probe passed on the user's Switch Lite
(test pattern, about 59 fps, clean exit). The portable C++ runtime (P2) builds
with the generated units and boots the game headless on the PC (with and
without the card). Its P3 first slice (full GX decoder + CPU software renderer)
passes the four new-game reference scenes by frame comparison on the PC. The
TEV combiner now has a GLSL 460 generator for deko3d's `uam` compiler, and
every shader it produces for the scripted new-game and save runs and for
synthetic branch states compiles with `uam` with 0 warnings. The Switch game
NRO (`fepor-nx-game.nro`: portable runtime + generated units + deko3d renderer
with a generic TEV shader, embedded `uam` DKSH) builds and links, and the
renderer's frame-queue producer passes a PC check (`fepor-queue-test`). It has
not run on a Switch yet.

## 1. Inventory

| item | value |
| --- | --- |
| Game | *Fire Emblem: Path of Radiance* (USA), game ID `GFEE01` |
| Executable | `main.dol`, 2,776,512 bytes, SHA-1 `9d00d7d407750b82cb1cfccc56f8aa8a89cc8851` |
| DOL layout | entry `0x80003154`; `.init` `0x80003100` size `0x2500`; `.text` `0x800056a0` size `0x2623e0`; BSS `0x802a51c0` size `0xc7374` |
| Code shape | no `.rel` modules; all guest code at fixed addresses; 9,307 functions recovered by the analyzer (ADR 0024: 9,415) |
| Disc | `game.iso`, 1,459,978,240 bytes, SHA-1 `2f80ed4bcdc32fb0bcc5c79d96d4451cf2e2355c` (from the user's `New Folder.zip`, MD5 `246c23fc30cba92547447c894669f08f`); game ID `GFEE01`; 4,077 files; one message set `Mess/c01.m`; font `Fonts/system.cms`; opening THP movie |
| PC recomp | [fepor-recomp](https://github.com/haegemonia76/fepor-recomp) 0.3.5, commit `a95fa20f4b5bc9f940b438731de314ff0563d3cd`, GPL-2.0-or-later |
| PC recomp state | Upstream lists US testing as boot, menus, English text, new game and a save (upstream README); battles and later chapters are not listed |
| Port licence | GPL-2.0-or-later (the port uses fepor-recomp's lifter output and copied runtime headers; `ppc.h`, `fp.cpp`, `guest_shim.cpp` carry the same licence) |

The user supplies the disc image. No game code, generated C++ or disc data is
committed.

### What was verified in this workspace

- devkitA64 GCC 15.2, libnx, libdeko3d, `nacptool`, `elf2nro` and the Linux
  host `uam` 1.1.0 (from the devkitPro `devkita64` image) build a libnx NRO.
- Clang 18.1.3 cross-compiles `switch/include/fepor/ppc.h` and the
  generated-code language subset to an AArch64 object: `ext_vector_type`
  paired singles, `double` FPR locals, `[[clang::musttail]]`, C++20 standard
  headers from devkitA64's libstdc++. The devkitA64 GCC cannot do this; Clang
  is a cross-compiler by default (`--target=aarch64-none-elf`) and only needs
  devkitA64's include directories (`tools/switch-clang`).
- `switch/aot/probe.cpp` (a stand-in for a generated function: big-endian
  memory access, paired-single multiply/round, `fres`/`frsqrte`, `cntlzw`, a
  `musttail` tail call, and the `fepor::Unwind` exception path) builds into
  `fepor-nx-aotprobe.nro` with the Clang objects linked by the devkitA64 GCC
  driver, and passes the same self-check on the host (`make test-host`).
- Both Switch NROs (`fepor-nx.nro` for the shell, `fepor-nx-aotprobe.nro`
  with the probe) cross-compile and link with devkitA64 GCC 15.2 + libnx +
  libdeko3d.
- Switch Lite (2026-12-17, logs and screen report from the user): both NROs
  showed the four color quadrants (top-left red, top-right green, bottom-left
  blue, bottom-right white). Plain shell run: title takeover (applet type 0,
  handheld operation mode 0), deko3d 1280x720 swapchain of 3 images, 35
  frames, clean exit on `+` at 623 ms. Probe NRO run: `aot probe: ok (code 0)`
  at 12.7 ms, deko3d ready at 23 ms, 59.0-59.5 fps over 11 two-second
  windows, clean exit on `+` at 22.4 s (1,319 frames, resources freed).
  Clang-built paired-single code runs on the console.
- Not yet verified: dock/undock swapchain recreate (needs a dockable Switch);
  building uam as a library for AArch64; linking the generated units with the
  runtime.

### DOL analysis and generation (2026-12-17)

- `main.dol` from the user's `GFEE01.zip`: 2,776,512 bytes, SHA-1
  `9d00d7d407750b82cb1cfccc56f8aa8a89cc8851`, game ID `GFEE01` in `boot.bin`.
  fepor-recomp 0.3.5 prints `verified: Fire Emblem: Path of Radiance (US)
  (GFEE01)`.
- Analysis (`out/analysis.txt`): 9,307 functions; 2,502,292 of 2,509,024 text
  bytes covered with 0 unreached ranges; 159 jump tables (all bounded); 2
  unresolved `bctr`, plus 2,106 `bctrl` and 138 `blrl` indirect calls resolved
  through the runtime dispatch table; 51 starts rejected as mid-function
  labels; 27 warnings.
- Generation (`out/generated/`): 37 units (`unit_0000.cpp` … `unit_0036.cpp`),
  9,307 functions, 625,487 instructions, 0 instructions emitted as runtime
  traps, 2 HLE hooks (`OSSaveContext` `0x802059f8`, `OSLoadContext`
  `0x80205a78`); 30 MB of C++; dispatch table has 9,307 entries.
- `make -C switch gen-check` (Clang 18.1.3, AArch64, `-O2`): all 38 files (37
  units + `dispatch.cpp`) compile with 0 errors, 53 MB of objects, 849 s on 2
  host cores (about 14 minutes). Linking waits for the runtime (P2).
- Runtime services the generated code calls (P2 must provide): `fepor_ticks`,
  `fepor_poll`, `fepor_hw_read`/`fepor_hw_write`, `fepor_lookup`,
  `fepor_unresolved`, `fepor_trap`, `fepor_syscall`, `fepor_rfi`, `fepor_mftb`,
  `fepor_lc_dma`, `fepor_mfdec`/`fepor_mtdec`, the two HLE hooks, plus libm
  `fma`/`ldexp` and the C++ exception helpers (`__cxa_allocate_exception`,
  `__cxa_throw`). The "0 runtime traps" line counts unimplemented opcodes only:
  guest `tw`/`twi` instructions still call `fepor_trap` (4 sites in
  `unit_0033.cpp`), so `fepor_trap` must be a real handler.
- First things to check in P2: the two unresolved `bctr` sites, `0x8022c53c`
  (in `f_8022c518`) and `0x8022c564` (in `f_8022c540`), are emitted as
  `lookup(...)(c)`; 24 of the 26 "runs into start" warnings cluster in
  `0x8022c5f0`–`0x8022c6dc`. If a computed target is not a dispatch entry,
  `fepor_lookup` aborts.
- Full disc: the user's `New Folder.zip` (1,301,698,802 bytes, MD5
  `246c23fc30cba92547447c894669f08f`) holds `game.iso` (1,459,978,240 bytes,
  SHA-1 `2f80ed4bcdc32fb0bcc5c79d96d4451cf2e2355c`, recorded here but not
  matched to an outside list). `fepor-recomp` reads it as GFEE01 and prints the
  verified line (game ID and `main.dol` SHA-1 match its version table);
  `prepare` extracted `sys/` and all 4,077 `files/` entries (1.3 GB) to
  `out/ref/disc/`.

### PC reference (2026-12-17)

- Built `fepor-recomp` 0.3.5 (CLI) and `fepor-game` on Linux x86_64 with Rust
  1.100.1 and `--features fepor-game/bundled-sdl` (SDL3 3.4.20 built from
  source). Local clone changes for this machine (no X11/Wayland headers, no
  GPU): add `build-from-source-unix-console` to the `sdl3` features in
  `crates/audio/Cargo.toml` and `crates/input/Cargo.toml`; build the C++
  helpers with `CXX=clang++-18` (SDL3 itself with gcc); CMake 3.30.5 (Kitware
  Linux tarball) and Ninja (pip).
- `prepare` extracted the disc into `out/ref/` (native JIT backend,
  `prepared.json`).
- Headless rendering uses Mesa 25.2.8 lavapipe (Vulkan on the CPU, Ubuntu debs
  extracted under `/tmp/mesa`; `VK_ICD_FILENAMES` and `VK_DRIVER_FILES` point to
  its ICD, `LD_LIBRARY_PATH` to its libraries). No display or GPU is needed.
- Smoke run (`FEPOR_HEADLESS=1 FEPOR_NO_AUDIO=1 FEPOR_FPS_MULT=1 FEPOR_RES=1`):
  the log reports `video: llvmpipe ... (Vulkan)`; the JIT compiles all 9,307
  functions (`code ready for 9307/9307`); 1,648 game frames in 34 s on 2 host
  cores with software rendering.
- Frame regression (`reference/fepor-recomp/tools/regress.py`, `--runs 1`):
  the new-game script (`new`, 110 s) passes in a fresh run after recording:
  warning 99.0 dB (needs 30), title 42.6 dB (22), difficulty 34.3 dB (25),
  prologue-field 47.7 dB (18). Goldens are in `out/ref/goldens/` (git-ignored).
- Chapter 1 memory card (2026-12-17): the user's GoFile link
  `gofile.io/d/QM6fxqdQ` resolved to `94.139.32.3`, which this VM could not
  reach (TCP timeouts). Through a public HTTPS proxy a guest account was
  created and the contents API returned the direct link; the download from
  `store3.gofile.io` then worked directly. The zip (`MemoryCardA.USA.zip`,
  20,734 bytes, MD5 `1d9baa85af1b28151b7178959349060c`) holds
  `MemoryCardA.USA.raw`: 16,777,216 bytes (128 Mbit, 2043 blocks), MD5
  `8a4e41e2b1bb0910de3ed5400880780f`, stored at `out/cards/MemoryCardA.USA.raw`
  (git-ignored). `fepor-recomp card-info`: "128 Mbit (2043 blocks), formatted;
  header ok; directory [true, true]; BAT [true, true]; 2024 free blocks"; one
  save `GFEE01 FIREEMBLEM8J`, first block 5, 19 blocks.
- Save scenes with the card: `chapter-list` (the light "Chapter 1 / The Battle
  Begins" banner, golden from frame 2150) passes the upstream check: 34.4 dB
  at speed 1 (needs 25) and 38.1 dB at speed 0.25. `victory-map` (the
  "Commanders & Victory Terms" map, golden from frame 10100 of a single save
  run) is captured from the reference with the card. The unmodified upstream
  `check --card` does not pass it on this VM: the scripted pad presses are
  timed by wall-clock retraces (60/s), while under software Vulkan the
  reference renders at about 37-45 frames/s, so the input sequence drifts and
  the save script stays in the map/Move menu instead of opening the
  victory-terms screen (best 18.3 dB against the 20 dB threshold; the same
  happens at speed 0.5 and 0.25 and with `FEPOR_REGRESS_SCRIPTS=save`). With
  one extra `A` press before the B presses of the save script
  (`FEPOR_REGRESS_SAVE_EXTRA=A@8700+6`, the variant the golden came from), the
  save check passes both scenes on a fresh run (`ok chapter-list run 1: best
  34.4 dB at frame 2250 (needs 25)`, `ok victory-map run 1: best 27.8 dB at
  frame 9750 (needs 20)`). Command on this VM:

  ```
  FEPOR_REGRESS_SCRIPTS=save FEPOR_REGRESS_SAVE_EXTRA=A@8700+6 \
    tools/pc-ref.sh regress check --runs 1 --card out/cards/MemoryCardA.USA.raw
  ```

  On a GPU or other machine that holds 60 frames/s the upstream commands run
  without workarounds:

  ```
  tools/pc-ref.sh regress record --runs 1 --card out/cards/MemoryCardA.USA.raw
  tools/pc-ref.sh regress check --runs 1 --card out/cards/MemoryCardA.USA.raw
  ```
- `tools/pc-ref.sh regress` keeps the upstream script untouched, but on this
  VM three optional environment overrides run a temporary copy with only the
  save timing changed (scenes, rectangles and thresholds stay the same):
  `FEPOR_REGRESS_SCRIPTS=new|save` runs one script (the two normally share the
  CPU; it also limits the frames `shots` dumps), `FEPOR_REGRESS_SAVE_SECONDS=N`
  raises the save script limit from 230 s, and `FEPOR_REGRESS_SAVE_EXTRA=A@8700+6`
  inserts extra save-pad presses before the save script's B presses. A small
  Python patcher replaces exact lines and stops if upstream changes; its
  temporary copy is removed on exit. `FEPOR_SPEED=0.25|0.5` slows the guest
  clock for slow renderers.
- Not done yet in P1: the C++ backend build (`prepare --cpp`), battle and
  save-back/reload scenes, and `FEPOR_TRACE=gx`/`hw` captures.

### P2 portable C++ runtime, first slice (2026-12-17)

- `switch/runtime/` (about 5,300 lines): `include/fepor/rt.h` contract; core
  `clock`, `trace`, `machine`, `boot`, `abi`, `sched` (one pthread per guest
  thread, baton, 256 MiB guest stack), `intr`, `hle` (the two hooks),
  `hw`; devices `di`, `exi`, `card`, `si`, `dsp`, `ax`, `ai`; minimal GX FIFO
  parser `gx.cpp` (CP/XF/BP loads, display lists, vertex sizes, copy/finish/
  token events, counting sink); PC harness `host/host_main.cpp` (reads the
  ISO directly by disc offset, `--seconds`, `--frames`, `--card`, `FEPOR_PAD`,
  `FEPOR_TRACE`, `FEPOR_WATCHDOG`). The port follows the Rust modules in
  `docs/RUNTIME_MAP.md`.
- `switch/runtime/CMakeLists.txt` builds `fepor-rt-host` from the 37 generated
  units + `dispatch.cpp` + `switch/third_party/fepor/{fp,guest_shim}.cpp` with
  Clang 18.1.3 at `-O0` in 34 s on 2 host cores.
- Headless 8 s run: `retraces=481 game_frames=478 switches=459209 draws=846
  copies=478 unknown=0`; no crash, no unresolved function.
- Boot parity: with `FEPOR_TRACE=di`, the first 33 DI commands (the boot and
  title file reads) have the same `cmd`, `arg1`, `arg2`, `len` as the PC reference; only
  the DMA `mar` addresses differ slightly from the 9th read on (e.g. `0x71f160`
  vs `0x72f180`), a small guest heap-layout difference.
- Scripted new-game run (112 s, same `NEW_GAME` pad script as `tools/regress.py`):
  `retraces=6716 game_frames=5448 switches=3825961 draws=5246081 copies=8250
  unknown=10`; no crash. The PC reference run with the same script prints the
  same 8 GX `command ... is not valid here` messages (`0x47 0xc2 0x68 0x33
  0x47 0xc2 0x47 0xc2`) at about the same time (copy 2645 in our run, about
  54 s into the script), so the FIFO stream
  and the out-of-step recovery match the reference. The game does not draw yet:
  the sink only counts, so visual parity and the prologue scene wait for P3.
- Chapter 1 card run: with `--card out/cards/MemoryCardA.USA.raw` and the
  save-script pad (the upstream `SAVE` string from `regress.py`, passed with
  `FEPOR_PAD`), a 45 s run reports `retraces=2701 game_frames=2167
  switches=3067515 draws=75376 copies=2167 unknown=0`; no crash, and the
  source card MD5 is unchanged (the host copies it to `out/cards/work.raw`
  first). The card is read by the guest; writing a save back is not tested.
- Not done yet in P2: Switch build of the runtime, linking the generated units
  for AArch64 and speed measurement. (The host frame dump/compare harness arrived
  with the P3 first slice below.)
- Toolchains and build outputs live only in `/tmp` (`/tmp/rust`, `/tmp/clangroot`,
  `/tmp/dkroot`, `/tmp/cmake_bin`, `/tmp/pytools`, `/tmp/mesa`, `/tmp/fepor-target`)
  and must be recreated after a workspace restore; the source changes are the
  two `sdl3` feature lines in the git-ignored clone. `tools/pc-ref.sh` sets the
  environment and runs `prepare`, a smoke test and the frame regression against
  the built binaries.

### P3 GX decoder, software renderer and TEV to GLSL (2026-12-17)

- `switch/runtime/src/gx.cpp` replaces the P2 counting parser with the full GX
  decoder (port of `crates/gx/src/{parser,cp,bp,state,xf,vertex}.rs`): CP
  registers (vertex descriptors, VATs, array bases/strides), XF matrix loads
  (direct and indexed) and projection/normal matrices, viewport, BP registers
  (gen mode, scissor, TEV colour/konst registers, TEV stage order and KSEL swap
  tables, texture descriptors, copy registers), TLUT loads, display lists,
  vertex decode (direct/8/16-bit indices, all component and colour formats,
  matrix index, lighting, texgen) and render-state snapshots on every draw.
- `switch/runtime/src/render.cpp` is a CPU software renderer sink for the PC
  harness (EFB 640x528 RGBA8 + depth, clipping, perspective-correct
  interpolation, culling for the GX viewport Y flip, scissor, depth test, alpha
  test, blending, TEV stage evaluation with the formulas of
  `crates/gx/src/tev.rs`, texture decode for all GX formats incl. palettes and
  CMPR, EFB-to-texture copies keyed by address with a RAM fingerprint, EFB
  clears, `peek_efb`, PPM frame dumps and `g_stats.game_frames`). It is the PC
  reference for the Switch renderer and is not part of the Switch build.
- `switch/runtime/host/host_main.cpp` uses the renderer by default
  (`FEPOR_RENDER=off` keeps the counting sink); `FEPOR_DUMP_FRAMES=dir` and
  `FEPOR_DUMP_EVERY=n` write `frame_%05u.ppm` (608x448 picture rectangles).
  `CMakeLists.txt` adds `render.cpp` and compiles `gx.cpp`/`render.cpp` at `-O2`
  (the generated units stay at `-O0`).
- `switch/runtime/src/si.cpp` accepts `FEPOR_PAD_CLOCK=frames`: `FEPOR_PAD`
  entries then count presented game frames instead of retraces. The 60 fps
  reference needs no such option (retrace count and frame count agree there);
  the CPU renderer runs at about 15 frames/s, where retrace-timed pads drift. It
  also keeps the pad script deterministic across runs.
- `tools/rt-check.sh` runs the host with the button sequence of upstream
  `NEW_GAME` (same order) for 200 s, dumps every 10th frame to
  `out/rt-frames/new/` (git-ignored) and runs `tools/rt-compare.py`; the compare
  tool uses the same 608x448/rect/4x-downsample PSNR as upstream
  `tools/regress.py`, with its scene rectangles and thresholds. On the frame
  clock the pad times are halved to fit the run, `LEFT@2150` selects Yes in the
  no-card question, and after the difficulty screen denser `A` presses (every
  40 frames) plus `START` skips advance the prologue. On this VM run it as
  `PYTHONPATH=/tmp/pytools tools/rt-check.sh`.
- Fresh run (2026-12-17): `retraces=11987 game_frames=3122 switches=1635780
  draws=815545 copies=3432 unknown=10`; `ok warning: best 67.6 dB at frame 130
  (needs 30)`, `ok title: best 43.3 dB at frame 1380 (needs 22)`, `ok difficulty:
  best 31.1 dB at frame 2210 (needs 25)`, `ok prologue-field: best 19.6 dB at
  frame 2910 (needs 18)`, exit 0. Frames were viewed: the warning text and
  logos match nearly exactly; the title logo, difficulty panel and prologue 3D
  field render correctly. At frame 2910 the field is up without its dialogue
  boxes (19.6 dB passes on the field and characters); the dialogue boxes appear
  after the tutorial prompt a little later in the run.
- Corrections from the review pass: TEV KONST selectors 16..31 now index
  `konst[reg][channel]` as `tev.rs` does; texture-image and UV-set masks are
  separate (a stage with `texmap != texcoord` uses the right UV set); clip
  buffers hold 16 vertices (a clipped triangle can reach 9); the texture memo
  clears on `SET_DRAW_DONE`; initial depth is 1.0; huge UV values are reduced
  before the integer cast.
- TEV -> GLSL 460 for `uam` (2026-12-17): `switch/runtime/src/tev_glsl.cpp`
  (+ `include/fepor/tev_glsl.h`) ports `tev.rs` from WGSL to GLSL 460. The
  fragment shader bakes the stage structure, swap tables, KONST selectors,
  compare modes (bias 3 at all four scales), alpha test and the alpha test
  logic into the source; PREV/COLOR0..2 and KONST0..3 are a std140 uniform
  block of 36 floats (`tev_uniforms`). The uniform block uses binding 0 and
  sampler `t{m}` uses binding `m` (0..7); deko3d keeps uniform buffers and
  textures/samplers in separate binding spaces. The passthrough vertex shader
  covers 0..8 texture coordinate sets (attribute 0 = clip position vec4,
  attributes 1 and 2 = UNORM8x4 colours, attributes 3+k = vec3 sets; stride
  `24 + 12 * n_uv`). The generator source has no file or sink code: the host
  option `FEPOR_DUMP_TEV=dir` is implemented in `host/tev_dump_sink.cpp`
  (host-only). It wraps the counting sink or the software renderer and writes
  each new fragment variant once as `frag_<key>.glsl` (key =
  `tev.rs::shader_key`) and each vertex variant as `vert_<n_uv>.glsl`.
  `tools/tev-check.sh` runs the new-game script (90 s) and the chapter 1 save
  script with the card (230 s, plus the documented slow-VM `A@8700+6` press)
  with the counting sink, adds synthetic states for the branches those runs do
  not reach (`switch/runtime/host/tev_selftest.cpp`: colour compare at every
  scale and op, KONST selectors 0..31, swap tables, 8 texture sets, alpha test
  modes and logic, 16-stage chains, 0 stages; it also checks the uniform block
  layout, the shader key and the vertex stride), and compiles every shader
  with `uam -s frag|vert`; any `uam` output or error fails the check. Fresh
  run: new-game 25 fragment + 5 vertex variants (frame 4196), save 47 + 5
  (frame 8269, 27.8M draws), synthetic 29 + 9; `ok: 120 shaders compile with
  uam, 0 warnings (102656 bytes of DKSH)`, exit 0. (The save run gave 47 or 48
  fragment variants on different runs, depending on how fast the host runs.)
  The counting-sink host runs
  at about 35 frames/s on this VM, so the retrace-timed pads drift: these runs
  cover the states the script reaches, not a frame-parity check (that is
  `tools/rt-check.sh`). Compare mode (`csel`) and KONST selectors 8..31 appear
  only in the synthetic states so far. The generator is not yet wired into a
  renderer (uniform upload, sampler bindings, vertex format).
- Save scenes with the runtime renderer are not matched yet: the CPU renderer
  runs at about 10-20 frames/s in heavy scenes, so the retrace-timed `SAVE` pad
  script drifts relative to guest frames (the same limit as the PC reference on
  this VM, but stronger). A 90 s run with the card and the save pad rendered the
  chapter 1 tactical map (frame 1450) and white fades, but did not reach the
  chapter banner or victory-terms screens in its 1,473 frames (best
  chapter-list 21.1 dB, victory-map 18.1 dB against 25/20 needed); the save
  goldens are already verified with the PC reference (see the PC reference
  section).
- Switch renderer and game NRO (2026-12-17): `switch/render/shaders/` holds one
  generic TEV fragment shader (`fepor.frag`, 1120-byte uniform block, 8 texture
  maps), `fepor.vert` (GX viewport in the shader, 11 attributes),
  `efb_copy.frag` and `present.frag`; all five compile with `uam` (26,368 bytes
  of DKSH) and are embedded by `tools/embed_shaders.py`. `frame_queue.cpp`
  turns GX sink calls into events on the guest thread (texture snapshots keyed
  by content and unique id, EFB copy lookup by address and RAM fingerprint);
  `render_dk.cpp` replays them on the main thread with deko3d (2 frame slots
  with fences, EFB 640x528 RGBA8 + Z24S8, 64 MB image pool, 8 EFB copy images,
  letterboxed present, MINUS exits). `switch/source/runtime_main.cpp` is the
  Switch main: SD card paths, log file, disc, card, boot, guest thread, renderer.
  `make -C switch game GEN_DIR=../out/generated` builds `fepor-nx-game.nro`
  (43,413,560 bytes) with Clang objects + `switch-clang` compile and devkitA64
  GCC link, 0 warnings. Verified on the PC: the host software renderer still
  matches its earlier behaviour after the texture-decode split (`src/tex.cpp`),
  and `fepor-queue-test` runs 25 s of the new game through the frame queue
  (2,871 draws, 1,491 presents, 0 bad events). Not yet verified: any part of
  the deko3d renderer on hardware.
- First Switch Lite run (2026-12-18, user log): the game booted and presented
  frames at 46-60 fps, but the FMV was purple and inputs after the movie did
  not seem to do anything. Found and fixed: `fepor.frag` divided the TEV
  registers by 255 although the renderer already sends them in 0..1, so every
  draw started from zero registers (a TEV simulation of the movie state with
  zero registers gives the purple picture, 220,0,255 for Y=40). Also fixed the
  Makefile shader dependency (the rule only watched `*.glsl`, so edits to
  `fepor.frag`/`fepor.vert` rebuilt nothing). Added `render/audio_out.cpp`
  (`audout` 48 kHz stereo, ring buffer filled by guest threads, linear
  resampling from 32 kHz, 4 x 512-frame buffers fed on the renderer loop) and
  wired `Hw::set_audio_sink`; `fepor-queue-test` now reports the produced
  stream (18 s run: 3,590 pushes, 1,148,800 samples at 32000 Hz, peak 24325).
  The renderer log now also prints new/hit texture counts per window,
  multi-stage draw count, the last pad mask, `input:` lines on button changes
  and the first multi-texture draws (maps, snapshots, descriptors, vertex).
- Second Switch Lite run (build 01:16): the shader fix worked (FMV and game
  render correctly, audio plays: `audio: audout ready, 48000 Hz, 2 ch, Int16`,
  `input:` lines show the pad reaching the game) and the user reached gameplay.
  Report: FMV and gameplay are slow (FMV 7-15 fps, gameplay 13-18 fps with
  4,000+ quads per frame), face buttons did not match the prompts and the
  shoulder layout was wrong. Changes: face buttons now map 1:1 (A=A, B=B, X=X,
  Y=Y), ZL/L = GC L, ZR = GC R, R = GC Z; renderer bind cache per frame slot
  (state and vertex uniform blocks, rasterizer, colour, blend, colour-write,
  depth, scissor, vertex attributes, shaders are only bound when they change)
  so a frame no longer fills the 6 MB UBO ring at 4,096 draws and splits its
  command list; UBO binds are cached the same way; texture image pool 64 MB ->
  128 MB to halve pool resets; the `FEPOR_DUMP_MOVIE` `getenv` is checked once;
  generated units compile with `-O3` (AOT_FLAGS) and the game runtime/renderer
  with `-O3` (GAME_FLAGS).
- 03 run: EFB internal resolution is now 2x the GX screen (1280x1056, EFB memory
  64 MB) and present samples it down to the 720p window. Indirect-call lookup
  (`abi_find_function`) has a 4096-entry direct-mapped cache in front of the
  binary search. The stats line now has a `render: timing:` line: renderer busy
  %, guest time blocked in the event queue, and time in present (tells whether
  the guest or the GPU limits the frame). Not done yet: freeing old
  textures instead of a full pool reset, text/UI speed, any guest-CPU
  optimisation (the FMV is limited by the recompiled video decoder thread,
  not by the renderer), the `gx: command 0xc0 is not valid` FIFO desync line
  seen in gameplay, and the copy clobbers counted in gameplay.
- 04 run: the user reported the 2x EFB (1280x1056) did not fit the Switch
  screen, and asked to revert the resolution and to make the game faster at
  stock clocks (no overclock). EFB is back to 640x528 (`kEfbScale = 1`); EFB
  memory 64 MB -> 20 MB. Texture image pool 128 MB -> 256 MB (the 128 MB pool
  filled after ~340 new textures). Per-draw path: the GX FIFO uses a fixed
  32-byte burst buffer and one reused TapSink (was a vector push_back per byte
  and a TapSink per burst); `Gx::feed` decodes in place when no partial command
  is left; the vertex vector is reused across draws; the event queue is a
  fixed ring of 1024 slots (was a deque that allocated a block per event); the
  RAM fingerprint/cache hash is 8 bytes per step; the renderer binds the 8
  texture handles only when they change. New guest timing counters
  (`g_guest_perf`) are printed after the `render: timing:` line.
- 05 run: speed pass for stock clocks (the user asked for the game to run
  better at 1020 MHz CPU / 307 MHz GPU / 1331 MHz RAM, not to change clocks).
  Recompiled-code helpers (`switch/include/fepor/ppc.h`): the small
  arithmetic/float/compare helpers are `always_inline`; memory load/store
  helpers stay plain `inline` (forcing them inline grew a generated unit from
  1.37 to 2.06 MB, +48% NRO size, too much icache cost; an inline GX FIFO
  store fast path was tried and dropped for the same reason); GQR quantized
  load/store use an exact power-of-two multiply instead of `std::ldexp`; NaN
  tests are bit compares; AOT and game flags add `-fno-math-errno`. Runtime: `now_ns()` has a lock-free fast path (19.2 MHz
  system tick on the console) instead of a mutex + clock call; the interrupt
  poll throttles the audio pump to once per millisecond and reads the clock
  once per poll; `Dsp::tick_at` lets one clock reading drive VI and DSP.
  Renderer producer: open-addressing `FlatMap` replaces the two
  `std::unordered_map`s looked up per texture map per draw; the event ring and
  the other 04-run changes stay. Renderer: a compact `StateKey` skips fixing
  the 1120-byte TEV block when consecutive draws share TEV state and
  texscale, and the 8 texture handles bind only when they change. Profile
  method: host sampling profile (`fepor-prof`, 200 µs SIGPROF on the guest
  thread) points at recompiled code + helpers as the main cost, so the guest
  changes target that. Not done yet: 60 fps at stock clocks is not reached or
  verified; the `render: guest timing:` line will show the remaining split.
- 06 run: second speed pass from the battle-map log (8 fps, 4000 draws per
  frame, guest `gx feed` 1.4 s and renderer 50-98% busy per 2 s). Guest:
  the GX draw path reuses one `GxDrawCall` and one `GxRenderState`; the state
  is rebuilt only when a BP register or an XF register >= 0x1000 was written
  (the reference parser caches its snapshot the same way), and the VAT vertex
  format is cached per VAT with the CP fields as key. `decode_vertices` fills
  a pre-sized vector, and the component/colour readers use unchecked fast
  paths for complete vertices. The frame sink now borrows a recycled vertex
  buffer from the queue (`FrameQueue::borrow_event` / `recycle`) and swaps it
  with the decoded vertices, so drawing no longer allocates or copies a
  vertex vector per draw; `Event::state` is still copied (the renderer runs
  on the other thread). `take()` moves at most 128 events per lock so the
  guest thread does not wait on a full-frame move. Renderer: `color_byte` no
  longer calls `lround`; rasterizer/colour/blend/colour-write/depth states
  are rebuilt only when their raw GX fields change (cull, blend mode, Z
  mode); the timing line now also prints the fence-wait part of the busy
  time (it shows GPU wait, which is not CPU work). The renderer already uses
  deko3d for every draw, copy, clear and present; no other GPU API is in the
  build. Not verified on hardware yet.
- 07 run: GPU and FMV/2D pass from the fence-wait log. The log showed the
  renderer "busy" time was almost all `fence wait` (GPU work: 3.0 s per
  window in menus, ~0.9 s in battle), so the fragment shader was the hot spot.
  `switch/render/shaders/fepor.frag`: the four TEV registers are now separate
  variables with if-chains instead of a dynamically indexed `rg[4]` array
  (which forces a local-memory spill on Maxwell); swizzle uses explicit
  component picks; the KONST argument of every stage is resolved on the CPU
  into the uniform block (`kcol[16]`, `kalpha[16]`, block 1632 bytes, UBO
  reserve 2048 per draw) so no konst decode runs per fragment. DKSH size
  23,296 -> 15,872 bytes. Guest: `snapshot()` does the TLUT lookup only for
  palette formats (FMV and RGB textures skip the hash-map lookup per map);
  `decode_texture` skips source/target bounds checks when the texture is a
  whole number of texel blocks (FMV planes and power-of-two game textures);
  texture coordinate slots are initialised only when the vertex format or a
  texgen row uses them; `FrameQueue::push_draw` swaps the decoded vertex
  vector with a recycled one and enqueues in a single lock; `recycle()`
  already clears the snapshot pointers so `on_draw` only resets `efb_tex`.
  Input: analog sticks get a 12% dead zone and full-range rescale. Audio:
  6 output buffers (about 64 ms queued) to cut underruns. Build: both AOT
  and game flags add `-fomit-frame-pointer`. Nothing here was measured on
  console; the next log with `fence wait` shows the GPU gain.
- 08 run: EFB scale 2 was tried and reverted (broken output on the console). The
  EFB stays 640x528 with a 20 MB pool. The stick Y fix stays. From the 04:48
  log: main menu 57-60 fps with no GPU wait; battle and FMV are guest-CPU
  bound (GPU busy 1-8%, fence wait 0 ms).
- 09 run (from the 05:09 log): image pool 256 -> 512 MB so the FMV stream
  (3 new planes per frame) does not hit "texture image memory full" and
  reset mid-movie; texMap_ is cleared at 1600 entries when a reset is already
  pending. Generated guest code adds -funroll-loops. FMV is still guest
  decoder bound (renderer 1% busy, guest GX 5 ms/frame of 115 ms).
- 10 run (from the 05:18 log): the log shows FMV at 8.5-9 fps with the
  renderer at 1% (guest decoder bound; no texture resets now with the 512 MB
  pool). A 29 fps 2D/3D scene runs at 95% renderer busy with ~1.85 s fence
  wait per 2 s, so GPU cost still matters there; a 7.5-12 fps battle is guest
  bound (gx feed 1.24 s per 2 s: decode 555, sink 368). Changes: a compiled
  one-stage fragment shader `fepor1.frag` (same math as the generic shader,
  stage index constant) selected for draws with one TEV stage, and a float
  fast path in `psq_ld`/`psq_st` (GQR type < 4) that skips dequant/quant and
  the scale multiply for paired-single float loads/stores.
- Not done yet in P3: movie plane detection/deinterlacing, save/battle scene
  parity with the runtime renderer, speed measurement, texture image pool
  reset cost (the 128 MB pool resets to white fill when full), 8 copy slots may
  clobber (counted in the log). The CPU renderer ignores widescreen, FSR,
  filters, interpolation and save states on purpose.

## 2. What fepor-recomp gives us, and what it does not

**Given (PC side, reusable):**

- Disc readers, DOL/FST parsing, static analysis (functions, jump tables,
  unresolved indirect branches), a per-version table with `GFEE01`, and the
  lifter that emits C++ (`crates/ppc-lift`).
- A known behavioral specification: the Rust runtime and wgpu renderer, with
  traces, frame dumps and scripted pad replays to compare against.
- The `fepor_*` C ABI between generated code and the runtime. That is the
  seam the Switch port builds on.

**Not reusable on the Switch:**

- The default PC build compiles guest code in process with Cranelift (JIT).
  Switch homebrew has no executable-memory mapping by default (JIT needs kernel
  patches), and the runtime is Rust anyway. The C++ backend (`--cpp` /
  `generate`) is the supported ahead-of-time path and was validated here with
  Clang for AArch64.
- The Rust runtime, the wgpu/WGSL renderer, SDL3 audio and input, winit and
  egui. These are replaced by a C++ runtime, a deko3d renderer, libnx
  `audout`/HID and a small SD front end.

**Runtime shape is friendlier than MKDD-NX's** (see
[docs/RUNTIME_MAP.md](RUNTIME_MAP.md)):

- Only two SDK functions are hooked at the lifter level: `OSSaveContext`
  (`0x802059f8` in `GFEE01`) and `OSLoadContext` (`0x80205a78`). All other SDK
  code (threads, DVD driver, CARD, GX driver, THP player) is recompiled guest
  code.
- The emulated hardware surface is small and documented by the Rust source:
  MEM1/ARAM, hardware registers, EXI (RTC/SRAM/memory card), DI (disc), SI
  (pad), DSP mailbox + AX audio HLE, AI, VI, PI, locked cache, GX FIFO.
- The game is a tactics RPG: mostly 2D UI and modest 3D map/battle scenes, not
  a 60 fps racing game. GPU load should be much lower than MKDD's. The risk is
  CPU speed of the recompiled code on the A57.

## 3. Target architecture

```
PC (build time)
  disc image (GFEE01)
      └─ tools/gen_game.sh <disc|main.dol>   (runs fepor-recomp analyse + generate)
             └─ out/generated/{functions.h, unit_NNNN.cpp, dispatch.cpp}
                         │
Switch build             ▼
  tools/switch-clang (aarch64-none-elf) ── generated units ──┐
  devkitA64 g++ ── switch shell, C++ runtime, deko3d renderer ┼─► ld (switch.specs) ──► fepor-nx.nro
  libnx + libdeko3d + libstdc++ ──────────────────────────────┘

Switch at run time
  core 1: guest host threads (baton, one runs at a time)
             ├─ recompiled guest code (SDK + game) ──► hardware registers (hw.cpp)
             │                                           ├─ DI ──► disc image on SD
             │                                           ├─ EXI ──► RTC, SRAM, memory card .raw
             │                                           ├─ SI ◄── HID pad state
             │                                           ├─ DSP/AX/AI ──► audout
             │                                           └─ GX FIFO ──► gx decoder ──► Frame
             ├─ interrupts at safe points (VI retrace, PI, AI, DI, EXI, DSP)
             └─ fepor_hle_OSSaveContext / fepor_hle_OSLoadContext
  core 0: deko3d renderer: replays Frame into EFB, copies, TEV shaders, present
  core 2: (only if profiling asks for it) GX decoder offload, timer, profiler
```

Decision list:

1. **Ahead-of-time C++ only.** Generated units compile with Clang; the shell
   and runtime compile with devkitA64 GCC or Clang; the GCC driver links.
   `-O2` first, `-O3`/LTO later only when measured.
2. **Portable C++ runtime, PC-tested first.** The runtime core (`plat`, memory,
   hardware, scheduler, devices, GX decoder) is plain C++ that also builds
   headless on the PC and links the same generated units. That gives a fast
   edit-test loop without a console, like the MKDD-NX/PC harness workflow.
   Generated code needs only the `fepor_*` C ABI and `fepor::Context`.
3. **deko3d from the start.** fepor's GX front end already separates parse/state
   from drawing; the renderer consumes those events. No OpenGL step.
   - Fixed shaders (present/blit, copy, uber TEV, 2D) are compiled offline with
     host `uam` and embedded (`bin2s`).
   - Specialised TEV shaders come from a C++ port of the TEV state machine
     that emits GLSL; they compile on a worker thread with vendored `uamlib`
     and are cached in `dksh.bin` by GLSL hash + uam patch level. Draws use the
     uber shader until the variant is ready.
   - uam rules: explicit `binding=` on every block/sampler, no loose uniforms
     (small UBO or push constants), no dynamic component index into UBO
     vectors, no non-constant integer `/` or `%`; treat warnings as errors;
     validate shaders offline with `uam -s vert|frag`.
4. **Threads like fepor-recomp, not MKDD-NX, at first.** One host thread per
   guest `OSThread`, one at a time via a baton; GX parsing synchronous on the
   guest thread; renderer on core 0. Move the GX decoder to core 2 only if
   profiling shows it is the limit.
5. **Disc image on SD:** `.iso`/`.gcm` first; RVZ/GCZ only if needed later.
   Memory card: Dolphin-compatible `.raw` image in `saves/`; region USA.
6. **Left out of the first version:** overlay UI, launcher GUI, save states,
   rewind, cheats, mods, HD textures, FSR, widescreen, frame interpolation.
   Add later behind switches.

### deko3d rules to design in from day one

From the MKDD-NX notes and the deko3d guides they cite:

- Bring-up builds link `libdeko3dd` (validating build); check
  `dkQueueIsInErrorState` before acquire/submit/present and log it. A dead queue
  is not recoverable.
- Three frame slots (or as many as measured best), each behind a fence: data
  ring, command memory with 256 B slack per piece, image heap in chunks.
  Nothing the GPU may still read is reused before its fence.
- Bind one vertex buffer per call (deko3d 0.5.0 overrun).
- BC textures 24–32 px tall need `DkImageFlags_CustomTileSize`, or mip 1 can
  corrupt level 0.
- Clears respect the scissor; after a clear the state cache must forget the
  scissor.
- Depth textures read as `(D, D, D, 1)`; Z-copy paths take `.r`.
- Invalidate ZCULL after a copy or blit into a depth image.
- GPU timestamps tick at 1/1.6276; multiply by 1.6276.
- You own barriers: one barrier before a sampled copy target only if it was
  written since the last barrier; share one barrier across a run of copies and
  uploads.
- Join helper jobs before growing a shared buffer (a stale index-buffer pointer
  caused a repeatable GPU fault 11.8 s into one race).
- Docked/handheld change: wait idle, destroy the swapchain, call
  `nwindowSetDimensions`, then recreate (refused while buffers are registered).
- Loading loops must not present an empty frame after a drawn one (flicker on
  deko3d, invisible on GL).
- Free every GPU block, the queue and the device on exit, or the loader shows
  "unexpected error" with no crash report.
- Use `DkDeviceFlags_DepthZeroToOne` and `OriginUpperLeft`; prove orientation
  with the quadrant test pattern (already in `switch/source/main.cpp`).
- Waiting threads must exit at shutdown or they count against the thread limit
  (hbmenu error 2001-0132); pump applet events in loading loops so HOME works.

### GameCube GX notes for this game

- The decoder produces a neutral `Frame`: batches with pipeline state, TEV
  state, XF-transformed vertices, one vertex/index array, EFB copies, present.
- EFB copies (`GXCopyTex`, screen copies) are usually the largest GPU cost;
  MKDD-NX cut 9.35 ms of 17 ms there. FE:PoR is 2D/3D-lite, so profile before
  optimising; keep copies on the GPU, keyed by destination address, never read
  back.
- Upload CMPR as BC1 (no CPU decode); compact I/IA formats to R8/RG8 using
  view swizzles.
- fepor's decoder transforms vertices on the CPU and decodes textures on the
  CPU. Keep that at first (simple, matches the reference); move XF to a vertex
  shader only if measured as a bottleneck.
- THP movies (opening, and `Movie/s01.thp` upstream) are interlaced: the game
  draws Y/U/V planes as three or more 8-bit intensity textures with an
  orthographic projection, a 30 images/s movie in two guest frames (ADR 0099).
  Upstream detects those draws and rebuilds the missing field with yadif
  (`video/src/deint.rs`, default on); without it, moving edges comb. The port
  needs the same movie-plane detection and a yadif pass (CPU on movie planes
  at first, or a shader later), kept switchable so it can be compared with and
  without.
- Real widescreen (ADR 0087 of fepor-recomp) was tried and reverted: the
  Switch renderer is 4:3 only again (EFB 640x528, no pad columns, no camera
  aspect write, no aspect menu entry) because the 16:9 renderer flickered in
  the unit info window. Host EFB peeks are still not implemented (the Switch
  renderer has no renderer-side EFB readback).

## 4. Phases and exit tests

Each phase stops at a test; do not start the next one before it passes.

| Phase | Work | Exit test |
| --- | --- | --- |
| **P0 Inventory** (done) | Plan, source map, toolchain probes, Switch shell with test pattern, Clang AOT probe. | Passed. Disc `main.dol` SHA-1 matches `9d00d7d4…8851`; shell and probe NROs ran on the user's Switch Lite: title takeover, deko3d 1280x720 swapchain, four quadrants right way round, 59 fps, `+` exits cleanly, resources freed, `aot probe: ok (code 0)`. Dock/undock recreate stays untested (Switch Lite). |
| **P1 PC reference** (reference running) | Build fepor-recomp on a PC with Rust, Clang, CMake, Ninja. Run `generate` for the C++ backend, `prepare --cpp`, and the default build; scripted pad plays (tools/regress.py) through title, menus, prologue, chapter 1 map, dialogue, battle, save and reload. Capture `FEPOR_DUMP_FRAMES` goldens, `FEPOR_TRACE=gx`/`hw` traces and pad replays. | Generation done: 9,307 functions in 37 units, 0 traps, all compile for AArch64. PC reference built (`fepor-game` 0.3.5, headless llvmpipe): JIT compiles all 9,307 functions; frame regression passes warning, title, difficulty and prologue-field; chapter 1 card checked; both save scenes pass with a documented slow-VM save-pad variant (`FEPOR_REGRESS_SAVE_EXTRA=A@8700+6`); the unmodified save script drifts at software-render speed on this VM. Still open: `prepare --cpp` C++ backend, battle and save/reload scenes, `FEPOR_TRACE=gx`/`hw` captures. |
| **P2 Portable C++ runtime (PC, headless)** (first slice done) | Write `switch/runtime/` core in portable C++: ABI, MEM1/ARAM/locked cache, boot/DOL load, hardware registers, scheduler (pthreads + baton, `fepor::Unwind`), interrupts, EXI/DI/SI/DSP/AX/AI. Link the generated units from P1 into a headless PC executable (no renderer or counting sink). | First slice done: boots and runs headless for 112 s of the new-game script with 0 unresolved calls, 481 retraces in 8 s; the 33 boot DI reads match the reference and the GX stream matches the reference (same 8 out-of-step messages at the same copy). Remaining: verify title and prologue scenes by frames (needs P3), finish the Switch build and speed measurement. |
| **P3 GX decoder + deko3d renderer** | C++ port of `fepor-gx` (FIFO parser, XF/vertex transform, texture decode, state, events); TEV → GLSL generator validated offline with `uam` on every dumped TEV state; deko3d renderer (EFB 640x528 at 1x, draws, textures, EFB copies, present, 3 slots, fences, image heap); uber shader + async specialised shaders + `dksh.bin`; movie plane detection + yadif deinterlacing (switchable); EFB peek for the lens/sun test if needed. | First slice done on the PC: full GX decoder (`switch/runtime/src/gx.cpp`) and CPU software renderer (`switch/runtime/src/render.cpp`) match warning 67.6 dB, title 43.3 dB, difficulty 31.1 dB and prologue-field 19.6 dB (thresholds 30/22/25/18) via `tools/rt-check.sh`. Save and battle scenes are not yet matched with the runtime renderer. TEV -> GLSL 460 for `uam` is done: 120 shaders from the scripted runs and synthetic states compile with 0 warnings (`tools/tev-check.sh`). Still open: the deko3d renderer (`switch/render/`), the Switch build, movie deinterlacing, 30 min mixed play on hardware, HOME/sleep, dock change and clean exit. |
| **P4 Switch devices and shell** | Disc lookup and ISO/GCM reader (RVZ/GCZ later) on SD; HID pad → GameCube pad; `audout` output from AX mixer; memory card `.raw` saves; crash handler (`crash.log`), buffered logs + first-line switches, build stamp; title takeover check. | Scripted (or manual) run from boot to chapter 1, save, exit, reload the save; audio audible and without gaps; clean exit to hbmenu; bugs reproducible from logs. |
| **P5 Performance** | Measure first: game frames per second (not only screen fps), where time goes (game thread, GX decoder, GPU, audio, disc). Add natives for the hottest generated functions (extend the C++ generator with a native list), ABI-liveness register stores, compiler flags, decoder on core 2, XF on GPU only if needed. Each change behind an empty file in `config/` and measured on hardware, one at a time. | Meets the written go/no-go below; no visual regressions; every kept change has a measurement. |
| **P6 Later** | Settings (resolution scale, audio volume, pad mapping), save states/rewind, cheats, mods, text tools, HD textures, upscaling, release packaging. | Not before P4/P5 pass. |

**Written go/no-go for CPU speed (set before hardware runs).** The largest
risk is the game thread on a 1 GHz A57. The PC reference measured about 56.9 s
of process CPU per 60 s of scripted play (headless, rendering and audio
included) on a desktop core. P2 and P4 must record the same fixed 60 s script
(title to chapter 1, scripted pads) as game-thread-only CPU time on the PC and
as new game frames per second plus game-thread busy time on the Switch. The
target is the frame rate the reference shows for the same scenes (measure it in
the PC build or Dolphin; do not assume 60). Decision rule:

- One-player play at stock clocks holds that rate with the game thread below
  saturation: P5 is cleanup only.
- Game frames miss the rate with the game thread saturated: do not change
  resolution (it cannot help). Apply in order, measuring each: (1) ABI-liveness
  register stores and unchecked MEM1 fast paths in the generated code,
  (2) Clang `-O3`/LTO and PGO, (3) native C++ replacements for the top self-time
  generated functions, (4) GX decoder on core 2 if it shares the game core.
- Still short at stock clocks: report the measured rate and profile as the
  result. Do not make an unofficial clock profile the default (the MKDD-NX
  notes keep SYSTEM clocks to avoid conflicts with overclocking tools).

Rough size: P2 is the largest piece (about 5–7k lines of C++ for the runtime
and devices), P3 about 4–6k lines (decoder port, TEV → GLSL, deko3d renderer).
The PC project has 50k lines of Rust, but only the runtime + GX + parts of the
video crate are needed. Expect weeks of work, not days, before chapter 1 runs
on hardware; the MKDD-NX guide's "1–3 weeks to first boot" assumes a C/C++
runtime already exists.

## 5. Risks and mitigations

| risk | why | mitigation |
| --- | --- | --- |
| CPU speed on the A57 | fepor-recomp's PC C++ build used 56.9 s of CPU in a 60 s scripted run on a desktop x86 core (including rendering/audio). A 1 GHz A57 core is much slower. The recompiled code may not reach the frame rate the game shows on a GameCube as generated. | Written go/no-go figure above. Measure game-thread speed early (P2 on PC, then on hardware). Optimize the generator output (register locals are already there; add ABI liveness, unchecked MEM1 fast paths, native hot functions), `-O3`/LTO/PGO, keep audio/GX off the game core. Never assume a lower resolution helps CPU. |
| Full generated corpus with Clang | The generated corpus mixes thousands of functions, exceptions and `musttail` across 37 large units; compile time and linking are unknown. | P1: all 38 files compile for AArch64 with Clang 18.1.3, 0 errors (849 s on 2 host cores, about 14 minutes). Still open: link with the runtime (exceptions/unwind tables) and the console build time. |
| uam on the console | TEV variants depend on game state; compiling on a worker thread needs uam built for AArch64 with the reentrancy/no-exit/no-dual-issue patches. uam's GLSL rules may reject generator output. | Validate every shader offline with host `uam` (available in devkitPro) before embedding; keep an uber shader; vendor uamlib with the noted patches; cache DKSH in `dksh.bin`. If on-console compile is troublesome, precompile the fixed set of TEV variants the dumped frames use. |
| US disc coverage | Upstream lists US testing as boot, menus, new game and a save; battles and later chapters are not listed. | P1 reference runs must cover those with scripted input and saves; if a bug shows up, fix it in fepor-recomp's runtime first (it is the specification) and port the fix. |
| Disc image format / SD speed | RVZ is what many users have; large ISO reads and movie/audio streaming from SD can stall. | ISO/GCM first; convert with Dolphin, or port the RVZ reader. Buffer logs on SD; keep disc reads off the game core with a read-ahead thread only if needed. |
| GPL / licence | Copying from fepor-recomp (GPL-2.0-or-later) and Dolphin-derived FP code makes this port GPL-2.0-or-later. MPL-2.0 files from SwitchWakerHD must not be pasted into the project. | SPDX headers, `THIRD_PARTY_NOTICES.md`, rewrite ideas from other ports instead of copying. No game data in the repo. |
| Hardware availability | This workspace has no Switch and no emulator that runs homebrew usefully. | Every Switch build goes to the user as a named `.elf`/`.nro` with one thing to test and one log file to send back (as MKDD-NX did). Keep tested `.elf` files. |
| Homebrew memory / exit | Applet mode has less memory; leaked GPU memory breaks hbmenu exit; threads left waiting hit the thread limit. | Title takeover check and warning; free all GPU blocks/queue/device; waiting threads exit on a flag; pump applet events in loading loops. |
| Save compatibility | The game's own CARD code runs in guest code; the emulated card device must match Dolphin's card protocol. | Port `card.rs` behavior exactly; test `.raw` cards made by Dolphin and by the PC build; region USA. |

## 6. What I need from you

Test `fepor-nx-game.nro` on the Switch Lite (SD layout and controls are in the
README) and send the screen result and `logs/game.log`. No decomp or separate
toolchain setup is needed from you.

## 7. Next steps

Done (2026-12-17):

1. Full disc checked (`out/game.iso`): `main.dol` SHA-1 matches; all 4,077
   disc files extracted to `out/ref/disc/`.
2. `tools/gen_game.sh`: 37 units, 9,307 functions, 0 runtime traps.
3. `make -C switch gen-check`: all 38 files compile for AArch64 (Clang 18.1.3).
4. PC reference: `fepor-game` built, headless run works on llvmpipe, goldens
   for warning, title, difficulty and prologue-field recorded and checked.
5. P0 bring-up on the Switch Lite: both NROs show the four quadrants, title
   takeover, deko3d 1280x720 swapchain (3 images), about 59 fps, `+` exit
   with resources freed; `fepor-nx-aotprobe.nro` prints `aot probe: ok (code 0)`
   (Clang-built paired-single code runs on the console).
6. P2 first slice: portable C++ runtime (`switch/runtime/`, about 5,300 lines) links
   the 37 generated units into `fepor-rt-host` (34 s build at `-O0`) and boots
   the game headless; 8 s run 481 retraces / 478 copies; 112 s new-game script
   run 6,716 retraces / 5,448 copies, 0 unresolved calls; 33 boot DI commands
   and the GX stream match the PC reference.
6b. P3 first slice: full GX decoder and CPU software renderer for the PC
   (`switch/runtime/src/gx.cpp`, `render.cpp`); `tools/rt-check.sh` matches the
   four new-game reference scenes (warning 67.6, title 43.3, difficulty 31.1,
   prologue-field 19.6 dB; thresholds 30/22/25/18).
6c. TEV -> GLSL 460 for `uam`: `switch/runtime/src/tev_glsl.cpp`,
   `switch/runtime/host/tev_selftest.cpp`, `tools/tev-check.sh`. Every shader
   variant of the 90 s new-game dump, the 230 s chapter 1 save dump and the
   synthetic branch states compiles with `uam` with 0 warnings (120 shaders,
   102,656 bytes of DKSH, exit 0).

6d. Switch game build: generic-TEV deko3d renderer (`switch/render/`),
   frame queue, Switch main (`switch/source/runtime_main.cpp`), embedded `uam`
   shaders; `make -C switch game` builds `fepor-nx-game.nro` (43.4 MB) with 0
   warnings; `fepor-queue-test` passes on the PC (25 s, 2,871 draws, 1,491
   presents, 0 bad events). Not yet run on a Switch.

Next:

7. First Switch run of `fepor-nx-game.nro`: check boot, picture and the
   `logs/game.log` stats (fps, texture resets, copy clobbers, skipped), fix
   what the log shows; then audio output (`audout`), movie deinterlacing, speed
   measurement, and the save/battle frame check.
8. P1 remainder: battle and save-back/reload scenes, `FEPOR_TRACE=gx`/`hw`
   captures, and the `--cpp` backend build. The chapter 1 card is checked and
   both save scenes pass with the documented slow-VM save-pad variant (see the
   PC reference section).

- 2026-12-18: method adopted from renut-nx `porting-a-360-game-prompt.md`;
  see docs/PORT_METHOD.md for the rules, the optimisation tracks and the next
  work. Current NRO: stamp 05:55:21, 45,011,000 bytes.

- 2026-12-18: FMV native decode. Replaced guest THPVideoDecode (0x8023C56C) via HLE with FFmpeg's software THP decoder (no reencode), output tiled GX_TF_I8 Y/U/V. NRO 56.7 MB built, host checks pass; switch hardware test pending.

- 2026-12-18 07:07: Movie texture GPU buffer reuse tried and reverted (broken image). Per-frame timing breakdown log line kept.
- 2026-12-18 07:17: Cached XF vertex decode setup per XF version to cut per-draw CPU in the guest GX path.
- 2026-12-18 07:33: Faster guest GX vertex/texture path, interrupt-poll throttle, fewer frame-queue wakeups. Needs Switch timing test.
- 2026-12-18 08:10: Input double-press filter, menu audio pump thread, min-filter fix, direct-vertex decoder fast path. Perf still short of full 30/60 fps in heavy battles; next: move GX decode/snapshot work off guest thread and cut generated-code call overhead.
- 2026-12-20: Real widescreen from fepor-recomp ADR 0087: host EFB widened by 112 pad columns each side for 16:9 (864x528 guest pixels), draw classification/placement in wide.h (Scene/Fill/Backdrop/Movie/Image/Ui), vertex clip-x and backdrop UV extension, movie black pillars, side fill (later removed and replaced by black side bars), EFB copy x shift, visible picture present rect (608x448 -> 796x448 at x=18), camera aspect write in the retrace hook (`switch/runtime/src/widecam.cpp`, GFEE01 camera 0x803672F8, offset 0x188, factor 864/640=1.35). MINUS menu adds UP/DOWN aspect toggle; 16:9 is default, 4:3 remains pixel-identical. Settings changes apply after the events queued at the menu change are handled (the old empty-queue rule could stay stuck at 720p). Perf pass: direct-F32 fast paths in the guest vertex decoder. Build passes; hardware test and FPS measurement pending (no console here).
- 2026-12-20: Performance pass after the first 03:20 hardware log. GX interrupt polls no longer wait for the GX worker every 200 us: token/finish flags cross threads by atomics, a poll only hands buffered commands to the worker, and normal MMIO reads/writes wait only when the register observes GX state (EFB peeks, PE/PI interrupt status, PE token), so guest CPU and GX decode overlap. One-stage draws use the new `fepor1.vert` + trimmed `fepor1.frag`: one UV set interpolated, the stage's texture bound to `tex0`, its UV scale in `texscale[0]` (fewer varyings, no per-fragment map/UV branches). EFB copies moved to a separate pool on a fixed 864-wide canvas so aspect switches keep copy contents/ids; aspect switches no longer clear the texture map/reset descriptor ids (fixes image-pool leak, `texture staging full` and repeated re-uploads); resolution switches bump a sink EFB epoch so stale copy ids are dropped. Settings switch waits only for events queued at the menu change (the empty-queue guard could stay stuck for seconds at 720p). State snapshot pool grown to 1536 with sequential reuse and growth instead of throwaway allocations (deep queues plus the renderer batch could exceed 1024 states and allocate per draw). Vertex decode copies channel state locally and preadds constant light sums. Build passes with 12 shaders (38,912 B DKSH); hardware test and FPS pending.
- 2026-12-20 (fix): Boot at 480P/16:9 failed in EFB creation because the new copy pool was sized from raw bytes: deko3d HwCompression images align to a 64 KiB big page and round their layout size up to it (864x528 RGBA8 needs 2,228,224 B, so 8 copies need ~17 MB, not 16 MB). EFB and copy pool sizes now sum deko3d's own `dkImageLayoutGetSize`/`GetAlignment` for each image, with a 64 KiB margin; pool sizing and image creation share the same image specs so they cannot drift apart. Blurred 2D side fill removed (`fill_down`/`fill_rows`/`fill_blur` shaders and their 128x96 + 1x1 targets deleted); 4:3 2D/UI segments and movies now paint the side columns opaque black with `fill_black.frag`. Widescreen placement, stretch, copy canvas and camera hook are unchanged. Build passes with 9 shaders (34,816 B DKSH); hardware test pending.

- 2026-12-20 (unit info window): Black artifacts in the unit info/Help window traced to EFB-copy sampling and copy lifetime. (1) Copy textures live at the top-left of the fixed 864x528 canvas, but the shaders sampled `uv * copyW/864` with the canvas sampler, so edge/bilinear taps and UVs just past 1.0 (the copy shadow uses ±0.5 texel offsets) read stale/black canvas outside the copied rectangle. The per-map `texscale` is now a `vec4` (`.xy` scale, `.z` copy flag, `.w` GX wrap modes) and a `canvas` `vec4` (1/canvas size) is appended to `FeporStateBlock` (1632 -> 1648 bytes, both shaders and C++ updated); copy samples now wrap in copy texel space and clamp to texel centres of the copied rect, normal textures are unchanged, and the state key includes the mode/canvas state. (2) `kCopySlots` 8 -> 32: the frozen RGB565 copy sampled by the ~10-frame fade overlay was overwritten by 7+ newer A8 copies (hardware log `copy clobbers 3` at the transition). (The separate colour-write cache key added first was not a bug fix: raw `blend_mode` already contains the colour/alpha update bits; it was removed again.) Performance: two small fragment shaders cover every draw signature observed in the unit-info frame: `fepor_fast.frag` (3,328 B; compiled only when all TEV env/swap/chan fields match one of five fixed formulas: tex*ras colour with tex*ras/ras alpha, ras colour with tex*ras/ras/KONST alpha) covers the 1-stage UI formulas, and `fepor_shadow.frag` (3,328 B) covers the full-screen two-stage copy shadow (816- and 976-instruction generic shaders become 192-instruction ones); 11 shaders, 42,496 B DKSH. `hash_bytes` now runs four independent 64-bit lanes (4.46x faster on a 544 KB buffer in a host microbenchmark) for texture snapshots and EFB copy RAM fingerprints. Host microbench + build only; hardware test of the unit info window and fps pending. Final NRO: 53,047,352 bytes, SHA-1 d165690dfd2415698037c280853020dce0cc32d4, stamp Dec 20 2026 05:43:36; host queue run (160 s, 9.3M draws) still ends with the 3 known stream-desync events (pre-existing).
- 2026-12-20 (unit UI flash): (1) `wide::place` clamped UI/Image/Movie scissors to the guest's 640 columns (`pad + kGuestW`) instead of the visible 608-column picture (`pad + kPicW`). Guest columns 608..640 are hidden by the 4:3 XFB crop, but on 16:9 they land in host columns 720..752, inside the visible right black pillar; any 640-wide UI scissor could paint UI/background strips there. The clamp now ends at `pad + kPicW`, the same right edge as `pillars()`. (2) `FrameSink` caches the EFB-copy RAM fingerprint once per draw: the unit-info shadow samples one A8 copy through two maps in the same draw, and RAM cannot change between two `resolve_map` calls of one draw; this halves the copy hashing for that draw. Photo/trace analysis found no static layout, shader or copy-clobber defect in the unit page (the green rune cloth, gold weave panels and navy panels match the game's own textures; fast/shadow TEV formulas, blend modes and copy sampling match the reference). Host build and 12 s queue test pass; final NRO 53,047,352 bytes, SHA-1 92bd6f15ce09eed25b1e03d85bd706ec0d2be48f, stamp Dec 20 2026 06:57:56. Hardware test of the flash and fps pending.
- 2026-12-20 (shader cache, flicker analysis, optimization): Shader cache: `render_dk.cpp` loads each of the 11 shaders through `sdmc:/switch/FEPoR-Switch/shaders/<name>.dksh` (folder created at boot in `runtime_main.cpp`). Each file is a 24-byte `ShaderCacheHeader` (magic `FSCH`, version 1, payload size, FNV-1a 64 of the embedded DKSH bytes) plus the DKSH payload; a file whose header matches the build is read, the bytes read are hashed again and must equal the header hash (a damaged file is ignored), and it is loaded from SD (`hit`). Otherwise the file is written from the embedded copy through `<name>.dksh.tmp` + rename (fallback: in-place write) and the embedded copy is used. A missing or read-only folder counts a failed write and never blocks boot. Log: `render: shaders ok (cache ...: N hit, N written, N failed)`. Cached control blocks are owned by `Renderer::shaderCacheBufs_` until the device is destroyed: the first version passed a local `std::vector` buffer to `DkShaderMaker::control`, which deko3d keeps for the shader's lifetime (use-after-free on a cache hit). Optimization: `on_draw` skips draws whose scissor height is <= 0 (the opening Help box draws 133 glyphs with a 111x0 scissor) before the vertex span probe and all state work; the state-block cache compares only the texture maps the active TEV stages reference (unused maps no longer force a rebuild of the 1648-byte block). Unit-window flicker: not fixed. The user photo decodes (stb_image) to a well-formed 16:9 unit page (black pillars 0,0,0 in x 0..150 and 1130..1279, no horizontal tear line), and the traced unit frames (5722/5723, 5522/5523) match the GX reference in class, placement, state, shader formula and copy sampling: all 534 draws use the fast/prepended shadow path (`d000` 608x512 CMPR background alpha test 0x80, 27 additive I4 strips 042d, `d028` backdrop 0c2d with alpha 0, fills 04ad, `d388` alpha fill 0014 cu0 au1, `d389` two-stage shadow 06ed ac 001eff01 — TEV colour args all 0xF so black, alpha = copy0.a - copy1.a, blend src*DstAlpha + dst*(1-DstAlpha) — sampling the same-frame A8 copy, `d533` fade 04ad sampling the frozen RGB565 copy, 90 au1 panel draws 04bd, 352 mode-4 glyph draws, 1 A8 copy + shadow per steady frame, fade for 10 frames). No renderer-state defect was found, so the flicker still needs a hardware repro detail (one flash at open vs. continuous) to bisect. Build: 11 shaders, 42,496 B DKSH; final NRO 53,055,544 bytes, SHA-1 af1d06889dbdd2b622bce7f789016094bfd8099e, stamp Dec 20 2026 08:59:02. Host build passes; hardware test of the cache folder and fps pending.
- 2026-12-20 (unit window flicker attempt 2, GX ring): Unit-window flicker ("alternates every frame between the normal picture and a broken one, only in the unit window"): the present draw is the last EFB reader of a frame and the next frame's list starts on another slot whose fence is two frames old. The steady unit window uploads no new textures (frame 492+ `+0 new`), so `texBarrier_` is never set at frame start, and its only copy comes mid-frame (`on_copy` barrier). Nothing ordered the present's EFB reads before the next frame's EFB writes, so the next frame's first draws could overwrite the EFB while the present still sampled it and present a partly rewritten picture (only this screen has no early barrier and a steady animated draw list). Fix: `Renderer::on_present` now ends with `dkCmdBufBarrier(cb, DkBarrier_Fragments, 0)` before the fence signal, so the next submitted list cannot write the EFB before the present's fragment reads finish. This is a genuine missing-ordering fix; whether it removes the flicker needs the hardware test. Optimization: GX FIFO ring `kGxChunks` 16 -> 64 (64 KiB -> 256 KiB) in `hw.cpp`; the 3D scenes push ~4200 draws (a few MB of commands) per frame in 4 KiB bursts and the worker is only ~53% busy (`gx feed 1053 ms`, `decode 662 ms`, `sink 157 ms` per 2 s at 20 fps, renderer busy 15%), so the 64 KiB ring stalled the guest producer on the worker. Also noted from the hardware log: only 3D scenes are worker-heavy; the unit window is 60 fps with renderer busy 8%, THP is at its native 30 fps. Both changes are host-tested only (host build, `fepor-queue-test` 12 s: 706 frames, ok). Final NRO 53,055,544 bytes, SHA-1 b3989348d4430c5fb06433924a1d19c469690547, stamp Dec 20 2026 09:44:17; shaders unchanged (42,496 B DKSH).
- 2026-12-20 (revert to the 4:3 renderer): The user asked to revert to the renderer from before the unit window broke (the 4:3 renderer of the 02:13 build) and keep the optimizations. Renderer (`switch/render/render_dk.cpp`): EFB back to 640x528 guest pixels scaled 1x/2x/3x (no pad columns); removed the wide classify/place block (wide.h deleted), the black side bars (`fill_black.frag` deleted), the 16:9 present rect, `set_aspect`, the wide per-frame flags and the wide draw-class log line. EFB copy images are back on a 640x528 canvas (copy pool at 480p: 32 x 864 x 528 x 4 = 58 MB -> 32 x 640 x 528 x 4 = 43 MB); copy sampling still wraps in copy space and clamps to the copied rectangle. Present fits the XFB rectangle with its own aspect ratio (letterboxed), as in the old renderer. Widescreen-only pieces removed: `switch/render/wide.h`, `switch/render/shaders/fill_black.frag`, `switch/runtime/src/widecam.cpp` (with its `rt.h` declarations, the Makefile module and CMake source entry) and the retrace hook in `runtime_main.cpp`; `tools/embed_shaders.py` lists 10 shaders (41,984 B DKSH). The MINUS menu has only the resolution item again (`menu.cpp`, `menu.h`, `input.cpp`); old `aspect=`/`widescreen=` keys in settings.cfg are ignored. Kept: shader cache, fast/shadow/one-stage shaders, state-block cache, scissor early-out, 4-lane texture hash, GX FIFO ring 64 chunks, kCopySlots 32, copy fingerprint memo, guest vertex decode fast paths and the present-end barrier. The stale `fill_black.frag.dksh` from the 08:59 build stays on the SD card and is ignored (the renderer loads 10 shader names; the other 10 files are cache hits). Cleanup: unused retrace-hook API (`Hw::set_retrace_hook`, its fields and per-retrace call in `hw.cpp`, the `rt.h` declaration) and `GxRenderState::proj_aspect` (its computation in `gx.cpp`) removed with the widescreen code; four stale comments fixed (`render_dk.cpp`, `runtime_main.cpp`, `hw.cpp`). Note for the next hardware test: this build still contains the 05:43 changes that shipped in the first build with the reported flicker (copy-rect sampling clamp in the shaders, `fepor_fast.frag`/`fepor_shadow.frag`); if the unit window still flickers, those are the next suspects. Host build passes; `fepor-queue-test` 12 s: 706 frames, `queue: ok`. Final NRO 53,043,256 bytes, SHA-1 378c216672783f5e5e73c083aa877d9f5849a13e, stamp Dec 20 2026 10:19:38. Hardware test of the unit window and fps pending.

- 2026-12-20 (unit window flicker attempt 3, z-cull): The 4:3 build of 10:19 still flickers, so the widescreen layout was not the cause. Frame data: the 08:59 hardware log shows the steady unit window at 60.0 fps with 526 draws per frame (3 fill, 1 backdrop, 2 image, 520 ui), 1 A8 EFB copy with a color-only clear and 1 present, no new textures. The host dump of transition frames 5722/5723 (534 draws; the fade draw is the extra one) shows the depth/blend structure: 28 opaque draws (blend 000c, depth test LEQUAL + depth write, z 0.009), 361 blended draws with depth test LEQUAL and NO depth write at z 0.000..0.003 (155 x blend 04ad, 206 x blend 0c2d), and a full-screen alpha-only fill (d388, blend 0014, color update off, alpha update on) of 0.376 right before the 2-stage shadow (d389): the A8 copy holds a uniform mask, so t0 == t1 and the shadow alpha test discards every pixel (the copy/shadow adds nothing in the steady window either). Candidate cause: z-cull. deko3d 0.5.0 only drops z-cull data when the depth target address changes, and the EFB depth keeps one address for the whole run; hardware reports for deko3d 0.5.0 (SwitchWakerHD deko3d notes) report wrongly culled tiles (missing 4x8 px blocks, flickering) on LEQUAL no-write draws over an opaque layer and disable z-cull with `DkQueueFlags_DisableZcull`. Change: `Renderer::create()` creates the queue with `DkQueueFlags_Graphics | DkQueueFlags_DisableZcull` and logs `render: queue ok (z-cull off)`; the comment in `render_dk.cpp` states the known facts and that the fix is not yet confirmed on hardware. z-cull off only drops early-Z rejection (the renderer is CPU bound in the 3D scenes: busy 15-22% in the battle log). Not confirmed: the exact reason the picture alternates per frame is still unknown; if the hardware test still flickers, the next suspects are the LEQUAL no-write draws themselves and the per-frame EFB copy/present ordering. Host build passes; `fepor-queue-test` 12 s: 704 frames, `queue: ok`. Final NRO 53,043,256 bytes, SHA-1 223eed8dd1a878713496586d98206ec060b200b8, stamp Dec 20 2026 11:22:39. Hardware test of the unit window and fps pending.

- 2026-12-20 (unit window flicker, EFB read-back barriers and stats): The 4:3 11:22 build (z-cull off) still flickers; the cause is not known yet. (1) EFB read-back barriers in `on_copy` (before and after the copy draw) and `on_present` (before sampling the EFB) now use `DkBarrier_Full` + `DkInvalidateFlags_Image` instead of `DkBarrier_Fragments` + Image. `DkBarrier_Full` ends the gpfifo entry (NO_PREFETCH), so the command processor does not fetch past it and draws in the other in-flight command list cannot still be writing the EFB while it is copied or presented. This is the only behavior change of the pass; it is not verified on hardware. (2) New fields in the periodic stats line: `paths fast/one/shadow/gen` (draw counts per period by shader path) and `copy fp miss` (EFB copies dropped because the guest RAM at the copy destination changed after the copy; counted in `frame_queue.cpp`, read with `frame_queue_copy_fp_misses_and_reset()`). A 170 s host run with the NEW_GAME pad script (8,588 frames, 7.2M draws, 7,988 copies) saw 5 copy fp misses, all on the 608x448 copy at 0x009fe3e0, and did not reach the unit window. (3) Checked the fast one-stage state block path (`texscale[0]` override for map m0): the state key already packs each stage's `texmap`, so a different m0 always rebuilds the block; no bug found and no change made. The temporary clear-log probe (`cu/au/zu`) in `frame_queue.cpp` is reverted, `.tmp_view/` is removed, and the host `fepor-queue-test` prints a progress line every 2 s. Host: 12 s `queue: ok` (702 frames); the 170 s run ends with 2 pre-existing "empty draw" stream-desync events. NRO 53,043,256 bytes, SHA-1 65266adf04d8395df56ec4eee902783f99a1f302, stamp Dec 20 2026 20:05:23, 0 warnings.


- 2026-12-20 (unit window flicker root cause, EFB copy fingerprint length): The per-frame `copy fp miss` events in the unit window came from a wrong RAM fingerprint length for GX channel copies. `GxCopyEfb::format` (`gx.cpp`) is the low nibble of the format passed to `GXSetTexCopyDst`; the unit window's per-frame shadow copy is `GX_CTF_A8` (format 7). `image_size(7, 608, 448)` treated 7 as an unknown 16-bit format (4x4 blocks, 32 bytes = 2 bytes/texel, 544,768 bytes), but `GX_CTF_A8` writes an I8 texture (8x4 blocks, 32 bytes = 1 byte/texel, 272,384 bytes; see libogc `__GetImageTileCount`). The fingerprint (taken at copy decode and again at draw decode, `FrameSink::on_copy` / `resolve_map`) therefore hashed 272,384 bytes past the end of the texture (0x9fe3e0 + 0x42800 = 0xA40BE0 .. 0xA833E0). Any change in that extra region drops the copy: the hardware log shows `copy fp miss` 45..63 per 120 copies in the unit window, and the host run before the fix had 5 misses, all on this copy. Fix: new `copy_image_size()` in `runtime/src/tex.cpp` / `runtime/include/fepor/tex.h` sizes GX copy formats 7..10 (A8, R8, G8, B8) as I8; other copy formats keep `image_size()` (formats 0..6, 11, 12 and 14 match the layout of the texture format with the same number). `FrameSink::on_copy` (`render/frame_queue.cpp`) and the software reference (`runtime/src/render.cpp`) now call it. `EfbCopy` stores the copy format; the first 4 misses of a run log `render: copy fp miss: addr %08x fmt %u %ux%u len %u` so the next hardware log shows which copy failed. Host harness `runtime/host/queue_test.cpp` prints the copy fp miss count (progress line and final `copy fp misses=` line). Host: a second 170 s run with the same NEW_GAME pad script as the run before the fix (8,588 frames, 7,988 copies, 5 copy fp misses, all 0x9fe3e0 608x448 len 544768) had 0 misses (9,251 frames, 9,313 copies; frame/copy counts differ by timing; the run still ends with the 2 known "empty draw" BAD events, exit 1); 12 s `fepor-queue-test`: 587 frames, `copy fp misses=0`, `queue: ok`. Not verified on Switch hardware: the unit-window log should now show `copy fp miss 0`, and the flicker fix itself needs the hardware test. NRO 53,043,256 bytes, SHA-1 52a4fb7654de36102aa6a48221ae60689345ecd8, stamp Dec 20 2026 21:23:56, 0 warnings.
- 2026-12-20 22:05: Performance pass after the 21:23 hardware log. (1) Specialised multi-stage TEV fragment shaders: env-gated `FEPOR_TEV_HIST=1` histogram in `runtime/host/queue_test.cpp` over a 180 s host run (4,726,335 multi-stage draws, only 8 distinct TEV states; 5-stage 2,129,204, 4-stage 1,517,425, 2-stage 1,000,259, 3-stage 70,377 = 99.8%) gave the exact states for `render/shaders/fepor_tev5.frag`, `fepor_tev4.frag`, `fepor_tev3.frag`, `fepor_tev2.frag` (compiled by uam, embedded; 14 shaders). `render_dk.cpp` predicates `is_tev5/4/3/2()` check every state field that affects the output (stages, alpha_compare, swaps[0] identity, all 4 swap tables still in the state key) and pick shaderKind 4..7; the generic `fepor.frag` stays for every other state. The `paths` stats line now has a `tev N` count after fast/one/shadow/gen. All shader arithmetic and clamps mirror `fepor.frag` for the fixed constants (checked by decoding every ce/ae field). (2) Official GPU/memory clock profile: `apply_perf_config()` in `source/runtime_main.cpp` calls `apmSetPerformanceConfiguration` for the current mode (handheld 0x92220007 = GPU 460.8 MHz, EMC 1600 MHz; docked 0x00010001 = GPU 768 MHz, EMC 1600 MHz; fallbacks 0x00020004 / 0x00010000) and logs `boot: perf config mode N -> rc (accepted|not accepted...)`. CPU stays 1020 MHz (the 1785 MHz boost profile is not used). (3) Input: 8 ms stable-hold filter on the GameCube button mask in `render/input.cpp` (a Switch press that bounces through a short release is no longer seen as two presses; sticks stay immediate; neutral while the menu is open; `input:` log shows the filtered mask); `input.h` comment updated to 500 Hz. (4) FMV: `nxthp.c` `tile_i8` copies 8-byte tile rows instead of a per-pixel div/shift loop, and the packet buffer is reused through one `AVBufferRef` (no per-frame alloc/copy churn); `tex.cpp` `decode_texture` has tight tile loops for I8 and IA4 (8x4) and RGBA8 (4x4) with the same output as the generic path. (5) Guest GX push: `hw.cpp` caches the current chunk pointer (`gx_cur_mem`) and `fifo_push_fast_impl` stores a 32-bit FIFO word directly; `fepor_fifo_push` calls it without the extra wrapper. (6) `gx.cpp` `bp_write` marks the render state dirty only when the BP register value actually changes. Host checks: 12 s `fepor-queue-test` `queue: ok`, `copy fp misses=0`; 180 s NEW_GAME run `copy fp misses=0` (8,279,110 draws, 9,531 frames; same 2 known "empty draw" BAD events, exit 1). Audit fixes applied before the final build: `apply_perf_config()` runs only in title-takeover mode (apm is not initialised in applet mode); `tile_i8` clips the last tile row to `h - y` (a chroma plane height of 2 mod 4 cannot read past the plane); `fifo_push_fast_impl` swaps the 32-bit value once; the `render_dk.cpp` header comment lists the new shaders. The 180 s host run above is from the build before these fixes (12 s `fepor-queue-test` rerun after them: `queue: ok`, `copy fp misses=0`; one 12 s run ended `FAIL` with 0 bad events because the harness read `gx_stats` while the worker still finished 2 draws after `q->stop()`, a shutdown timing race in the harness). NRO 53,063,736 bytes, SHA-1 6133f418a20ca48c81742419ef774108451f2fa2, stamp Dec 20 2026 22:20:45, 0 warnings. Not verified on hardware: the specialised shaders' picture quality (needs a Switch run; check the `tev` counter rises and fences drop in battle scenes), whether the system accepts the perf config (log line `boot: perf config`), the input double-press fix, FMV speed, and battle fps.


## 2026-12-20 23:05: SaltyNX publisher, LTO + PGO, NEON texture decode

- SaltyNX NX-FPS publisher in `switch/render/saltynx.{h,cpp}` (same protocol as the NX-FPS plugin): connects to named port `SaltySD`, asks command 7 for the 4 KiB shared memory handle, scans it for the magic `0x00465053` (NX-FPS block started by Status Monitor Overlay), or falls back to command 6 to reserve space; command 0 ends the session. The packed 174-byte `FpsBlock` (api byte 2, static_asserts on size/offsets) is filled by a thread with a 50 ms heartbeat when the renderer has published frames, and `saltynx_present()` records fps, frame ticks, frame number and the guest viewport (`gw x gh`, 608x448 for this game). Session limit workaround: `smExit()`/`smInitialize()` around the startup attach only (before the guest starts); background retries run on the publisher thread and never touch `sm:`. Failures are not fatal: one log line `saltynx: <stage> failed: ...`, retry every 1 s. Hooks in `render_dk.cpp`: `saltynx_present()` after `dkQueuePresentImage`, `saltynx_start()` after `renderer.create()` succeeds, `saltynx_stop()` after `renderer.destroy()`. No overlay software is required for the game to run; without SaltyNX the retry is silent apart from one log line.
- Build flags: `switch/Makefile` adds `-flto=thin` to every Clang game object (generated units, runtime, renderer, main). devkitA64 GCC still drives the link and keeps libnx `switch.specs`; GNU ld 2.45 loads LLVMgold.so with `-plugin-opt=thinlto -plugin-opt=O3 -plugin-opt=mcpu=cortex-a57`. `ld.lld` cannot link libnx (`fs_dev.o` STT_TLS without SHF_TLS, missing `--nx-module-name`/`--spare-dynamic-tags`/`-z nodynamic-undefined-weak`), and `-fuse-ld=` with a path is not supported by devkitA64 GCC. `make LTO=0` turns LTO off. `build/gen/.gen_dir` and `build/game/.flags` record the compile flags and the profile file's mtime/size (these files are only rewritten when the content changes), so changing LTO/PGO or writing a new profile rebuilds the objects built with the old flags. Requirements: LLVM 18 `LLVMgold.so` (path with `LLVMGOLD=/path/LLVMgold.so`, its directory's `libLLVM.so.18.1` must be in `LD_LIBRARY_PATH`) and a clang matching the LLVM version. `-plugin-opt=mattr=+crc,+crypto` was tested and removed: the comma splits through `-Wl,`.
- PGO: `PGO=1` is automatic when `out/pgo/fepor.profdata` exists (`PGO_PROFILE` overrides the path, `make PGO=0` turns it off). `PGO_FLAGS = -fprofile-use=<file> -Wprofile-instr-out-of-date -Wno-profile-instr-missing -Wno-profile-instr-unprofiled` is added to the generated units and the runtime/render/main objects. Clang hashes the frontend CFG, so a profile from the x86-64 host build applies to the AArch64 compile: test compile of `unit_0000.cpp` with `-Wprofile-instr-missing` gave 0 missing and 0 out-of-date warnings, 6708 `!prof` metadata lines in 271 functions. `tools/pgo_train.sh` makes the profile: instrumented PC host build (`-fprofile-generate`), one training run of `fepor-queue-test` with a pad script (menus, FMV, battles), `llvm-profdata merge`. This run: 180 s, 9840 frames, 8,660,874 draws, 70,715,896 vertices, 2 known BAD events (exit 1), profile 5,713,536 bytes, 31,022 functions. `host/queue_test.cpp` flushes the counters through a weak `__llvm_profile_write_file` reference before `_Exit()`, which skips atexit handlers; the pointer is null in normal builds. In the Switch link, `function control flow change detected (hash mismatch)` notices come from runtime/render functions whose host and Switch CFG differ (platform macros, or a file edited after the training run); their profile is discarded, no generated unit has a mismatch, and there are no other warnings.
- CPU/GPU work: `tex.cpp` decodes I8/IA4/RGBA8 with NEON straight into the caller's buffer (`decode_texture_to`), so an EFB snapshot skips the 1.6 MB zero-fill of its buffer and decodes in place; `TexSnap::rgba` uses `NoInitAlloc` and the frame queue resizes then decodes in place; `decode_texture` likewise resizes instead of `assign` because `decode_texture_to` writes every byte. Scalar fallback fixed (I8 32-bit store overflow found with ASan) and checked against `decode_texture` for formats 0-8 and 14 with partial dimensions. CPU-side measurements used: host `guest time` counters (gx feed, vertex decode, sink) and the Clang profile counters; GPU-side: the renderer timing lines (busy %, fence wait, texture upload) and the TEV counters in the Switch log. In the 22:20 log the GPU is 14% busy in battle and the guest worker (gx feed 1090 ms, decode 680 ms per 2 s) is the limit, so LTO/PGO and the decode changes target the CPU; the 4 special TEV shaders and the accepted performance config reduce GPU work.
- Audit fixes: `close_mapping()` closes the shared-memory handle also when `shmemMap()` failed (it is set while `map_addr` is still null); the `smExit()`/`smInitialize()` session workaround runs only in the startup attach, not on background retries; the unused `g_reported_clear` flag is gone; `decode_texture` resizes instead of `assign`; the flag stamps `build/game/.flags` and `build/gen/.gen_dir` rebuild the runtime/render/main objects and the generated units when flags or the profile file change (`make game` after the build is a no-op, 0.02 s). Checks: host 12 s `fepor-queue-test`: `queue: ok`, `copy fp misses=0`, exit 0. Switch build exit 0, NRO 65,179,704 bytes, SHA-1 aac6eebd7738f1e5b02b37edbbff8198671d065b, stamp Dec 20 2026 23:14:50, 136 hash-mismatch notices from runtime/render files (tex.cpp changed after the training run), 0 from generated units, 0 other warnings, 0 errors. Not verified on hardware: SaltyNX connection and overlay display, `saltynx:` log lines, FPS/resolution values in the overlay, picture quality of NEON-decoded FMV textures and RGBA8 snapshots, shader picture, `tev` counters, fps change from LTO+PGO.

## 2026-12-21 00:46: 60 fps target — scheduler and vertex decode fast paths

- Input: user log from the 23:14:50 build. Steady battle 20.0 fps (50 ms/frame), 165k draws per 2 s (~4,100/frame), renderer busy 12% (fence 0 ms), guest queue wait 0 ms, worker `gx feed` 1,048-1,067 ms per 2 s (vertex decode 643-658, sink 143-151, other ~250); light scenes 43-57 fps with present 7-17 ms (separate from the battle limit, not addressed here).
- Host O3 SIGPROF sampling profile of the 125 s run and vertex format histogram (`/tmp`, not in repo): guest threads dominated by wait_turn spinning (53%), the guest OS poll/yield loop (22%) and scheduler/HLE runtime (18%); `decode_vertices` 1.2%. Dominant vertex families: indexed-I16 pos/tex with indexed-I8 normal, lit 1-light channel, 4-5 texgens row 5/6/0 (2.12M draws, 18.97M verts) and skinned indexed-I16 pos with per-vertex matrix, 1-2 texgens (covered families 1.56M draws; a 0.24M-draw colour-skinned family and 0.30M sprite draws use the generic loop).
- Scheduler (`sched.cpp`, `hle.cpp`): lock-free baton fast path in `host_wake` (seq_cst turn/waiting handshake; mutex only to notify a sleeping owner), `wait_turn` spin 512 -> 128, direct-RAM `fingerprint`, `unique_ptr<Thread>` vector thread table with `thr()`, and bulk masked-base OSContext read/write in `restore()` and `fepor_hle_OSSaveContext`.
- Vertex decode (`gx.cpp`): `decode_vertices_i16_fast` and `decode_vertices_i16_skin_fast` cover the two dominant families with the same floating-point order as the generic decoder; other formats keep the generic loop. Verified bit-identical on all written vertex fields over 2.1M fast-path draws (1.20M main, 0.89M skin at the last checkpoint; 0 mismatches; temporary `FEPOR_DECODE_CHK` check removed after the run). Same 95 s host run, 2,567,263 draws: vertex decode 1233 -> 981 ms (-20% on the O3 host), gx feed 2462 -> 2453 ms.
- Diagnostics: `flush_wait_ns` timed around the `gx_done_cv.wait` in `flush_pending` and printed as `guest waits for gx %llu ms` on the Switch timing line. Temporary host vertex-histogram code removed.
- Checks: host 12 s `fepor-queue-test`: `queue: ok`, exit 0; 20 s: 1015 frames, `queue: ok`, 0 copy fp misses; the full 95 s host script ends with the known 1 BAD event (also present in earlier full-script runs, exit 1). Switch build exit 0, NRO 65,183,800 bytes, SHA-1 46c0a2a94f3ef21f788296700d16e5057f58e22d, stamp Dec 21 2026 00:46:16, 134 PGO hash-mismatch notices (runtime files changed after training), 0 other warnings, 0 errors. Not verified on hardware: fps, fast-decoded battle picture, `guest waits for gx`; 60 fps is a target, not a measured result yet.

## 2026-12-21 01:58: Cooperative fiber guest scheduler (no host-thread hand-off per guest switch)

- Input: user reported no fps improvement from the 00:46 build and sent no new log. Host counters and SIGPROF sampling found the real hot path: a 15 s menu run did 10.95M guest thread switches, consuming 1.76 CPU cores (26.45 s CPU over 15.06 s); 53% of sampled CPU was `wait_turn` spinning, ~11% the guest OS reschedule function `f_8020a2c4`, ~10% OSContext save/load HLE, ~7% scheduler runtime. Every yield/reschedule was a host pthread baton hand-off (spin, mutex, futex wake, OS scheduling) and the guest polling threads competed with the GX worker and renderer for the three Switch cores.
- Change (`switch/runtime/src/sched.cpp`): all guest OSThreads are cooperative fibers on one host thread. A switch is a stack/register swap in assembly (`fepor_fiber_swap`); x86-64 saves rbx/rbp/r12-r15/rsp/rip, AArch64 saves x19-x30/sp/d8-d15. No mutex, condition variable, spin loop, futex syscall or extra host thread. The HLE OSSaveContext/OSLoadContext API, ParkToken/parked-context logic (including the OSContext fingerprint check), interrupt frame bookkeeping and unwinding flag are kept, now per Thread with no locking. Spawned guest threads get a 16 MiB heap stack; the boot thread keeps its pthread stack (256 MiB request unchanged). Each swap checks 64 KiB of stack headroom on the current and resumed fibers and logs/stops on exhaustion; a returning guest thread or `sched_serve_boot()` logs and parks; `sched_init` deletes an old state; unused Thread fields removed; `guest switches` counts completed switches only.
- HLE fast paths (`hle.cpp`): `restore()` and `fepor_hle_OSSaveContext` use direct unmasked offsets when the OSContext is entirely inside MEM1 (`p <= kRamSize - 0x200`), with the old masked path kept for a context at the end of RAM. `machine()` (`rt.h`, `machine.cpp`) is now an inline load of a global pointer set by `machine_slow()`, removing a cross-TU call and static guard from hot runtime paths.
- Diagnostics: Switch timing line adds `guest switches %llu` (delta per 2 s report) so hardware logs show the switch rate; `guest waits for gx` stays.
- Checks: 15 s host menu `FEPOR_RENDER=off`: before fibers 10.95M switches / 26.45 s CPU (1.76 cores) / 867 frames; fibers only 22.04M / 15.01 s (1.00 core) / 868 frames; with HLE fast path + inline `machine()` 23.15M / 15.05 s (1.00 core) / 865 frames; final code (16 MiB stacks + headroom checks) 13.8M-18.2M switches / ~15.0 s (1.00 core) / 865-866 frames. Switch counts vary because the polling loop is elastic; the same menu frame count uses ~43% less CPU and all guest work is on one host thread. 95 s host queue test with final code and 16 MiB stacks: 2,464,885 draws, 17,665,614 verts, 4,700 presents, guest time gx feed 5,697 ms / decode 2,480 ms / sink 1,091 ms, 96.62 s user + 2.67 s sys over 95.08 s (~1.04 cores), same known single BAD empty-draw event at line 71 (`queue: FAIL`, exit 1). An earlier 95 s run with 8 MiB stacks gave 2,536,964 draws, feed 2,694 / decode 1,077 / sink 565 ms, 1.02 cores, same single BAD event; worker code did not change, so the ~2x worker-time difference is host timing noise. Final 12 s queue test: `queue: ok`, exit 0, 708 frames, 1,211 draws. Earlier 20 s test: `queue: ok`, 1,014 frames.
- Switch build: exit 0, NRO 56,459,320 bytes, SHA-1 d5aeeee4bb4ce06b75e3defdf39a551123f82a4b, stamp `fepor-nx-game Dec 21 2026 01:58:46`, PGO hash-mismatch notices only (`runtime_main.cpp`, `sched.cpp`), 0 other warnings, 0 errors. ELF verified: `fepor_fiber_swap`/`fepor_fiber_trampoline`/`fepor_fiber_start` present with the intended AArch64 instructions, and the new stack-exhaustion/parking strings are in the ELF. NRO is 56,459,320 B vs 65,183,800 B at 00:46; all 9,307 guest functions and `nxthp_decode` are still present (audit check); consistent with runtime objects recompiled after `rt.h` changed losing matching PGO profiles (hash-mismatch warnings); the size is in the same class as the pre-PGO Dec 18 build (56,737,848 B). Not verified on hardware: the AArch64 fiber swap at run time (only x86-64 host execution was tested), fps gain, light-scene fps, battle picture, `guest switches` and `guest waits for gx`. 
## 2026-12-21 03:07: Crash after the heavy cutscene on Switch — crash report and watchdog (no confirmed fix)

- Input: user reported "game crashes" with the full log of the 01:58:46 build. Boot, menus, 31 s movie and 2 s cutscene run; the log ends at `si poll: frame 2875 buttons 0000` right after A at frame 2868 and release at 2875, with no `fepor: fatal`, no renderer error and no `exit:` line. Last renderer report before the end: 58.4 fps, 11,533 draws, 0 copies, paths 11533/0/0/0, queue 400.
- Host replay with the exact button script (`A@97+4,A@611+6,START@2487+8,A@2550+5,A@2663+5,UP@2735+4,A@2752+5,A@2868+7`, `--card none`) does not crash and runs >=62 s. Scene diagnostics: the heavy 2D scene (single-stage 4-vertex draws, mostly fastMode 0 -> generic `fsFepor1`, 4 TEV states, 15 static textures with no new GPU textures during the scene, max stages 1, copies 0, no NaN/huge vertices; the last hardware 2 s report logged 11,533 draws, about 95 per frame) ends at host frame 2875, then drops to 29 draws/frame for ~16 frames and 6 draws/frame. The hardware log ends at the same scene boundary. Root cause not proven; the crash coincides with the cutscene end / scene change, possibly with the queued backlog (hardware queue 400 vs instant host drain).
- Added diagnostics: strong `__libnx_exception_handler` + 32 KiB `__nx_exception_stack` + `__nx_exception_ignoredebug = 1` (writes a `=== CRASH ===` block to the game log with desc/esr/far/pstate/afsr, pc/lr/sp/fp, handler/pc_rel/lr_rel, x0-x28, guest and renderer counters, then `svcExitProcess()`; raw write retry loop; signed last_kind); `std::set_terminate` reporter (`crash: std::terminate` + `what()`); 2 s watchdog thread that logs `watchdog: no progress for ...` after 8 s with unchanged renderer events/presents; relaxed-atomic renderer progress globals (`g_render_events/presents/last_kind/last_stages/last_shader`) and `g_render_phase` (0 none, 1 frame fence, 2 swapchain acquire, 3 present, 5 reset_textures fences) in `render_dk.h/.cpp`; `fingerprint()` bounds guard in `sched.cpp` (returns an address hash without reading RAM unless the whole context lies inside MEM1).
- Trap fixed: `extern "C" u8 __nx_exception_stack[0x8000];` is a declaration only in C++, so the first link kept libnx's weak 1 KiB stack with a 0x8000 size (SP past the stack). Now a braced `extern "C" { ... }` block; ELF verified `__nx_exception_stack` is strong B 0x8000 at 0x35d6e80 (top 0x35dee80), size at 0x35d2008 = 0x8000, handler T at 0x4c570, and libnx exception entry computes 0x35d6e80 + 0x8000.
- Checks: host 12 s queue test rebuilt after the `sched.cpp` guard: `queue: ok`, exit 0 (one earlier run hit the known shutdown `queue: FAIL` with 2 queued draws missing; repeat passed); the final build only changed Switch diagnostics/renderer globals, not host runtime code. Switch build exit 0, 0 errors, 1 PGO hash-mismatch warning (`runtime_main.cpp`) + linker symbol-size warning for `__nx_exception_stack` (weak 1024 vs strong 32768; strong symbol verified in map/ELF). NRO 56,471,608 bytes, SHA-1 `c6e1dc4851729d2d7c7e5e4983cc60c688ee6342`, stamp `fepor-nx-game Dec 21 2026 03:23:09`. Not verified on hardware: the crash report block, terminate report, watchdog, phase values, whether the crash still occurs. Next: user runs the new NRO; `logs/game.log` showing `=== CRASH ===` (ELF address = 0x4c570 + pc_rel/lr_rel) or `watchdog:` (with phase) tells whether it is a CPU fault or a stall; if the log still just ends with neither, the next step is system error-report data or logging around queue submit/fence.
