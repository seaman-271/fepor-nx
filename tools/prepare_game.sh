#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Everything that needs your disc: extract main.dol, generate the C++ with and without the
# 16:9 code, apply the port's own changes and join the two. The result goes to out/ (git-ignored).
#
# Usage: tools/prepare_game.sh <game.iso|game.rvz>
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
[ $# -eq 1 ] || { echo "usage: tools/prepare_game.sh <game.iso|game.rvz>" >&2; exit 2; }
mkdir -p "$ROOT/out"
python3 "$ROOT/tools/extract_dol.py" "$1" "$ROOT/out/main.dol"
python3 "$ROOT/tools/gecko_wide.py" "$ROOT/out/main.dol" "$ROOT/out/main-wide.dol"
bash "$ROOT/tools/gen_game.sh" "$ROOT/out/main.dol" "$ROOT/out/original"
bash "$ROOT/tools/gen_game.sh" "$ROOT/out/main-wide.dol" "$ROOT/out"
python3 "$ROOT/tools/port_edits.py" "$ROOT/switch/port_edits.txt" "$ROOT/out/generated"
python3 "$ROOT/tools/aspect_switch.py" "$ROOT/out/original/generated" "$ROOT/out/generated"
