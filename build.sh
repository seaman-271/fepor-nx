#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Builds the port from your own disc image. Needs only podman or docker.
#
# Usage: ./build.sh [game.iso]      (without a name: the one .iso in this folder)
# The result is the folder sd-card/; copy what is in it to your SD card.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
die() { echo; echo "Error: $*" >&2; exit 1; }

ISO="${1:-}"
if [ -z "$ISO" ]; then
    shopt -s nullglob nocaseglob
    found=("$ROOT"/*.iso "$ROOT"/*.gcm)
    [ ${#found[@]} -eq 1 ] || die "put your disc image (.iso) in this folder, or run: ./build.sh /path/to/game.iso"
    ISO="${found[0]}"
fi
[ -f "$ISO" ] || die "file not found: $ISO"
ISO="$(cd "$(dirname "$ISO")" && pwd)/$(basename "$ISO")"
[ "$(head -c 6 "$ISO" | tr -d '\0')" = GFEE01 ] ||
    die "this is not a plain image of the USA disc (GFEE01). Compressed images (.rvz, .ciso, .gcz) must be converted to .iso first; Dolphin can do that."

OWNER=""
if command -v podman >/dev/null; then
    ENGINE=podman
elif command -v docker >/dev/null; then
    ENGINE=docker
    docker info >/dev/null 2>&1 || die "docker is not running, or your user may not use it."
    OWNER="$(id -u):$(id -g)"
else
    die "install podman first, for example: sudo apt install podman   (Fedora: dnf, Arch: pacman -S)"
fi

echo "[1/3] Getting the build tools (a large download the first time only) ..."
"$ENGINE" build -t fepor-switch-builder -f "$ROOT/tools/Containerfile" "$ROOT/tools" ||
    die "could not get the build tools. Check your internet connection and try again."

APP="$ROOT/sd-card/switch/fepor-nx"
mkdir -p "$APP"
"$ENGINE" run --rm --security-opt label=disable -e OWNER="$OWNER" \
    -v "$ROOT:/src:ro" -v "$(dirname "$ISO"):/disc:ro" -v "$APP:/out" \
    fepor-switch-builder bash /src/tools/container_build.sh "$(basename "$ISO")" ||
    die "the build stopped; the messages above say why."

if [ ! "$ISO" -ef "$APP/game.iso" ]; then
    echo "Copying your disc image ..."
    cp --reflink=auto "$ISO" "$APP/game.iso"
fi
echo
echo "Done. Copy the \"switch\" folder from this folder to the top of your SD card:"
echo "  ${SHOW_ROOT:-$ROOT/}sd-card"
