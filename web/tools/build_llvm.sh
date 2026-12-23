#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Builds llvm.wasm: Clang and LLD in one WebAssembly program that makes AArch64 code. Uses
# YoWASP's LLVM branch, which has the changes needed to run without processes and threads.
# Takes an hour or two on four cores and about 6 GB of disk.
#
# Usage: web/tools/build_llvm.sh <work dir>
# Writes <work dir>/dist/llvm.wasm and <work dir>/dist/include (Clang's own headers).
set -euo pipefail
LLVM_BRANCH=llvmorg-21.1.4+wasm
LLVM_COMMIT=c37f6c36d202f1454181a98a68fda9fb44b45671
WASI=29
[ $# -eq 1 ] || { echo "usage: web/tools/build_llvm.sh <work dir>" >&2; exit 2; }
mkdir -p "$1"
cd "$1"
WORK="$PWD"
SDK="$WORK/wasi-sdk-$WASI.0-x86_64-linux"

[ -d "$SDK" ] || curl -fsSL "https://github.com/WebAssembly/wasi-sdk/releases/download/wasi-sdk-$WASI/wasi-sdk-$WASI.0-x86_64-linux.tar.gz" | tar xz
[ -d llvm ] || git clone -q --depth 1 -b "$LLVM_BRANCH" https://github.com/YoWASP/llvm-project llvm
[ "$(git -C llvm rev-parse HEAD)" = "$LLVM_COMMIT" ] || { echo "build_llvm: $LLVM_BRANCH has moved; check it and update LLVM_COMMIT" >&2; exit 1; }

FLAGS="--sysroot $SDK/share/wasi-sysroot -mcpu=lime1 -D_WASI_EMULATED_MMAN"
cat > wasi.cmake <<EOF
set(CMAKE_SYSTEM_NAME WASI)
set(CMAKE_SYSTEM_VERSION 1)
set(CMAKE_SYSTEM_PROCESSOR wasm32)
set(WASI 1)
list(APPEND CMAKE_MODULE_PATH "$SDK/share/cmake")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
set(CMAKE_C_COMPILER $SDK/bin/clang)
set(CMAKE_C_COMPILER_TARGET wasm32-wasip1)
set(CMAKE_CXX_COMPILER $SDK/bin/clang++)
set(CMAKE_CXX_COMPILER_TARGET wasm32-wasip1)
set(CMAKE_LINKER $SDK/bin/wasm-ld)
set(CMAKE_AR $SDK/bin/ar)
set(CMAKE_RANLIB $SDK/bin/ranlib)
set(CMAKE_C_FLAGS "$FLAGS")
set(CMAKE_CXX_FLAGS "$FLAGS")
set(CMAKE_EXE_LINKER_FLAGS "--sysroot $SDK/share/wasi-sysroot -lwasi-emulated-mman -Wl,--max-memory=4294967296 -Wl,-z,stack-size=8388608,--stack-first -Wl,--strip-all")
EOF

COMMON=(-G Ninja -DCMAKE_BUILD_TYPE=Release -DLLVM_TARGETS_TO_BUILD=AArch64
  -DLLVM_DEFAULT_TARGET_TRIPLE=aarch64-none-elf
  -DLLVM_BUILD_RUNTIME=OFF -DLLVM_BUILD_TOOLS=OFF -DLLVM_INCLUDE_UTILS=OFF -DLLVM_INCLUDE_RUNTIMES=OFF
  -DLLVM_INCLUDE_EXAMPLES=OFF -DLLVM_INCLUDE_TESTS=OFF -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_DOCS=OFF
  -DLLVM_ENABLE_ZLIB=OFF -DLLVM_ENABLE_ZSTD=OFF -DLLVM_ENABLE_LIBXML2=OFF
  -DCLANG_BUILD_EXAMPLES=OFF -DCLANG_INCLUDE_TESTS=OFF -DCLANG_INCLUDE_DOCS=OFF -DCLANG_ENABLE_STATIC_ANALYZER=OFF)

cmake -B tblgen -S llvm/llvm "${COMMON[@]}" -DLLVM_ENABLE_PROJECTS=clang
ninja -C tblgen llvm-tblgen clang-tblgen

cmake -B out -S llvm/llvm "${COMMON[@]}" -DCMAKE_TOOLCHAIN_FILE="$WORK/wasi.cmake" \
  -DLLVM_NATIVE_TOOL_DIR="$WORK/tblgen/bin" -DLLVM_ENABLE_PROJECTS="clang;lld" \
  -DLLVM_ENABLE_ASSERTIONS=OFF -DLLVM_ENABLE_PIC=OFF -DLLVM_BUILD_STATIC=ON -DLLVM_ENABLE_THREADS=OFF \
  -DLLVM_TOOL_LLVM_DRIVER_BUILD=ON -DCLANG_BUILD_TOOLS=OFF -DLLD_BUILD_TOOLS=OFF \
  -DCLANG_LINKS_TO_CREATE="clang;clang++" -DDEFAULT_SYSROOT=/usr -DCLANG_RESOURCE_DIR=/usr

# Every other tool is on by default and would end up in the same program (some do not link here).
off=()
for tool in $(sed -n 's/^\(\(LLVM\|CLANG\)_TOOL_[A-Z0-9_]*_BUILD\):BOOL=ON$/\1/p' out/CMakeCache.txt); do
  case "$tool" in
    LLVM_TOOL_LLVM_DRIVER_BUILD|CLANG_TOOL_DRIVER_BUILD) ;;
    *) off+=("-D$tool=OFF") ;;
  esac
done
cmake out "${off[@]}"
ninja -C out llvm-driver clang-resource-headers

rm -rf dist
mkdir dist
cp out/bin/llvm dist/llvm.wasm
cp -r out/usr/include dist/include
