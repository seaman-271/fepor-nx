#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# TEV -> GLSL check (P3): runs the portable runtime host through the scripted
# new-game and chapter 1 save sequences with the counting GX sink, dumps every
# TEV shader variant the game draws (FEPOR_DUMP_TEV) and compiles each
# generated GLSL 460 shader with devkitPro's uam (the deko3d shader compiler).
# Any uam warning or error fails the check.
#
# Environment: FEPOR_HOST (default /tmp/fepor-rt-build/fepor-rt-host),
#   FEPOR_TEV_SELFTEST (default /tmp/fepor-rt-build/fepor-tev-selftest),
#   FEPOR_ISO (out/game.iso), FEPOR_CARD (out/cards/MemoryCardA.USA.raw; the
#   save run is skipped when it is missing), UAM (default: uam on PATH or
#   $DEVKITPRO/tools/bin/uam), FEPOR_OUT (out/rt-tev),
#   FEPOR_SECONDS_NEW (90), FEPOR_SECONDS_SAVE (230), FEPOR_TMP (/tmp).
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
HOST="${FEPOR_HOST:-/tmp/fepor-rt-build/fepor-rt-host}"
SELFTEST="${FEPOR_TEV_SELFTEST:-/tmp/fepor-rt-build/fepor-tev-selftest}"
ISO="${FEPOR_ISO:-$ROOT/out/game.iso}"
CARD="${FEPOR_CARD:-$ROOT/out/cards/MemoryCardA.USA.raw}"
OUT="${FEPOR_OUT:-$ROOT/out/rt-tev}"
SECONDS_NEW="${FEPOR_SECONDS_NEW:-90}"
SECONDS_SAVE="${FEPOR_SECONDS_SAVE:-230}"
TMP="${FEPOR_TMP:-/tmp}"

[ -x "$HOST" ] || { echo "tev-check: host $HOST not found; build switch/runtime (docs/PORT_PLAN.md)" >&2; exit 2; }
[ -x "$SELFTEST" ] || { echo "tev-check: $SELFTEST not found; build switch/runtime (docs/PORT_PLAN.md)" >&2; exit 2; }
[ -f "$ISO" ] || { echo "tev-check: disc image $ISO not found" >&2; exit 2; }
if [ -z "${UAM:-}" ]; then
    for c in "$(command -v uam 2>/dev/null || true)" "${DEVKITPRO:-/opt/devkitpro}/tools/bin/uam"; do
        if [ -n "$c" ] && [ -x "$c" ]; then UAM="$c"; break; fi
    done
fi
[ -n "${UAM:-}" ] && [ -x "$UAM" ] || { echo "tev-check: uam not found (set UAM or DEVKITPRO; uam comes with devkitPro tools)" >&2; exit 2; }
case "$OUT" in "$ROOT"/out/*) ;; *) echo "tev-check: FEPOR_OUT must be under $ROOT/out (shaders are not committed)" >&2; exit 2;; esac
rm -rf "$OUT"
mkdir -p "$OUT/new" "$OUT/synthetic" "$TMP/tev-check.$$"
trap 'rm -rf "$TMP/tev-check.$$"' EXIT

# Upstream pad scripts (reference/fepor-recomp/tools/regress.py 0.3.5), timed
# by retrace count as in the reference. The counting sink is fast, but the
# guest itself runs at about 35 frames/s on this VM, so the game still lags
# the retrace clock: these runs cover the TEV states the script does reach
# (title/menus/prologue, and the chapter 1 map and menus) and are not a frame
# parity check (that is tools/rt-check.sh). The save script has the documented
# slow-VM extra A press (docs/PORT_PLAN.md, PC reference section) that reaches
# the victory-terms menu.
NEW_PAD="A@400+8,START@1000+8,START@1400+8,A@1800+6,LEFT@2000+6,A@2100+6,A@2500+6,START@3000+6,START@3600+6"
for ((f = 4200; f < 9000; f += 200)); do NEW_PAD+=",A@${f}+6"; done
SAVE_PAD="A@400+8,START@1000+8,START@1400+8,A@1800+6,LEFT@2000+6,A@2100+6,A@2500+6,START@3000+6,START@3600+6"
for ((f = 4200; f < 8700; f += 250)); do SAVE_PAD+=",A@${f}+6"; done
SAVE_PAD+=",A@8700+6,B@9200+6,B@9400+6,B@9600+6,START@10000+6,START@10600+6"

run_host() {  # dir seconds pad [extra host args...]
    local dir="$1" secs="$2" pad="$3"
    shift 3
    echo "tev-check: running $HOST for ${secs}s ($(basename "$dir"))"
    FEPOR_RENDER=off FEPOR_DUMP_TEV="$dir" FEPOR_PAD="$pad" "$HOST" --iso "$ISO" --seconds "$secs" "$@" \
        >"$dir/host.log" 2>&1 || true
    if ! grep -q 'host: time limit' "$dir/host.log"; then
        echo "tev-check: host did not reach the time limit (see $dir/host.log)" >&2
        tail -5 "$dir/host.log" >&2 || true
        exit 1
    fi
    grep -E 'host: time limit' "$dir/host.log" || true
}

run_host "$OUT/new" "$SECONDS_NEW" "$NEW_PAD"
if [ -f "$CARD" ]; then
    mkdir -p "$OUT/save"
    run_host "$OUT/save" "$SECONDS_SAVE" "$SAVE_PAD" --card "$CARD"
else
    echo "tev-check: no memory card at $CARD; skipping the chapter 1 save run"
fi

# Synthetic states: combiner branches the scripted runs may not reach (colour
# compare mode, KONST selectors, swap tables, 8 texture sets, alpha test modes).
"$SELFTEST" "$OUT/synthetic"

# Compile every dumped shader with uam (the deko3d GLSL compiler). uam prints
# nothing for a clean shader; any output is treated as a failure.
shopt -s nullglob
shaders=0
dksh_bytes=0
fail=0
for dir in "$OUT"/*/; do
    verts=("$dir"vert_*.glsl)
    frags=("$dir"frag_*.glsl)
    echo "tev-check: $(basename "${dir%/}"): ${#frags[@]} fragment, ${#verts[@]} vertex variants"
    if [ "${#verts[@]}" -eq 0 ] || [ "${#frags[@]}" -eq 0 ]; then
        echo "tev-check: $(basename "${dir%/}") has no vertex or no fragment shaders" >&2
        fail=1
    fi
    for f in "${verts[@]}" "${frags[@]}"; do
        case "${f##*/}" in
            vert_*) stage=vert ;;
            *) stage=frag ;;
        esac
        out="$TMP/tev-check.$$/out.dksh"
        rm -f "$out"
        log=$("$UAM" -s "$stage" -o "$out" "$f" 2>&1) && rc=0 || rc=$?
        if [ "$rc" -ne 0 ] || [ -n "$log" ] || [ ! -s "$out" ]; then
            echo "FAIL $f (uam exit $rc)" >&2
            [ -n "$log" ] && echo "$log" >&2
            fail=1
            continue
        fi
        shaders=$((shaders + 1))
        dksh_bytes=$((dksh_bytes + $(stat -c%s "$out")))
    done
done
[ "$fail" -eq 0 ] || { echo "tev-check: FAILED" >&2; exit 1; }
[ "$shaders" -gt 0 ] || { echo "tev-check: no TEV shaders were dumped" >&2; exit 1; }
echo "tev-check: ok: $shaders shaders compile with uam, 0 warnings ($dksh_bytes bytes of DKSH)"
