# Web installer

A page that builds the port from your disc image without installing anything. It does what
`build.sh` does, in the browser:

1. reads `main.dol` from the `.iso` or `.rvz`, checks it and applies the 16:9 code
2. runs `fepor-recomp`, compiled to WebAssembly, with and without the 16:9 code, applies
   `switch/port_edits.txt` and joins the two (`web/lib/aspect.js`), then does the step of
   `tools/trim_calls.py` (`web/lib/trim.js`)
3. compiles and optimises the game code with Clang (also WebAssembly), several pieces at a time
4. links it with the rest of the port, which is compiled in advance because it has no game code in it
5. if you chose a Japanese disc image too, makes `japan.dat` with the Maniac units and the Japanese voices
   (`web/lib/japan.js`, the same as `tools/japan.py`)
6. saves `fepor-nx.nro`, `japan.dat` and your disc image to the SD card or as a `.zip`

The disc images never leave the PC, and the page has no game code or data. The compiler flags come
from `switch/Makefile` and `tools/switch-clang`, so there is only one place to change them. One thing
differs from the normal build: LLD links instead of GNU ld. The speed profile (`switch/fepor.profdata`)
is the same.

## Publishing it

1. In the repository's settings, open **Pages** and set the source to **GitHub Actions**.
2. Push to `main`, or run the **Web installer** workflow by hand under **Actions**.

The first run compiles LLVM and takes an hour or two. After that the compiler comes from the cache, and
is only built again when `web/tools/build_llvm.sh` changes or GitHub drops the cache (after a week
without a run).

## Running it on your PC

You need devkitPro, Rust with the `wasm32-wasip1` target, Node 22, Python 3, CMake and Ninja.

```bash
web/tools/build_llvm.sh ~/llvm-wasm
cargo build --release --locked --target wasm32-wasip1 -p fepor-recomp \
  --manifest-path reference/fepor-recomp/Cargo.toml
LLVM_WASM=~/llvm-wasm/dist/llvm.wasm \
  RECOMP_WASM=reference/fepor-recomp/target/wasm32-wasip1/release/fepor-recomp.wasm \
  node web/tools/build_kit.mjs
node web/tools/serve.mjs      # http://localhost:8080
```

`node --test web/test/*.test.mjs` runs the quick tests. `web/test/browser.mjs` runs the whole page in
Chromium with a made-up disc, and `web/test/check_nro.py` checks the structure of the result.
