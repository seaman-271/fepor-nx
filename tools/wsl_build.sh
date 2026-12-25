#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# Called by build.bat inside its own Linux system (WSL).
set -euo pipefail
if ! command -v podman >/dev/null; then
    echo "Installing podman ..."
    apt-get update -qq
    DEBIAN_FRONTEND=noninteractive apt-get install -y -qq podman >/dev/null
fi
exec bash ./build.sh ${FEPOR_ISO:+"$FEPOR_ISO"} ${FEPOR_ISO2:+"$FEPOR_ISO2"}
