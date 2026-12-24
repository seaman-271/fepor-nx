#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Build an instrumented PC queue test, run one training session and merge the
# Clang profile into out/pgo/fepor.profdata for the Switch game build.
#
# The profile holds branch and call counts for the generated game units and the
# portable runtime. Clang hashes each function's frontend control-flow graph, not
# the target architecture, so the same merged profile applies to the AArch64
# build: switch/Makefile adds -fprofile-use when the file exists. The training
# build flushes the counters before its _Exit() (see host/queue_test.cpp).
#
# Environment:
#   PGO_ISO        disc image for --iso (required)
#   PGO_PAD        file with a pad script for FEPOR_PAD (default tools/pgo-newgame.pad)
#   PGO_CARD       folder with a COPY of your .gci save (default none). Battles are
#                  only trained by a script that loads a save and fights one.
#   PGO_SECONDS    training length in guest seconds (default 180)
#   PGO_OUT        output file (default <repo>/out/pgo/fepor.profdata)
#   PGO_WORK       host build directory (default /tmp/fepor-rt-pgo)
#   PGO_DATA       raw profile directory (default /tmp/fepor-pgo-data)
#   CMAKE          cmake executable (default cmake)
#   HOST_CLANG     clang++ with profile runtime (default clang++-18, else clang++)
#   LLVM_PROFDATA  llvm-profdata executable (default llvm-profdata-18)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
PGO_ISO="${PGO_ISO:-}"
PGO_PAD="${PGO_PAD:-$ROOT/tools/pgo-newgame.pad}"
PGO_CARD="${PGO_CARD:-none}"
[ -n "$PGO_ISO" ] || { echo "pgo_train: set PGO_ISO to the disc image" >&2; exit 2; }
PGO_SECONDS="${PGO_SECONDS:-180}"
PGO_OUT="${PGO_OUT:-$ROOT/out/pgo/fepor.profdata}"
PGO_WORK="${PGO_WORK:-/tmp/fepor-rt-pgo}"
PGO_DATA="${PGO_DATA:-/tmp/fepor-pgo-data}"
CMAKE="${CMAKE:-cmake}"
HOST_CLANG="${HOST_CLANG:-$(command -v clang++-18 || command -v clang++)}"
LLVM_PROFDATA="${LLVM_PROFDATA:-$(command -v llvm-profdata-18 || command -v llvm-profdata || true)}"
[ -n "$LLVM_PROFDATA" ] || { echo "pgo_train: llvm-profdata-18 not found; set LLVM_PROFDATA" >&2; exit 2; }

rm -rf "$PGO_DATA"
mkdir -p "$PGO_DATA" "$(dirname "$PGO_OUT")"

# The same code as in the Switch build, without the register copies nobody reads.
GEN="$PGO_WORK/gen"
mkdir -p "$GEN"
cp "$ROOT"/out/generated/{dispatch.cpp,functions.h} "$GEN/"
python3 "$ROOT/tools/trim_calls.py" "$ROOT/out/generated" "$GEN" >&2

echo "pgo_train: configuring $PGO_WORK" >&2
"$CMAKE" -S "$ROOT/switch/runtime" -B "$PGO_WORK" \
    -DCMAKE_BUILD_TYPE=Release -DFEPOR_HOST_OPT=-O2 -DGEN_DIR="$GEN" \
    -DCMAKE_CXX_COMPILER="$HOST_CLANG" \
    -DCMAKE_CXX_FLAGS="-fprofile-generate=$PGO_DATA -mllvm -static-func-full-module-prefix=false" >/dev/null
"$CMAKE" --build "$PGO_WORK" -j"$(nproc 2>/dev/null || echo 4)" --target fepor-queue-test >/dev/null

echo "pgo_train: training run, $PGO_SECONDS s" >&2
# The queue test exits with 1 when the game from the disc logs a known BAD
# event, so its status is not the result of the profile run.
env LLVM_PROFILE_FILE="$PGO_DATA/fepor-%p-%m.profraw" \
    FEPOR_PAD="$(cat "$PGO_PAD")" FEPOR_GPU_MAP=1 \
    FEPOR_PAD_CLOCK=frames \
    "$PGO_WORK/fepor-queue-test" --iso "$PGO_ISO" --card "$PGO_CARD" --seconds "$PGO_SECONDS" \
    >/dev/null 2>&1 || true

RAW=("$PGO_DATA"/*.profraw)
[ -e "${RAW[0]}" ] || { echo "pgo_train: no .profraw files written" >&2; exit 1; }
"$LLVM_PROFDATA" merge -o "$PGO_OUT" "${RAW[@]}"
echo "pgo_train: wrote $PGO_OUT" >&2
"$LLVM_PROFDATA" show "$PGO_OUT" | sed -n '1,3p'
