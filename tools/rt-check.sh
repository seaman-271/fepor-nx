#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# PC frame check of the portable runtime's GX software renderer (P3 first slice):
# runs the host with the upstream new-game button sequence, dumps PPM frames and
# compares them with the reference goldens (same scenes and thresholds as
# reference/fepor-recomp/tools/regress.py 0.3.5).
#
# Environment: FEPOR_HOST (default /tmp/fepor-rt-build/fepor-rt-host),
#   FEPOR_ISO (out/game.iso), FEPOR_SECONDS (200), FEPOR_EVERY (10),
#   FEPOR_OUT (out/rt-frames/new), FEPOR_REF (out/ref/goldens), PYTHON (python3).
# On this VM numpy/Pillow live in /tmp/pytools: PYTHONPATH=/tmp/pytools tools/rt-check.sh
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
HOST="${FEPOR_HOST:-/tmp/fepor-rt-build/fepor-rt-host}"
ISO="${FEPOR_ISO:-$ROOT/out/game.iso}"
SECONDS_RUN="${FEPOR_SECONDS:-200}"
EVERY="${FEPOR_EVERY:-10}"
OUT="${FEPOR_OUT:-$ROOT/out/rt-frames/new}"
REF="${FEPOR_REF:-$ROOT/out/ref/goldens}"
PY="${PYTHON:-python3}"
[ -x "$HOST" ] || { echo "rt-check: host $HOST not found; build switch/runtime (docs/PORT_PLAN.md)" >&2; exit 2; }
[ -f "$ISO" ] || { echo "rt-check: disc image $ISO not found" >&2; exit 2; }
case "$OUT" in "$ROOT"/out/*) ;; *) echo "rt-check: FEPOR_OUT must be under $ROOT/out (frames are not committed)" >&2; exit 2;; esac
rm -rf "$OUT"
mkdir -p "$OUT"
# Same button sequence as NEW_GAME in reference/fepor-recomp/tools/regress.py
# 0.3.5. The reference runs near 60 fps, where retrace count and guest frame count
# agree; the CPU renderer runs at about 15 frames/s, so the host pad clock is set
# to guest frames (FEPOR_PAD_CLOCK=frames) and the pad times are halved to fit the
# 200 s run. The compare tool accepts each scene at any dumped frame.
SCALE=2
PAD="A@$((400 / SCALE))+8,START@$((1000 / SCALE))+8,START@$((1400 / SCALE))+8,A@$((1800 / SCALE))+6,LEFT@$((2000 / SCALE))+6,A@$((2100 / SCALE))+6,A@$((2500 / SCALE))+6,START@$((3000 / SCALE))+6,START@$((3600 / SCALE))+6"
for ((f = 4200; f < 9000; f += 200)); do PAD+=",A@$((f / SCALE))+6"; done
# Select "Yes" in the "start the game anyway?" dialog (the upstream retrace script
# has LEFT@2000 just before this; on the frame clock that press is too early).
PAD+=",LEFT@$((4300 / SCALE))+6"
# Prologue intro: denser A presses advance the dialogue/CG, START skips scenes.
for ((f = 2300; f < 4500; f += 40)); do PAD+=",A@${f}+6"; done
PAD+=",START@2450+8,START@2850+8,START@3250+8"
echo "rt-check: running $HOST for ${SECONDS_RUN}s, dumping every ${EVERY} frame to $OUT"
FEPOR_PAD="$PAD" FEPOR_PAD_CLOCK=frames FEPOR_DUMP_FRAMES="$OUT" FEPOR_DUMP_EVERY="$EVERY" "$HOST" --iso "$ISO" --seconds "$SECONDS_RUN" \
    >"$OUT/host.log" 2>&1 || true
grep -E 'render: first frame|host: time limit' "$OUT/host.log" || true
"$PY" "$ROOT/tools/rt-compare.py" --frames "$OUT" --ref "$REF" \
    --scenes warning,title,difficulty,prologue-field
