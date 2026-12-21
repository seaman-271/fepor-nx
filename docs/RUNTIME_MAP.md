# fepor-recomp source map for the Switch port

Upstream: `fepor-recomp` 0.3.5, commit `a95fa20f4b5bc9f940b438731de314ff0563d3cd`
(GPL-2.0-or-later). A clone for reading is in `reference/fepor-recomp/`.
Line counts are `src` lines only.

## Runs on the PC, unchanged

| fepor-recomp | lines | role | Switch port use |
| --- | ---: | --- | --- |
| `crates/core` (`dol.rs`, `analysis.rs`, `version.rs`, `image.rs`, `disc.rs`, `config.rs`, ...) | 11,599 | disc readers (ISO/GCM, RVZ, GCZ), DOL/FST parsing, function/jump-table analysis, version table | run on PC to analyse the disc and identify `GFEE01` (`main.dol` SHA-1 `9d00d7d407750b82cb1cfccc56f8aa8a89cc8851`) |
| `crates/ppc-lift` (`ins.rs`, `emit.rs`, `lib.rs`) | 1,438 | Gekko → C++ lifter: one `void f_XXXXXXXX(Context&)` per guest function, jump-table `switch`, `[[clang::musttail]]` tail calls, `.init` HLE hooks | `fepor-recomp generate` produces `unit_NNNN.cpp`, `functions.h`, `dispatch.cpp`; those are the Switch build's input |
| `crates/cli` | 1,140 | `extract`, `analyze`, `generate`, `prepare`, `run`, `ls`, `disasm`, `find`, card tools, text tools | PC reference runs, analysis and code generation |

Useful PC commands (after `cargo build --release -p fepor-recomp -p fepor-game`):

```sh
fepor-recomp --game <disc> --output out generate            # C++ for the whole DOL -> out/generated
make -C switch gen-check                                    # compile the units for AArch64
fepor-recomp --game <disc> --output out/ref prepare --cpp   # generate + build the PC C++ backend
fepor-recomp --game <disc> --output out/ref run             # run the PC game
```

`generate` also writes a CMake project that links fepor-recomp's small C++
`runtime/` directory (`ppc.h`, `dispatch.h`, `fp.cpp`, `guest_shim.cpp`, and a
`runtime.cpp` test double for the `fepor_*` ABI). The game runtime itself is
Rust. The Switch build ignores that CMake project and compiles the generated
units against `switch/include` and its own runtime.

## Must be written again in C++ for the Switch

The runtime is Rust in fepor-recomp. Only the `fepor_*` C ABI is shared; what
the generated code expects from it is in `switch/include/fepor/ppc.h`.

The Switch plan column names the files written in `switch/runtime/` (P2 first
slice, PC-tested) unless noted as P3.

| fepor-recomp module | lines | what it does | Switch plan |
| --- | ---: | --- | --- |
| `runtime/src/abi.rs` | — | `fepor_lookup`, `fepor_poll`, `fepor_hw_read/write`, `fepor_mftb/mfdec/mtdec`, `fepor_lc_dma`, `fepor_rfi`, `fepor_syscall`, traps, fatal | `switch/runtime/src/abi.cpp`: same C ABI; dispatch table from generated `dispatch.cpp` |
| `runtime/src/machine.rs`, `context.rs`, `boot.rs` | — | 24 MiB MEM1 big-endian buffer, 16 MiB ARAM, locked cache, DOL load, IPL/apploader environment | `machine.cpp`, `boot.cpp`; portable, host-testable |
| `runtime/src/hw.rs` | 837 | hardware registers at `0xCC000000`: VI, PI, MI, DSP, AI, SI, EXI, DI, GX write-gather pipe, locked cache | `hw.cpp`: same register map; GX FIFO bytes go to `gx.cpp` (counting sink in P2, decoder in P3) |
| `runtime/src/sched.rs`, `intr.rs` | 526+ | one host thread per guest `OSThread`, baton so only one runs; external interrupts at safe points (`fepor_poll`, function entry); decrementer; unwinding via `fepor::Unwind` | `sched.cpp`, `intr.cpp` with pthreads + the same baton and unwind rules |
| `runtime/src/hle.rs` | 330 | the only two lifter-level hooks: `OSSaveContext`, `OSLoadContext` (addresses per version in `crates/core/data/GFEE01.toml`: `0x802059f8`, `0x80205a78`), plus CPU SPR carry-over between threads | `hle.cpp`; implement `fepor_hle_OSSaveContext` / `fepor_hle_OSLoadContext` |
| `runtime/src/di.rs` | 166 | Disc Interface (`0xCC006000`): inquiry, read, seek, status/interrupt; answers from the disc image | `di.cpp`; read an `.iso`/`.gcm` from SD first, RVZ/GCZ later |
| `runtime/src/exi.rs`, `card.rs` | 333+399 | EXI channels: IPL ROM (RTC, SRAM), memory card command protocol on a Dolphin-compatible raw card image | `exi.cpp`, `card.cpp`; saves as `.raw` in `saves/` |
| `runtime/src/si.rs` | 530 | Serial Interface (`0xCC006400`): one controller, automatic polling, `SIC0INBUF`; pad state fed by the front end | `si.cpp`; libnx HID pads feed the virtual pad |
| `runtime/src/dsp.rs`, `ax.rs`, `ai.rs` | 475+1261+105 | DSP mailbox and ARAM DMA; HLE of the AX audio microcode (voices, mixing, aux sends; Dolphin-compatible arithmetic, regenerated resampler tables); AI sample counter/interrupts | `dsp.cpp`, `ax.cpp`, `ai.cpp`; output through libnx `audout` (48 kHz stereo) |
| `runtime/src/clock.rs` | — | guest clock, time base, retrace, audio DMA and sample counter on one time base | `clock.cpp`; fixed 1x speed at first |
| `runtime/src/state.rs`, `patch.rs`, `cheats.rs`, `watch.rs`, `trace.rs` | — | save states/rewind, memory patches, cheats, memory watcher, trace | not in the first version; keep a small trace hook and a buffered log |
| `crates/gx` (`parser.rs`, `xf.rs`, `vertex.rs`, `texture.rs`, `state.rs`, `bp.rs`, `cp.rs`, `tev.rs`) | 2,214 | LLE of the GX FIFO: CP/XF/BP registers, display lists, CPU vertex transform + lighting + texgen, CPU texture decode (I4/I8/IA4/IA8/RGB565/RGB5A3/RGBA8/C4/C8/C14X2/CMPR, TLUT), TEV state, WGSL TEV shader generation | `switch/runtime/src/gx.cpp` (P3 first slice): full decoder port of parser/cp/bp/state/xf/vertex (display lists, TLUT loads, vertex transform, lighting, texgen, render states); `switch/runtime/src/tex.cpp`: CPU texture decode (shared); `switch/runtime/src/render.cpp`: TEV evaluation of `tev.rs` in the PC software renderer; `switch/runtime/src/tev_glsl.cpp` (+ `include/fepor/tev_glsl.h`): TEV -> GLSL 460 for `uam` (stage structure, swaps, KONST selectors, alpha test, compare modes; validated offline with `tools/tev-check.sh`) |
| `crates/video` | 7,098 | wgpu backend: 640x528 EFB RGBA8 + Depth32F, draws, EFB copies keyed by destination address, XFB present, movie plane detection and yadif deinterlacing (ADR 0099, on by default), wide mode, FSR, filters, frame dumps | `switch/runtime/src/render.cpp`: PC CPU software renderer (P3 first slice: clipping, depth, culling, blending, alpha test, TEV, textures, EFB copies, PPM dumps); `switch/render/frame_queue.cpp` (guest thread: events + texture snapshots), `switch/render/render_dk.cpp` (deko3d: EFB, generic TEV shader, copies, present, 2 frame slots), `switch/render/shaders/` (uam DKSH, embedded); no movie deinterlacing yet; wide mode, FSR and filters later |
| `crates/audio`, `crates/input` | 345+3,369 | SDL3 audio stream, keyboard/gamepad mapping and profiles | libnx `audout` ring buffer; libnx HID with a fixed GameCube-like mapping, then remapping |
| `crates/overlay`, `crates/gui`, `crates/game` | 8,888+710+1,147 | winit/egui overlay, launcher GUI, game main | no equivalent at first; `switch/source/main.cpp` is the bring-up shell; `switch/source/runtime_main.cpp` runs the game (SD paths, log, guest thread, renderer) |

## Behavior references worth keeping

- `tools/regress.py`, `tools/compare-frames.py`: scripted pad play-throughs and
  frame comparison against Dolphin. The PC C++ build is the specification for
  the Switch runtime.
- `FEPOR_DUMP_FRAMES`, `FEPOR_TRACE` (`hw`, `calls`, `irq` in
  `runtime/src/trace.rs`; `gx`, `gxdraw`, `gxstats`, `wide`, `interp`, `pipe`
  and others in `crates/gx` and `crates/video`), `FEPOR_PAD_REPLAY`,
  `FEPOR_PAD_RECORD`, `FEPOR_HEADLESS=1`, `FEPOR_NO_VIDEO=1`: traces and frame
  dumps used to make the Switch runtime match the PC one.
- `docs/adr/` in fepor-recomp: 49 short design records (ADR 0001-0099: GX
  details, HLE/LLE split, scheduler, interrupts, US version, EFB peek, movie
  deinterlacing, texture cache cap).
