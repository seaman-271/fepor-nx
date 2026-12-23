#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Analyse a GFEE01 main.dol and generate the C++ units for the Switch port.
#
# Usage: tools/gen_game.sh <input> [output-dir]
#   input        main.dol (2,776,512 bytes, SHA-1 9d00d7d4...), a disc image
#                (.iso/.gcm/.rvz/.gcz/.ciso), or an extracted disc folder (sys/ + files/)
#   output-dir   default: <repo>/out
#
# Writes:
#   <out>/analysis.txt                 full analysis report
#   <out>/generated/functions.h        one declaration per recovered guest function
#   <out>/generated/unit_NNNN.cpp      the lifted C++ (256 functions per unit)
#   <out>/generated/dispatch.cpp       guest address -> host function table
#   <out>/analyze.log, generate.log    tool output
#
# A bare main.dol is wrapped in a minimal Dolphin-layout folder (<out>/dol_input)
# because fepor-recomp reads the 6-byte game ID ("GFEE01") from sys/boot.bin.
# The size and SHA-1 are checked when main.dol is readable (bare DOL or
# extracted folder); for a disc image fepor-recomp's own `verified:` line is
# the check.
#
# Environment:
#   FEPOR_RECOMP      path to fepor-recomp (built from reference/fepor-recomp when missing)
#   CARGO_BIN         cargo executable when it is not on PATH
#   CARGO_TARGET_DIR  build directory for fepor-recomp (default /tmp/fepor-target)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
EXPECT_SHA1="9d00d7d407750b82cb1cfccc56f8aa8a89cc8851"
EXPECT_WIDE="5a2716b2b801746c0bf0bc4c148831eaad43ee2e"  # after tools/gecko_wide.py
EXPECT_SIZE=2776512
DEFAULT_TARGET_DIR="/tmp/fepor-target"

die() { echo "gen_game: $*" >&2; exit 1; }

[ $# -ge 1 ] || die "usage: tools/gen_game.sh <main.dol|disc image|extracted folder> [output-dir]"
IN="$1"
OUT="${2:-$ROOT/out}"
[ -e "$IN" ] || die "no such file or folder: $IN"
IN="$(cd "$(dirname "$IN")" && pwd)/$(basename "$IN")"
mkdir -p "$OUT"
OUT="$(cd "$OUT" && pwd)"

# --- locate fepor-recomp (build it from reference/fepor-recomp when needed) ---
find_recomp() {
    if [ -n "${FEPOR_RECOMP:-}" ]; then
        echo "$FEPOR_RECOMP"
        return
    fi
    local c
    for c in "$ROOT/out/bin/fepor-recomp" \
        "${CARGO_TARGET_DIR:-$DEFAULT_TARGET_DIR}/release/fepor-recomp" \
        "$(command -v fepor-recomp 2>/dev/null || true)"; do
        if [ -n "$c" ] && [ -x "$c" ]; then
            echo "$c"
            return
        fi
    done
    local cargo="${CARGO_BIN:-}"
    if [ -z "$cargo" ]; then
        for c in "$HOME/.cargo/bin/cargo" /tmp/rust/cargo/bin/cargo "$(command -v cargo 2>/dev/null || true)"; do
            if [ -n "$c" ] && [ -x "$c" ]; then
                cargo="$c"
                break
            fi
        done
    fi
    [ -n "$cargo" ] || die "fepor-recomp not found and no cargo; install Rust or set FEPOR_RECOMP"
    [ -d "$ROOT/reference/fepor-recomp" ] || die "fepor-recomp not found; clone it to reference/fepor-recomp or set FEPOR_RECOMP"
    local target="${CARGO_TARGET_DIR:-$DEFAULT_TARGET_DIR}"
    echo "gen_game: building fepor-recomp (first time only) ..." >&2
    ( cd "$ROOT/reference/fepor-recomp" \
        && PATH="$(dirname "$cargo"):$PATH" CARGO_TARGET_DIR="$target" \
            cargo build --release -p fepor-recomp ) >&2 || die "cargo build failed"
    echo "$target/release/fepor-recomp"
}

RECOMP="$(find_recomp)"
[ -x "$RECOMP" ] || die "fepor-recomp is not executable: $RECOMP"
RUNTIME_DIR="$ROOT/reference/fepor-recomp/runtime"
[ -d "$RUNTIME_DIR" ] || die "missing $RUNTIME_DIR (clone fepor-recomp to reference/fepor-recomp)"
RUNTIME_DIR="$(cd "$RUNTIME_DIR" && pwd)"

# --- decide: disc input, or bare main.dol (wrapped as an extracted folder) ---
lower="$(basename "$IN" | tr '[:upper:]' '[:lower:]')"
is_dol=1
if [ -d "$IN" ]; then is_dol=0; fi
case "$lower" in
    *.iso | *.gcm | *.rvz | *.gcz | *.ciso) is_dol=0 ;;
esac

report_hash() {
    local f="$1" size sha1
    size="$(stat -c %s "$f")"
    sha1="$(sha1sum "$f" | cut -d' ' -f1)"
    echo "main.dol: $size bytes, SHA-1 $sha1"
    if [ "$sha1" = "$EXPECT_WIDE" ]; then
        echo "hash: OK (USA main.dol with the 16:9 code; ignore the generator's 'not a verified version' warning)"
    elif [ "$size" = "$EXPECT_SIZE" ] && [ "$sha1" = "$EXPECT_SHA1" ]; then
        echo "hash: OK (matches the verified GFEE01 main.dol)"
    else
        echo "hash: MISMATCH (want $EXPECT_SIZE bytes, SHA-1 $EXPECT_SHA1)" >&2
        echo "hash: the tool will warn; generated code may not work" >&2
    fi
}

GAME="$IN"
if [ "$is_dol" = 1 ]; then
    report_hash "$IN"
    GAME="$OUT/dol_input"
    mkdir -p "$GAME/sys" "$GAME/files"
    printf 'GFEE01' > "$GAME/sys/boot.bin"
    truncate -s 1088 "$GAME/sys/boot.bin"    # 0x440 bytes: game ID at offset 0, rest zero
    cp -f "$IN" "$GAME/sys/main.dol"
elif [ -f "$IN/sys/main.dol" ]; then
    report_hash "$IN/sys/main.dol"
fi

# --- analyse ---
echo "== analyse =="
if ! "$RECOMP" --game "$GAME" --output "$OUT" analyze --report "$OUT/analysis.txt" > "$OUT/analyze.log" 2>&1; then
    cat "$OUT/analyze.log" >&2
    die "analyse failed (see $OUT/analyze.log)"
fi
cat "$OUT/analyze.log"

# --- generate ---
echo "== generate =="
rm -rf "$OUT/generated"    # stale units from an earlier run must not mix with the new ones
if ! "$RECOMP" --game "$GAME" --output "$OUT" generate --runtime-dir "$RUNTIME_DIR" > "$OUT/generate.log" 2>&1; then
    cat "$OUT/generate.log" >&2
    die "generate failed (see $OUT/generate.log)"
fi
cat "$OUT/generate.log"

GEN="$OUT/generated"
units="$(find "$GEN" -maxdepth 1 -name 'unit_*.cpp' | wc -l)"
funcs="$(grep -c '^void .*(fepor::Context&);' "$GEN/functions.h" || true)"
hle="$(grep -c '^extern "C" void fepor_hle_' "$GEN/functions.h" || true)"
entries="$(sed -n 's/.*fepor_dispatch_count = \([0-9][0-9]*\).*/\1/p' "$GEN/dispatch.cpp")"
echo "generated: $units units, $funcs functions, $hle HLE hooks, $entries dispatch entries"
[ "$units" -ge 1 ] || die "no units were generated"
[ "$funcs" = "$entries" ] || die "functions.h ($funcs) and dispatch.cpp ($entries) disagree"
echo "output: $GEN"
