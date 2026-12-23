#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Builds switch/thirdparty/nxthp/out/nxthp.o: native THP video decode on the ARM CPU
# using devkitPro's switch-ffmpeg (libavcodec's AV_CODEC_ID_THP decoder).
# No reencode: it decodes the original game THP frames. Needs DEVKITPRO with
# portlibs/switch (libavcodec.a, libavutil.a).
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
HERE="$ROOT/switch/thirdparty/nxthp"
DKP="${DEVKITPRO:-/opt/devkitpro}"
BIN="$DKP/devkitA64/bin"
PL="$DKP/portlibs/switch"
[ -f "$PL/lib/libavcodec.a" ] || { echo "no $PL/lib/libavcodec.a (switch-ffmpeg portlib not installed)" >&2; exit 1; }
FLAGS="-O2 -ffunction-sections -fdata-sections -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft
       -ftls-model=local-exec -fPIE -D__SWITCH__ -DNX -D_GNU_SOURCE -Wall -Wextra -Wno-unused-parameter"
mkdir -p "$HERE/out"
"$BIN/aarch64-none-elf-gcc" $FLAGS -I"$PL/include" -I"$DKP/libnx/include" -c "$HERE/nxthp.c" -o "$HERE/out/shim.o"
"$BIN/aarch64-none-elf-ld" -r -o "$HERE/out/full.o" "$HERE/out/shim.o" \
  --start-group "$PL/lib/libavcodec.a" "$PL/lib/libavutil.a" "$PL/lib/libdav1d.a" "$PL/lib/libswresample.a" "$PL/lib/libz.a" --end-group
KEEP=(--keep-global-symbol=nxthp_decode --keep-global-symbol=nxthp_close)
"$BIN/aarch64-none-elf-objcopy" "${KEEP[@]}" "$HERE/out/full.o" "$HERE/out/nxthp.o"
rm -f "$HERE/out/full.o" "$HERE/out/shim.o"
"$BIN/aarch64-none-elf-nm" -g --defined-only "$HERE/out/nxthp.o" | awk '{print $3}' | tr '\n' ' '; echo
ls -l "$HERE/out/nxthp.o"
