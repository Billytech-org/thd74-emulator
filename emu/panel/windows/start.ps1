# SPDX-License-Identifier: MIT
# Start the TH-D74 emulator panel in WSL, boot the chosen image and open the panel in an Edge app window.
#   start.ps1 -Mode stock|frank [-Distro NAME] [-Port 6074] [-NoBrowser]
param([string]$Mode = 'stock', [string]$Distro = 'Ubuntu', [int]$Port = 6074, [switch]$NoBrowser)
$ErrorActionPreference = 'Stop'
$url = "http://127.0.0.1:$Port"
wsl.exe -d $Distro -- systemctl --user start thd74-panel
if ($LASTEXITCODE) { throw "Could not start thd74-panel in WSL ($Distro)." }
$up = $false
for ($i = 0; $i -lt 60; $i++) {
    try { $null = Invoke-RestMethod "$url/api/state" -TimeoutSec 1; $up = $true; break }
    catch { Start-Sleep -Milliseconds 500 }
}
if (-not $up) { throw "The panel did not answer on $url. In WSL: journalctl --user -u thd74-panel" }
$body = @{ mode = $Mode } | ConvertTo-Json -Compress
$null = Invoke-RestMethod -Method Post "$url/api/start" -ContentType 'application/json' -Body $body
if ($NoBrowser) { return }
$edge = @("${env:ProgramFiles(x86)}\Microsoft\Edge\Application\msedge.exe",
          "$env:ProgramFiles\Microsoft\Edge\Application\msedge.exe") | Where-Object { Test-Path $_ } | Select-Object -First 1
if (-not $edge) { Start-Process "$url/?mode=$Mode"; return }
Start-Process $edge -ArgumentList "--app=$url/?mode=$Mode", "--user-data-dir=`"$env:LOCALAPPDATA\THD74Panel`"", "--window-size=900,960"
