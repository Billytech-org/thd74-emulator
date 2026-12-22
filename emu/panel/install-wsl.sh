#!/bin/sh
# SPDX-License-Identifier: MIT
# Install the front panel as a systemd user service (Linux or WSL with systemd).
#   emu/panel/install-wsl.sh            install + start thd74-panel.service
# Needs: qemu-machine/setup.sh built, and at least one flash image emu/build/flash.<name>.bin
# (flash.stock.bin and flash.frank.bin get the labels "Stock firmware" and "Frank Mode").
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
[ -x "$ROOT/qemu-machine/qemu-src/build/qemu-system-arm" ] || { echo "build QEMU first: qemu-machine/setup.sh" >&2; exit 1; }
ls "$ROOT"/emu/build/flash.*.bin >/dev/null 2>&1 || { echo "no emu/build/flash.<name>.bin image" >&2; exit 1; }
U=${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user
mkdir -p "$U"
sed "s|@ROOT@|$ROOT|g" "$ROOT/emu/panel/thd74-panel.service" > "$U/thd74-panel.service"
systemctl --user daemon-reload
systemctl --user restart thd74-panel.service
echo "panel: http://127.0.0.1:6074/  (systemctl --user stop thd74-panel to stop it and the emulator)"
