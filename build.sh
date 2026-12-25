#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Builds the port from your own disc image. Needs only podman or docker.
#
# Usage: ./build.sh [game.iso|game.rvz] [japan.iso|japan.rvz]
# Without names it takes the disc images in this folder. The Japanese disc is optional: it adds
# Maniac and the Japanese voices. The order does not matter.
# The result is the folder sd-card/; copy what is in it to your SD card.
set -euo pipefail
ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
die() { echo; echo "Error: $*" >&2; exit 1; }

is_rvz() { [ "$(head -c 3 "$1" | tr -d '\0')" = RVZ ]; }
disc_id() {
    local at=1
    if is_rvz "$1"; then at=89; fi
    tail -c +$at "$1" 2>/dev/null | head -c 6 | tr -d '\0'
}
yes_to() {  # a question; yes if nobody can answer
    local answer=""
    [ ! -t 0 ] || read -r -p "$1 [Y/n] " answer
    [[ ! "$answer" =~ ^[Nn] ]]
}

if [ $# -eq 0 ]; then
    shopt -s nullglob nocaseglob
    set -- "$ROOT"/*.iso "$ROOT"/*.gcm "$ROOT"/*.rvz
    shopt -u nullglob nocaseglob
    [ $# -gt 0 ] || die "put your disc image (.iso or .rvz) in this folder, or run: ./build.sh /path/to/game.iso"
fi
ISO="" JAPAN=""
for file in "$@"; do
    [ -f "$file" ] || die "file not found: $file"
    full="$(cd "$(dirname "$file")" && pwd)/$(basename "$file")"
    case "$(disc_id "$file" || true)" in
        GFEE01) [ -z "$ISO" ] || die "there are two USA disc images; name the one to use: ./build.sh /path/to/game.iso"
                ISO="$full" ;;
        GFEJ01) [ -z "$JAPAN" ] || die "there are two Japanese disc images; name the ones to use."
                JAPAN="$full" ;;
        *) die "$file is not an .iso or .rvz of the USA disc (GFEE01) or the Japanese one (GFEJ01). Other compressed images (.ciso, .gcz, .wia) must be converted first; Dolphin can do that." ;;
    esac
done
[ -n "$ISO" ] || die "the USA disc (GFEE01) is needed too; the Japanese one only adds to it."
NAME=game.iso
if is_rvz "$ISO"; then NAME=game.rvz; fi

WANT="" MORE=()
if [ -n "$JAPAN" ]; then
    if yes_to "Add Maniac mode?"; then WANT="maniac"; fi
    if yes_to "Use the Japanese voices in the movies?"; then WANT="$WANT voices"; fi
    if [ -n "$WANT" ]; then
        MORE=(-e "JAPAN=$(basename "$JAPAN")" -e "WANT=$WANT" -v "$(dirname "$JAPAN"):/japan:ro")
    fi
fi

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
    -v "$ROOT:/src:ro" -v "$(dirname "$ISO"):/disc:ro" -v "$APP:/out" ${MORE[@]+"${MORE[@]}"} \
    fepor-switch-builder bash /src/tools/container_build.sh "$(basename "$ISO")" ||
    die "the build stopped; the messages above say why."

if [ ! "$ISO" -ef "$APP/$NAME" ]; then
    echo "Copying your disc image ..."
    cp --reflink=auto "$ISO" "$APP/$NAME"
fi
echo
echo "Done. Copy the \"switch\" folder from this folder to the top of your SD card:"
echo "  ${SHOW_ROOT:-$ROOT/}sd-card"
