# Third-party notices

FEPoR-Switch is licensed under GPL-2.0-or-later (see [LICENSE](LICENSE)). It builds on:

- **[fepor-recomp](https://github.com/haegemonia76/fepor-recomp)** (GPL-2.0-or-later, commit
  `a95fa20f4b5bc9f940b438731de314ff0563d3cd`, version 0.3.5), by haegemonia76 and contributors. It
  generates the C++ from your disc, and the runtime follows its design. Files that come from it:
  - `switch/include/fepor/ppc.h` and `switch/include/fepor/dispatch.h`
  - `switch/third_party/fepor/fp.cpp` (`fres`/`frsqrte`, from Dolphin's `Common/FloatUtils.cpp`,
    Copyright 2018 Dolphin Emulator Project, GPL-2.0-or-later)
  - `switch/runtime/src/interp.cpp` spells the instructions the way its `ins.rs` does
- **Codes by Ralf**, from [their thread on the GC-Forever forums](https://www.gc-forever.com/forums/viewtopic.php?t=2203):
  - Maniac difficulty: "Replace Hard Difficulty With Maniac Difficulty v2.b" for the European version. This
    port has the same changes, moved to the USA version and to a fourth choice in the menu
    (`switch/runtime/src/difficulty.cpp`).
  - 16:9 (`tools/gecko_wide.py`): the list for the USA version came to this project without a name on it.
    It has the same structure as Ralf's "16:9 Aspect Ratio v3 (Widescreen)", so it is very likely theirs.
- **Zstandard and .rvz**: the readers here were written for this project from
  [RFC 8878](https://www.rfc-editor.org/rfc/rfc8878) and
  [Dolphin's description of the format](https://github.com/dolphin-emu/dolphin/blob/master/docs/WiaAndRvz.md).
- **Noto Sans Medium and Bold** (Copyright 2022 The Noto Project Authors, SIL Open Font License 1.1,
  see `switch/render/menu_font-OFL.txt`): Medium is baked into `switch/render/menu_font.h` for the settings
  menu, Bold into `switch/render/button_font.h` for the button pictures.
- **SMAA** (Jorge Jimenez, Jose I. Echevarria, Belen Masia, Fernando Navarro and Diego Gutierrez): the
  edge smoothing follows their published method. The shaders and tables here are this project's own.
- **FFmpeg** (LGPL/GPL as shipped in devkitPro's switch-ffmpeg): its THP decoder plays the game's
  movies through `switch/thirdparty/nxthp/nxthp.c`. Linked, not included.
- **dav1d** (BSD-2-Clause) and **zlib** (zlib licence): linked with FFmpeg, not included.
- **deko3d** and **libnx** (zlib licence): Switch graphics and system libraries. Linked, not included.
- **devkitA64 / devkitPro tools** and **uam**: build tools, not included.

`switch/render/saltynx.cpp` speaks SaltyNX's public protocol and contains no SaltyNX code. The public
notes of the MKDD-NX and renut-nx ports were used as guides; no code from them is included.

## Web installer

The page made from `web/` hands out these programs and libraries in compiled form, in its `kit/`
folder. None of them is stored in this repository; `.github/workflows/web.yml` and `web/tools/` build
them from the versions named there.

- **Clang and LLD** (Apache-2.0 WITH LLVM-exception), from [YoWASP's branch of LLVM](https://github.com/YoWASP/llvm-project)
- **fepor-recomp** (GPL-2.0-or-later), at the commit named above
- **wasi-libc and libc++** (MIT, Apache-2.0 WITH LLVM-exception), inside those two programs
- **libnx, deko3d, newlib, libgcc and libstdc++** (zlib licence; BSD-style licences; GPL-3.0 with the GCC
  Runtime Library Exception), from devkitPro
- **FFmpeg, dav1d and zlib**, from devkitPro's Switch packages, as above
