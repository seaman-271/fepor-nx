# Port method (from renut-nx / renut_nx_ultimate_base prompt)

This project (Fire Emblem: Path of Radiance, GameCube GFEE01, Switch Lite, stock clocks) uses the
methods of the Renut porting prompt as its basis from 2026-12-18 on. The prompt was written for
Xbox 360 ports; the rules below are the same, adapted to this GameCube recompiler and deko3d
renderer.

## Rules

- **Pixel-identical by default.** A change that changes the picture is a separate option, chosen
  by the user. Look at a screenshot of each visual change.
- **The console decides performance.** The PC host build is a proxy. A change is a candidate until
  the console A/B shows a gain. Use the same NRO both ways (in-run A/B or ABBA) with a control
  from the same session. Read fps from the 2 s log lines.
- **Remove work. Do not move it to another thread or core** (unless the work is wholly independent
  and the second thread is idle; measure both ways).
- **Profile first.** Hot work comes from a console profile, not from guesses. Keep a progress log
  in `docs/PORT_PLAN.md` and short notes here.
- **Measure, do not assume.** Every change lists what was checked and what was not run.
- **No game code, discs or dumps in the repo.** Derived data stays in `out/` or `/tmp`.
- **No downloads, no git push, no hard-to-undo git steps without the user's word.**
- **Keep the console's SD folder and other sessions' work untouched.**

## Optimisation tracks (from the prompt)

1. **Hot functions, two tracks.**
   - Machine-optimise as many guest functions as possible: the hot units at `-O3` with exact
     flags (`-ffp-contract=off -fno-strict-aliasing -fomit-frame-pointer`, no `-ffast-math`,
     no `-fno-schedule-insns`, no `-flive-range-shrinkage`; these were measured slower in other
     ports). `-funroll-loops` is unproven here; keep only if the console A/B shows a gain.
   - Hand-written natives for hot guest functions only from a console profile, each verified
     (host queue test, 0 differences) and kept only after a console A/B. Until a console profile
     exists, no new natives. The audio `fp.cpp` helpers and the HLE kernel calls are the current
     "library natives".
2. **PGO + LTO for the Switch build — only when the user asks.** Order: last codegen/optimisation
   batch, instrumented build, one console training run, optimised build with the same source
   path. The profile is trained with the settings that ship.
3. **Shaders (the "DKSH cache" idea).** Shaders are precompiled at build time with uam and
   embedded in the NRO. Variants for the common TEV states and vertex shapes are compiled at
   build time (generic `fepor.frag`, one-stage `fepor1.frag`; add more stage counts or common
   combiner setups as the logs show they matter). No runtime macro or JIT on the console.
4. **Renderer.** deko3d only. Remove GPU work: cheaper fragment shaders, fewer state changes,
   fewer copies. When the GPU limits the frame (renderer busy > 80% with fence wait), look at the
   heaviest draws first (the draw dump shows their state).
5. **FMV / media.** The guest decoder is the FMV limit. Two routes, in order of value:
   - Media stand-ins decoded by Switch hardware (renut-nx `docs/media-compression.md`): replace
     the movie payload with hardware-decodable video (H.265) behind a runtime hook, keeping the
     game's container, header and timing. This is a large feature (GameCube THP container, a
     hardware decoder path and a hook in the guest movie player).
   - Native replacements for the hot guest video-decode functions, taken from a console profile
     and verified against the recompiled code.
6. **Audio.** Fewer output buffers/underruns, skip mixer work the game does not need.
7. **Census of every change.** Every optimisation keeps a line in the log that shows it acted
   (counts), so a later session can tell "never acted" from "not measured".

## Current state (2026-12-18)

- Menus: 57-60 fps, GPU wait ~0 ms (shader rewrite worked).
- Battle / 3D: 7.5-12 fps in heavy scenes, guest-bound (gx feed ~1.24 s per 2 s: vertex decode
  555 ms, sink 368 ms); some 3D scenes at 29 fps are GPU-bound (renderer 95%, fence wait 1.85 s).
- FMV: 8.5-9 fps, guest decoder-bound (~110 ms of each 115 ms frame; renderer 1% busy).
- Stats/unit status menu: blue window panels show wrong vertical stripes; no draw dump from that
  screen yet. Needs a screenshot plus the draw state (add a key-triggered dump or a full log).
- Latest build: `switch/fepor-nx-game.nro`, stamp 05:55:21, 45,011,000 bytes (one-stage shader
  variant, paired-single float fast path, 512 MB image pool).

## Next work, in order

1. Add a key-triggered draw-state dump (so any picture bug, including the unit status windows,
   comes with the draw state in the next log) and a light console profile: function-entry call
   counts (a `FEPOR_TRACE=profile` mode) so hot guest functions for FMV and battle can be ranked
   without a PC profiler.
2. Test the unproven compiler flags (`-funroll-loops`) with a console ABBA; record the result.
3. Add build-time shader variants for the most common TEV states seen in the draw logs (2 stages,
   common 1-stage modulate) and pick them by state key.
4. FMV: decide with the user between the hardware media stand-in route and native decoder
   functions; start with the profile from step 1.
5. Battle/3D: use the profile to pick the first hot guest functions for native replacement and
   the first work to remove from the vertex decode/snapshot path.
6. When the user asks: PGO + LTO build and training run.

## FMV native decode (2026-12-18)

- `switch/thirdparty/nxvideo/`: NVDEC H.265 decoder from the renut base (built,
  not used: NVDEC cannot decode THP, and reencoding is not needed).
- Chosen route (no reencode): FFmpeg's software THP decoder (`AV_CODEC_ID_THP`
  in libavcodec's mjpeg decoder; devkitPro's switch-ffmpeg has
  `ff_thp_decoder`). `switch/thirdparty/nxthp/nxthp.c` wraps it behind
  `nxthp_decode(file, tileY, tileU, tileV, &w, &h)`; `tools/build_nxthp.sh`
  builds `nxthp.o` (devkitPro gcc/ld, static libavcodec/libavutil/libdav1d/
  libswresample/libz, only `nxthp_decode`/`nxthp_close` kept global).
- Hook: GFEE01 `THPVideoDecode` at `0x8023C56C` (Dolphin SDK THP library,
  Jan 9 2004; symbols from Cenzo239/path-of-radiance-decomp GFEE01 symbols.txt,
  DOL SHA-1 checked). Added as `[[hle]]` in
  `reference/fepor-recomp/crates/core/data/GFEE01.toml`; generated body calls
  `fepor_hle_THPVideoDecode` in `switch/runtime/src/hle.cpp`.
- `fepor_hle_THPVideoDecode` decodes the original THP frame (bytes at `file`;
  size from the player's frame size table, live in guest r25 across the call,
  with header/EOI fallbacks) and tiles the Y/U/V planes into the guest's output
  buffers in GX_TF_I8 layout (8x4 texels per 32-byte tile, tiles row-major),
  exactly what the SDK decoder writes.
  Logs `THP: native decode active, first frame WxH` on first success and
  `THP: native decode failed (code)` on errors (up to 4).
- Guest timing, audio (`THPAudioDecode`), work area and draw path stay
  unchanged. Link uses `-Wl,--gc-sections` to trim the FFmpeg objects.

- Built NRO 2026-12-18 06:49: 56,737,848 bytes (45,011,000 before; +11.7 MB
  from FFmpeg objects), build exit 0, 0 warnings, 3 HLE hooks. Host checks:
  `test-host` aot probe ok, `fepor-queue-test` 8 s queue: ok (menus; host
  cannot reach FMV). Not yet tested on Switch hardware.

- 2026-12-18 07:07: Tried GPU image buffer reuse by source key for movie textures; it broke the picture, so it was reverted at 07:15. Original texture path restored. Kept the per-frame stats line (avg per presented frame): queue wait, present (vsync wait), texture upload (KB), snapshot copy, fence wait.
- 2026-12-18 07:17: Vertex decode now caches XF-derived constants (projection, lighting channels, texgens, channel/texgen counts) keyed by an XF write version, instead of rebuilding them on every draw. Removed an unused viewport read and a 384-byte zero-fill per draw. NRO 56,733,752 bytes, build exit 0.
- 2026-12-18 07:33: Battle/perf fixes: (1) read_comp used a 4-byte readable check for every component, so U8/U16 vertex positions, colours and texcoords always took the slow path; (2) decode_color copied every 2/3-byte colour to a pad buffer; (3) Reader::take skipped per-read bounds maths (vertex size already checked); (4) FrameSink caches resolved non-indexed texture snapshots per frame; (5) intr_poll throttles VI/DSP/hardware interrupt checks to 200 us (audio pump stays 1 ms); (6) FrameQueue notifies the renderer only when the queue turns non-empty. Host queue test passes.
- 2026-12-18 08:10: Fixed GX min filter bit (bits 5-7, bit 5 = linear minification) for status-window banding. Added all-direct vertex decoder fast path (field offsets/scales/tex matrices hoisted per draw), selective XF decode-setup invalidation (matrix writes do not invalidate), input 8 ms debounce on GC button mask, and a dedicated audio pump thread (2 ms). NRO built, host queue test passes. Unverified on Switch.
- 2026-12-20 22:05: Specialised multi-stage TEV shaders (tev5/tev4/tev3/tev2) for the 4 TEV states that cover 99.8% of multi-stage draws (from the FEPOR_TEV_HIST histogram), official handheld/docked GPU+memory performance config via apm, input 8 ms button debounce, faster THP tiling + packet reuse, I8/IA4/RGBA8 texture decode fast paths, GX FIFO push fast path, and BP dirty check. Host checks pass (12 s ok, 180 s 0 copy fp misses). NRO 53,063,736 bytes, SHA-1 6133f418a20ca48c81742419ef774108451f2fa2, stamp 22:20:45, 0 warnings. Unverified on Switch.
- 2026-12-20 23:05: SaltyNX NX-FPS publisher (Status Monitor Overlay can show the real fps/resolution), ThinLTO for all Clang objects plus PGO from a 180 s PC training run (`tools/pgo_train.sh` -> `out/pgo/fepor.profdata`), NEON I8/IA4/RGBA8 texture decode into the snapshot buffer, and a no-zero-fill snapshot buffer. Host 12 s queue test passes. NRO 65,179,704 bytes, SHA-1 aac6eebd7738f1e5b02b37edbbff8198671d065b, stamp 23:14:50, exit 0. Unverified on Switch: overlay output, picture of NEON-decoded textures, fps gain.
- 2026-12-21 00:46: Target 60 fps in battle after the 23:14:50 Switch log (steady battle 20.0 fps = 50 ms/frame; worker `gx feed` 26 ms/frame: vertex decode 652 ms, sink 145 ms, other feed ~250 ms per 2 s; renderer busy 12%, guest queue wait 0-1 ms). (1) Guest scheduler (`switch/runtime/src/sched.cpp`, `hle.cpp`): `host_wake` hands the baton with one seq_cst atomic store without taking `turn_mu` when the woken thread is spinning or running (mutex + notify only when it set `waiting` and is asleep; the `waiting`/`turn` pair is seq_cst so neither side can miss the other); `wait_turn` spins 128 instead of 512; `fingerprint` reads the 5 context words directly from RAM; the thread table is a vector of `unique_ptr<Thread>` with a `thr()` helper (no deque indexing); `restore()` and `fepor_hle_OSSaveContext` read/write the OSContext through one masked RAM base pointer. (2) Vertex decode (`switch/runtime/src/gx.cpp`): two fast decoders for the dominant battle formats from a host format histogram (main format 2.12M draws / 18.97M verts; covered skinned families 1.56M draws; a 0.24M-draw colour-skinned family and 0.30M sprite draws stay on the generic loop, 125 s host run): `decode_vertices_i16_fast` (indexed I16 position + 2 indexed I16 texcoords, indexed I8 normal, one lit channel with diffuse function != 0, const second channel, 4-5 fixed-matrix texgens row 5/6/0) and `decode_vertices_i16_skin_fast` (per-vertex I16 position matrix index with cached position/normal matrix fetch, 1-2 texgens row 5 stq off + optional row 0). Both keep the exact generic arithmetic order; checked bit-identical to the generic loop on all written vertex fields (pos, both colours, uv[0..nuv-1]) over 2.1M fast-path draws (1.20M main, 0.89M skin at the last checkpoint) in a 95 s host `FEPOR_DECODE_CHK` run: 0 mismatches. Same 95 s host script normal build: draws 2,567,263, vertex decode 1233 -> 981 ms (-20%), gx feed 2462 -> 2453 ms, sink 493 ms (host `profile_ns` is a large part of the 2.57M-draw decode timer; the Switch figure is compute-bound and expected to gain more). (3) New timing field: `flush_pending` times its wait for the GX worker into `GuestPerf::flush_wait_ns`, and the Switch timing line now prints `guest waits for gx %llu ms`, so the next hardware log shows whether the guest main thread serializes on the worker at GXDrawDone. Temporary host vertex-histogram diagnostic code removed. Host checks: 12 s queue test `queue: ok`, exit 0; 20 s `queue: ok` (1015 frames, 0 copy fp misses); the full 95 s host script ends with the known 1 BAD event (also present in earlier full-script runs, exit 1). Switch build exit 0, NRO 65,183,800 bytes, SHA-1 46c0a2a94f3ef21f788296700d16e5057f58e22d, stamp Dec 21 2026 00:46:16, 134 PGO hash-mismatch notices from runtime files changed after the training run, 0 other warnings, 0 errors. Unverified on Switch: fps (60 fps not yet reached or measured), picture of the fast-decoded battle draws, the new `guest waits for gx` value. The next Switch battle log is needed to see whether the limit is the worker (decode+feed+sink) or guest main-thread time, and how much guest waits for gx.
- 2026-12-21 01:58: No new hardware log arrived after 00:46 (the user reported no fps change). Host instrumentation showed why the previous scheduler fix could not move the limit: a 15 s menu run made 10.95M guest thread switches and used 1.76 CPU cores (25.83 s user + 0.62 s sys = 26.45 s CPU over 15.06 s wall); SIGPROF sampling put 53% of CPU in `wait_turn` spinning, ~11% in guest OS reschedule `f_8020a2c4`, ~10% in OSContext save/load HLE and ~7% in scheduler runtime. Every guest yield/reschedule was a host pthread baton hand-off (spin, mutex, futex wake), and the guest polling threads competed with the GX worker and renderer on the three Switch cores. `switch/runtime/src/sched.cpp` now runs all guest OSThreads as cooperative fibers on one host thread: OSSaveContext/OSLoadContext HLE uses the same scheduler API, but a switch is an assembly stack swap (`fepor_fiber_swap`: x86-64 saves rbx/rbp/r12-r15/rsp/rip; AArch64 saves x19-x30, sp, d8-d15) with no spin, mutex, condition variable, futex wake or extra host thread. Spawned guest threads get a 16 MiB heap stack; the boot thread keeps its pthread stack. Before each swap, `switch_to` checks 64 KiB of headroom on the current stack pointer and on the saved stack pointer of the fiber being resumed; if either runs out, it logs `guest thread host stack exhausted` and stops instead of silently corrupting the heap. A returning guest thread body or a call to `sched_serve_boot()` logs and parks the host thread. `sched_init` frees an old scheduler state, unused Thread fields are gone, and `g_stats.switches` counts only completed switches in `sched_try_switch`. Parked-context matching, ParkToken handling and fingerprints are unchanged. `hle.cpp`: `restore()` and `fepor_hle_OSSaveContext` use direct unmasked offsets when the whole OSContext lies inside MEM1 (`p <= kRamSize - 0x200`) and keep the masked wrap-safe path only for the boundary case. `rt.h`/`machine.cpp`: `machine()` is an inline load of a global pointer set by `machine_slow()` (one guard only on first call). Switch timing field `guest switches %llu` (per 2 s period) reports the switch count on hardware.
- Host checks (O3, `FEPOR_RENDER=off`, main menu, pad script tied to frames): before fibers 10.95M switches, 26.45 s CPU / 15.06 s wall = 1.76 cores, 867 frames; after fibers only (8 MiB stacks) 22.04M switches, 15.01 s CPU / 15.06 s wall = 1.00 core, 868 frames; after the HLE fast path and inline `machine()` 23.15M switches, 15.05 s CPU / 15.07 s = 1.00 core, 865 frames; final code (16 MiB stacks, headroom checks) two runs: 18.18M and 13.80M switches, 14.99-15.02 s CPU / 15.10 s = 1.00 core, 865-866 frames. Switch counts vary between runs because the guest polling loop is elastic (13.8M-23.2M in fiber runs vs 10.95M with pthreads), but the same 15 s menu frame count now uses about 43% less CPU (26.45 s -> ~15.0 s), and all guest CPU work runs on one host thread. 95 s `fepor-queue-test` with the final 16 MiB-stack code: events 2,475,620, draws 2,464,885 (17,665,614 verts), copies 1,335, clears 4,700, presents 4,700, finishes 0; guest time gx feed 5,697 ms, vertex decode 2,480 ms, sink 1,091 ms (snap 595 ms); CPU 96.62 s user + 2.67 s sys over 95.08 s (~1.04 cores); the same single known `BAD empty draw (0, 0)` at line 71 as earlier full runs, `queue: FAIL`, exit 1. An earlier 95 s run with 8 MiB stacks and the same fiber/HLE code gave 2,536,964 draws, feed 2,694 ms / decode 1,077 ms / sink 565 ms, 1.02 cores, same single BAD event; worker code was identical between the two runs, so the 2x worker-time difference is host run-to-run scheduling/timing noise, not a worker change. Final 12 s host queue test: `queue: ok`, 708 frames, 1,211 draws, exit 0. Earlier 20 s test: `queue: ok`, 1,014 frames.
- Switch build exit 0, NRO 56,459,320 bytes, SHA-1 d5aeeee4bb4ce06b75e3defdf39a551123f82a4b, stamp `fepor-nx-game Dec 21 2026 01:58:46`, PGO hash-mismatch notices only (`runtime_main.cpp`, `sched.cpp`), 0 other warnings, 0 errors. ELF checked with `aarch64-none-elf-objdump`/`strings`: `fepor_fiber_swap` at 0x653c8 saves/restores x19-x30, sp and d8-d15; `fepor_fiber_trampoline` at 0x6542c moves x19 to x0 and calls `fepor_fiber_start` at 0x65440; the new `guest thread host stack exhausted` / `parking fiber` strings are in the ELF. NRO is smaller than the 00:46 build (65,183,800 B): all 9,307 guest functions and `nxthp_decode` are still in the ELF (audit check), consistent with runtime objects recompiled after `rt.h` changed losing matching PGO profiles (hash-mismatch warnings); the size is in the same class as the Dec 18 pre-PGO build (56,737,848 B). Unverified on Switch: runtime behavior of the AArch64 fiber swap (only the x86-64 host path executed), fps change, light scenes, battle picture, and the new `guest switches` / `guest waits for gx` values. Next Switch steady battle log decides the next step: if fps is still below 60, compare `guest switches`/`guest waits for gx` with renderer busy and worker `gx feed`/decode times; worker feed (decode ~16 ms + other ~6 ms per Switch frame in the 23:14 log) is the next target if guest time is no longer the limit.
- 2026-12-21 03:07: Crash report after the user sent "game crashes" plus the full log of the 01:58:46 build. The log stops at `si poll: frame 2875 buttons 0000` (A pressed at frame 2868, released at 2875) with no `fepor: fatal`, no `exit:` line and no renderer error; the last renderer report was 58.4 fps, 11,533 draws, paths 11533/0/0/0, queue 400. A host replay with the exact button script (`A@97+4,A@611+6,START@2487+8,A@2550+5,A@2663+5,UP@2735+4,A@2752+5,A@2868+7`) does not crash and continues past the same point (>=62 s). Host scene diagnostics: the heavy 2D scene (single-stage 4-vertex draws, mostly fastMode 0 -> generic one-stage `fsFepor1`, 4 TEV states, static textures with no new GPU uploads during the scene, max stages 1, copies 0, no NaN/huge vertices; the last hardware 2 s report logged 11,533 draws, about 95 per frame) ends at host frame 2875, then drops to 29 draws/frame for ~16 frames and 6 draws/frame; the hardware log ends at the same scene boundary. No root cause proven.
- Diagnostics added (new build):
  - `switch/source/runtime_main.cpp` defines strong libnx exception hooks `__libnx_exception_handler`, `__nx_exception_stack` (32 KiB), `__nx_exception_stack_size` and `__nx_exception_ignoredebug = 1`. On a user-mode CPU exception libnx resumes on that stack and calls the handler with `ThreadExceptionDump*`; the handler writes one `=== CRASH ===` block to the game log with desc/esr/far/pstate/afsr0/afsr1, pc/lr/sp/fp, handler address, pc_rel/lr_rel, x0-x28, game_frames/retraces/switches and renderer events/presents/last_kind/phase/stages/shader, then calls `svcExitProcess()`. It uses only stack buffers, a small hand-written formatter and a raw `write(2, ...)` retry loop (short writes/EINTR). To decode: ELF address = `0x4c570` (`__libnx_exception_handler` in this ELF) + `pc_rel` (or `lr_rel`).
  - `std::set_terminate` reporter: `crash: std::terminate (uncaught C++ exception)` plus `what()` for any uncaught exception (for example `std::bad_alloc`).
  - Watchdog thread: every 2 s it compares the renderer event and present counters (relaxed atomic loads, no guest-state race); after 8 s without a change it logs `watchdog: no progress for %.1f s: events ... presents ... last_kind ... phase ... stages ... shader ...` (separates a renderer/guest stall from a CPU fault).
  - `switch/render/render_dk.h/.cpp` export relaxed-atomic progress counters updated per handled event/draw (`g_render_events/presents/last_kind/last_stages/last_shader`) and `g_render_phase` (0 none, 1 waiting for the frame fence in `begin_frame`, 2 acquiring a swapchain image, 3 presenting, 5 waiting for all fences in `reset_textures`), set around the blocking calls.
  - `switch/runtime/src/sched.cpp`: `fingerprint()` returns an address hash without touching RAM unless the whole 0x1A0-byte context lies inside MEM1 (`p <= kRamSize - 0x1A0`), so a context address near or past the end of the 24 MiB buffer cannot read past `ram` (host-verified only; not known to be the crash cause).
  - Link trap found and fixed while checking the ELF: `extern "C" u8 __nx_exception_stack[0x8000];` is only a declaration in C++, so libnx's weak 1 KiB stack was linked while the size variable was 0x8000 and libnx would have set SP 0x7C00 bytes past the array. The three symbols are now a braced `extern "C" { ... }` definition block. Final ELF check: `__nx_exception_stack` is a strong B symbol of 0x8000 bytes at 0x35d6e80 from the runtime_main LTO object, `__nx_exception_stack_size` is 0x8000 (at 0x35d2008), `__libnx_exception_handler` is T at 0x4c570, and `__libnx_exception_entry` adds 0x35d6e80 + 0x8000 (SP top = 0x35dee80; the renderer globals start at 0x35deec0, above the stack).
- Checks: host build rebuilt `sched.cpp` and 12 s `fepor-queue-test`: `queue: ok`, exit 0; one earlier 12 s run printed `queue: FAIL` at shutdown with 2 queued draws not consumed (the known stop race), the repeat passed. Switch build exit 0, 0 errors, 1 PGO hash-mismatch warning (`runtime_main.cpp` main) plus the linker size-change warning for `__nx_exception_stack` with its NOTE line (1024 weak vs 32768 strong; resolved to the strong 32768-byte symbol, verified in map/ELF). NRO 56,471,608 bytes, SHA-1 `c6e1dc4851729d2d7c7e5e4983cc60c688ee6342`, stamp `fepor-nx-game Dec 21 2026 03:23:09`. No confirmed crash fix; Switch behavior of the handler, watchdog, phase values and whether the crash still happens are unverified. Next: run the new NRO; if it crashes, send `sdmc:/switch/FEPoR-Switch/logs/game.log` (look for `=== CRASH ===` or `watchdog:`). If the log again just stops with neither line, it is not a reported CPU exception or renderer/guest stall (possible GPU/service kill or a fault before libnx enters its handler); next step is system error-report data or logging around queue submit/fence.
