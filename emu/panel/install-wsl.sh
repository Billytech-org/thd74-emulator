#!/bin/sh
# SPDX-License-Identifier: MIT
# Install the front panel as a systemd user service (Linux or WSL with systemd).
#   emu/panel/install-wsl.sh            install + start thd74-panel.service
# Needs: qemu-machine/setup.sh built, and at least one image imported from your own updater with
# tools/thd74_import.py (stock, frank, custom; listed with their labels), or an emu/build/flash.<name>.bin.
set -eu
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
[ -x "$ROOT/qemu-machine/qemu-src/build/qemu-system-arm" ] || { echo "build QEMU first: qemu-machine/setup.sh" >&2; exit 1; }
if [ -z "$(python3 "$ROOT/tools/thd74_import.py" --list)" ] && ! ls "$ROOT"/emu/build/flash.*.bin >/dev/null 2>&1; then
    echo "no flash image: import your own updater first (tools/thd74_import.py UPDATER.exe, see README)" >&2; exit 1
fi
U=${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user
mkdir -p "$U"
sed "s|@ROOT@|$ROOT|g" "$ROOT/emu/panel/thd74-panel.service" > "$U/thd74-panel.service"
systemctl --user daemon-reload
systemctl --user restart thd74-panel.service
echo "panel: http://127.0.0.1:6074/  (systemctl --user stop thd74-panel to stop it and the emulator)"
