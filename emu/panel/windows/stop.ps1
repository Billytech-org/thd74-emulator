# SPDX-License-Identifier: MIT
# Stop the TH-D74 emulator: the panel service stops its own QEMU first.
param([string]$Distro = 'Ubuntu')
wsl.exe -d $Distro -- systemctl --user stop thd74-panel
