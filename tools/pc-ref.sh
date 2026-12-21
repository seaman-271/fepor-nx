#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Run the fepor-recomp PC reference headless on this Linux machine (software
# Vulkan through Mesa lavapipe). The one-time build is described in
# docs/PORT_PLAN.md ("PC reference"); this script prepares the environment and
# runs the steps that use the built binaries.
#
# Usage: tools/pc-ref.sh <command> [args]
#   env CMD [ARG...]             run CMD with the reference environment
#   prepare [disc.iso]           check the disc and extract its data to out/ref
#                                (default disc: out/game.iso)
#   smoke                        run 40 s headless; check the Vulkan adapter,
#                                the JIT (9,307/9,307 functions) and frame dumps
#   regress record|check [ARGS]  run upstream reference/fepor-recomp/tools/regress.py
#                                on out/ref (extra args: --card RAW, --runs N)
#
# Environment overrides (defaults match the recipe in docs/PORT_PLAN.md):
#   FEPOR_TARGET   build directory of fepor-recomp (default /tmp/fepor-target)
#   MESA_ROOT      extracted Mesa lavapipe prefix    (default /tmp/mesa/root)
#   PYTOOLS        Python packages (numpy, Pillow)   (default /tmp/pytools)
#   FEPOR_REGRESS_SAVE_SECONDS  regress only: raise the save script's time limit
#                  from the upstream 230 s to this many seconds, for slow CPUs
#                  with software Vulkan (the scenes, rectangles and thresholds
#                  stay the same; see docs/PORT_PLAN.md)
#   FEPOR_REGRESS_SCRIPTS  regress only: run only these scripts (new, save or
#                  new,save) in a temporary copy of regress.py. On a slow CPU
#                  the two scripts share the CPU and the wall-clock pad script
#                  drifts; run save alone for the save scenes
#   FEPOR_REGRESS_SAVE_EXTRA  regress only: extra pad presses inserted before
#                  the save script's B presses (e.g. A@8700+6), so the save
#                  script reaches the victory-terms screen on a slow CPU
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
FEPOR_TARGET="${FEPOR_TARGET:-/tmp/fepor-target}"
MESA_ROOT="${MESA_ROOT:-/tmp/mesa/root}"
PYTOOLS="${PYTOOLS:-/tmp/pytools}"
RECOMP="$FEPOR_TARGET/release/fepor-recomp"
GAME="$FEPOR_TARGET/release/fepor-game"
REF="$ROOT/out/ref"
GOLDENS="$REF/goldens"

die() { echo "pc-ref: $*" >&2; exit 1; }

setup_env() {
    local lib="$MESA_ROOT/usr/lib/x86_64-linux-gnu"
    [ -f "$lib/libvulkan_lvp.so" ] || die "no Mesa lavapipe under $MESA_ROOT (see docs/PORT_PLAN.md, PC reference)"
    local icd="$ROOT/out/lvp_icd.json"
    mkdir -p "$ROOT/out"
    printf '{\n  "file_format_version": "1.0.1",\n  "ICD": {\n    "library_path": "%s",\n    "api_version": "1.4.0"\n  }\n}\n' \
        "$lib/libvulkan_lvp.so" > "$icd"
    export LD_LIBRARY_PATH="$lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
    export VK_ICD_FILENAMES="$icd" VK_DRIVER_FILES="$icd"
    export PYTHONPATH="$PYTOOLS${PYTHONPATH:+:$PYTHONPATH}"
    export PATH="$PYTOOLS/bin:$PATH"
}

need_game() {
    [ -x "$GAME" ] || die "missing $GAME (build fepor-game: see docs/PORT_PLAN.md, PC reference)"
}

need_recomp() {
    [ -x "$RECOMP" ] || die "missing $RECOMP (build fepor-recomp: see docs/PORT_PLAN.md, PC reference)"
}

# The game writes settings and logs into its data folder; smoke runs must not
# leave those in the prepared out/ref folder.
clean_ref() {
    rm -rf "$REF/logs" "$REF/input.toml" "$REF/playtime.toml"
}

cmd="${1:-}"
[ -n "$cmd" ] || die "usage: tools/pc-ref.sh <env|prepare|smoke|regress> [args]"
shift

case "$cmd" in
env)
    [ $# -ge 1 ] || die "usage: tools/pc-ref.sh env <command> [args...]"
    setup_env
    exec "$@"
    ;;
prepare)
    need_recomp
    setup_env
    iso="${1:-$ROOT/out/game.iso}"
    [ -f "$iso" ] || die "no disc image: $iso"
    mkdir -p "$REF"
    "$RECOMP" --game "$iso" --output "$REF" prepare
    grep -q '"game_id": "GFEE01"' "$REF/prepared.json" || die "prepared.json does not name GFEE01"
    echo "pc-ref: prepared $REF (disc + prepared.json)"
    ;;
smoke)
    need_game
    setup_env
    work="$(mktemp -d)"
    trap 'rm -rf "$work"' EXIT
    mkdir -p "$work/frames"
    log="$work/smoke.log"
    set +e
    timeout 40 env FEPOR_HEADLESS=1 FEPOR_NO_AUDIO=1 FEPOR_FPS_MULT=1 FEPOR_RES=1 FEPOR_MEMCARD_A=none \
        FEPOR_DUMP_FRAMES="$work/frames" FEPOR_DUMP_EVERY=120 FEPOR_PAD='A@400+8' \
        "$GAME" --data "$REF" > "$log" 2>&1
    rc=$?
    set -e
    [ "$rc" = 124 ] || [ "$rc" = 0 ] || { tail -20 "$log" >&2; clean_ref; die "game failed (exit $rc)"; }
    grep -q 'video: llvmpipe' "$log" || { tail -20 "$log" >&2; clean_ref; die "software Vulkan adapter not used"; }
    grep -q 'code ready for 9307/9307' "$log" || { tail -20 "$log" >&2; clean_ref; die "JIT did not compile all 9,307 functions"; }
    frames="$(find "$work/frames" -name 'frame_*.png' 2>/dev/null | wc -l)"
    [ "$frames" -ge 1 ] || { tail -20 "$log" >&2; clean_ref; die "no frames dumped"; }
    clean_ref
    echo "pc-ref: smoke ok ($frames frames dumped, llvmpipe, 9307/9307 functions)"
    ;;
regress)
    need_game
    setup_env
    mode="${1:-}"
    [ -n "$mode" ] || die "usage: tools/pc-ref.sh regress record|check [args]"
    shift
    script="$ROOT/reference/fepor-recomp/tools/regress.py"
    [ -f "$script" ] || die "missing upstream clone in reference/fepor-recomp"
    # On a slow CPU (software Vulkan, small quota) the two scripts share the CPU:
    # the save script can stop before the victory-terms screen at the upstream
    # 230 s limit, and the wall-clock pad script drifts relative to the drawn
    # frames. These optional overrides run a temporary copy of regress.py with
    # only the save time limit, script list and/or extra save pad presses changed.
    if [ -n "${FEPOR_REGRESS_SAVE_SECONDS:-}" ] || [ -n "${FEPOR_REGRESS_SCRIPTS:-}" ] || [ -n "${FEPOR_REGRESS_SAVE_EXTRA:-}" ]; then
        if [ -n "${FEPOR_REGRESS_SAVE_SECONDS:-}" ]; then
            case "$FEPOR_REGRESS_SAVE_SECONDS" in
            '' | *[!0-9]*) die "FEPOR_REGRESS_SAVE_SECONDS must be a whole number of seconds" ;;
            esac
        fi
        case "${FEPOR_REGRESS_SCRIPTS:-}" in
        '' | new | save | new,save | save,new) ;;
        *) die "FEPOR_REGRESS_SCRIPTS must be new, save or new,save" ;;
        esac
        tools_dir="$(dirname "$script")"
        rm -f "$tools_dir"/.regress-*.py  # stale copy from a killed run
        patched="$(mktemp "$tools_dir/.regress-XXXXXX.py")"
        trap 'rm -f "$patched"' EXIT
        python3 - "$script" "$patched" "${FEPOR_REGRESS_SAVE_SECONDS:-}" "${FEPOR_REGRESS_SCRIPTS:-}" "${FEPOR_REGRESS_SAVE_EXTRA:-}" <<'PY' || die "cannot patch regress.py (upstream source changed?)"
import sys
src, dst, seconds, scripts, extra = sys.argv[1:6]
text = open(src, encoding="utf-8").read()
def replace(old, new):
    global text
    assert text.count(old) == 1, f"pattern not found once: {old!r}"
    text = text.replace(old, new)
if seconds:
    replace('"save": dict(pad=SAVE, card=True, seconds=230)',
            f'"save": dict(pad=SAVE, card=True, seconds={int(seconds)})')
if scripts:
    line = "        scripts = " + repr([s for s in scripts.split(",") if s]) + "\n"
    replace("        scripts = wanted(args)\n", line)
    replace('        scripts = sorted(SCRIPTS) if args.card else ["new"]\n', line)
if extra:
    replace('    + ",B@9200+6,B@9400+6,B@9600+6,START@10000+6,START@10600+6"\n',
            '    + ' + repr("," + extra.replace(" ", "")) + '\n'
            '    + ",B@9200+6,B@9400+6,B@9600+6,START@10000+6,START@10600+6"\n')
open(dst, "w", encoding="utf-8").write(text)
PY
        script="$patched"
    fi
    python3 "$script" "$mode" --data "$REF" --bin "$GAME" --ref "$GOLDENS" "$@"
    ;;
*)
    die "unknown command '$cmd' (use env, prepare, smoke or regress)"
    ;;
esac
