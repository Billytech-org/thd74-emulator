# SPDX-License-Identifier: MIT
# Desktop shortcuts for the TH-D74 emulator panel (run once, after emu/panel/install-wsl.sh in WSL).
#   install.ps1 [-Distro NAME] [-Port 6074] [-Images stock,frank]
# Creates "TH-D74 Emulator (stock)", "TH-D74 Emulator (Frank Mode)" and "TH-D74 Emulator - Stop".
# Copies start.ps1/stop.ps1 to %LOCALAPPDATA%\THD74Emulator so the shortcuts do not depend on a WSL path.
param([string]$Distro = 'Ubuntu', [int]$Port = 6074, [string[]]$Images = @('stock', 'frank'),
      [string[]]$RemoveOld = @())
$ErrorActionPreference = 'Stop'
$dest = Join-Path $env:LOCALAPPDATA 'THD74Emulator'
New-Item -ItemType Directory -Force $dest | Out-Null
Copy-Item (Join-Path $PSScriptRoot 'start.ps1'), (Join-Path $PSScriptRoot 'stop.ps1') $dest -Force
$shell = New-Object -ComObject WScript.Shell
$desktop = [Environment]::GetFolderPath('Desktop')
function Shortcut($name, $arguments, $icon) {
    $link = $shell.CreateShortcut((Join-Path $desktop "$name.lnk"))
    $link.TargetPath = 'powershell.exe'
    $link.Arguments = "-NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden $arguments"
    $link.WorkingDirectory = $dest
    $link.IconLocation = "$env:SystemRoot\System32\shell32.dll,$icon"
    $link.WindowStyle = 7
    $link.Save()
    Write-Output "shortcut: $name"
}
# Only the exact shortcut names passed in -RemoveOld are deleted (e.g. an earlier install's links).
foreach ($old in $RemoveOld) {
    $p = Join-Path $desktop "$old.lnk"
    if (Test-Path -LiteralPath $p) { Remove-Item -LiteralPath $p; Write-Output "removed: $old" }
}
$labels = @{ stock = 'TH-D74 Emulator (stock)'; frank = 'TH-D74 Emulator (Frank Mode)' }
foreach ($m in $Images) {
    $name = if ($labels.ContainsKey($m)) { $labels[$m] } else { "TH-D74 Emulator ($m)" }
    Shortcut $name "-File `"$dest\start.ps1`" -Mode $m -Distro $Distro -Port $Port" 137
}
Shortcut 'TH-D74 Emulator - Stop' "-File `"$dest\stop.ps1`" -Distro $Distro" 131
