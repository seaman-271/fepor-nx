#!/usr/bin/env bash
# Builds switch/thirdparty/nxvideo/nxvideo.o: the NVDEC (hardware) H.265 decoder
# for Switch, from devkitPro's switch-ffmpeg 7.1 (libavcodec/libavutil with
# averne's nvtegra backend). The API is in nxvideo.h (nxv_open/decode/...).
# Source: renut_nx_ultimate_base tools/switch/nxvideo (credit culdcept-nx,
# rr6-nx; GPL-2.0-or-later). Needs DEVKITPRO with portlibs/switch (libavcodec.a,
# libavutil.a).
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
HERE="$ROOT/switch/thirdparty/nxvideo"
DKP="${DEVKITPRO:-/opt/devkitpro}"
BIN="$DKP/devkitA64/bin"
PL="$DKP/portlibs/switch"
[ -f "$PL/lib/libavcodec.a" ] || { echo "no $PL/lib/libavcodec.a (switch-ffmpeg portlib not installed)" >&2; exit 1; }
FLAGS="-O2 -ffunction-sections -fdata-sections -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft
       -ftls-model=local-exec -fPIE -D__SWITCH__ -DNX -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter"
mkdir -p "$HERE/out"
"$BIN/aarch64-none-elf-gcc" $FLAGS -I"$PL/include" -I"$DKP/libnx/include" -c "$HERE/nxvideo.c" -o "$HERE/out/shim.o"
"$BIN/aarch64-none-elf-ld" -r -o "$HERE/out/full.o" "$HERE/out/shim.o" \
  --start-group "$PL/lib/libavcodec.a" "$PL/lib/libavutil.a" --end-group
API="nxv_open nxv_decode nxv_flush nxv_close nxv_is_hw nxv_version nxv_stats nxv_options"
KEEP=()
for s in $API; do KEEP+=(--keep-global-symbol="$s"); done
"$BIN/aarch64-none-elf-objcopy" "${KEEP[@]}" "$HERE/out/full.o" "$HERE/out/nxvideo.o"
rm -f "$HERE/out/full.o" "$HERE/out/shim.o"
"$BIN/aarch64-none-elf-nm" -g --defined-only "$HERE/out/nxvideo.o" | awk '{print $3}' | tr '\n' ' '; echo
ls -l "$HERE/out/nxvideo.o"
