#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Runs inside the container (see build.sh): /src is this project, /disc/<name> the disc
# image (both read-only), /out receives fepor-nx.nro. With JAPAN (a name in /japan) and WANT
# ("maniac", "voices" or both) it receives japan.dat as well.
set -euo pipefail
mkdir /work
cp -r /src/switch /src/tools /work/
rm -rf /work/switch/build /work/switch/thirdparty/nxthp/out
mkdir /work/reference
ln -s /opt/fepor-recomp /work/reference/fepor-recomp
cd /work
if [ -n "${JAPAN:-}" ]; then
    # shellcheck disable=SC2086  # WANT is a list
    python3 tools/japan.py "/disc/$1" "/japan/$JAPAN" /out/japan.dat $WANT
    [ -z "${OWNER:-}" ] || chown "$OWNER" /out/japan.dat
fi
echo "[2/3] Translating the game code from your disc ..."
bash tools/prepare_game.sh "/disc/$1" > /tmp/log 2>&1 || { cat /tmp/log; exit 1; }
echo "[3/3] Compiling (this is the long part) ..."
# About 1.5 GB of memory per compile job, so small PCs do not run out.
jobs=$(( $(awk '/MemAvailable/ {print $2}' /proc/meminfo) / 1500000 ))
cores=$(nproc)
[ "$jobs" -le "$cores" ] || jobs=$cores
[ "$jobs" -ge 1 ] || jobs=1
make -C switch -j"$jobs" > /tmp/log 2>&1 || { grep -E 'error|Error|Killed' /tmp/log | tail -n 20; tail -n 20 /tmp/log; exit 1; }
cp switch/fepor-nx.nro /out/fepor-nx.nro
[ -z "${OWNER:-}" ] || chown "$OWNER" /out/fepor-nx.nro
