# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 RadegasTCZ
<#
.SYNOPSIS
  Copies the effect's newest log segments and the tray app's log to a readable place and shows the end of the
  newest engine segment. The engine log lives in audiodg's own temp folder (only SYSTEM, Administrators and
  LOCAL SERVICE can open it), so run this from an administrator PowerShell. The tray log is per user
  (%TEMP%\WebrtcAudioEngine-Tray): it is found when the administrator PowerShell runs as the signed-in user.
.PARAMETER Count
  How many of the newest segments to copy (default 3). Each segment is one audio session, one day or 1 MB.
.PARAMETER All
  Copy every segment (at most 10 are kept, none older than 14 days).
.PARAMETER Zip
  Also pack the copies into one .zip (for sending).
.PARAMETER Destination
  Where to put the copies. Default: <workspace>\logs, or the Desktop when run outside the workspace.
.PARAMETER Tail
  Lines of the newest segment to show (0 = none).
#>
param([int]$Count = 3, [switch]$All, [switch]$Zip, [string]$Destination, [int]$Tail = 40)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ApoConfig.ps1')
Assert-Admin

$segments = @(Get-ChildItem -LiteralPath $LogDir -Filter 'engine-*.log' -File -ErrorAction SilentlyContinue |
    Where-Object { -not ($_.Attributes -band [IO.FileAttributes]::ReparsePoint) } | Sort-Object Name -Descending)
if (-not $All) { $segments = @($segments | Select-Object -First $Count) }
# The tray app's own log (2026-12-01): tray.log + tray.old.log of the user running this script.
$trayDir = Join-Path $env:TEMP 'WebrtcAudioEngine-Tray'
$trayLogs = @(Get-ChildItem -LiteralPath $trayDir -Filter 'tray*.log' -File -ErrorAction SilentlyContinue |
    Where-Object { -not ($_.Attributes -band [IO.FileAttributes]::ReparsePoint) })
if ($segments.Count -eq 0) { Write-Host "No engine log in $LogDir (the effect has not run since it was installed)." }
if ($trayLogs.Count -eq 0) {
    Write-Host "No tray log in $trayDir. It is per user: if this PowerShell runs as another account than the signed-in one,"
    Write-Host "copy %TEMP%\WebrtcAudioEngine-Tray of the signed-in user by hand."
}
if ($segments.Count -eq 0 -and $trayLogs.Count -eq 0) { return }

if (-not $Destination) {
    $Destination = if (Test-Path (Join-Path $WorkspaceRoot 'webrtc_driver')) { Join-Path $WorkspaceRoot 'logs' } else { [Environment]::GetFolderPath('Desktop') }
}
$stamp = Get-Date -Format 'yyyyMMdd-HHmmss'
$dir = Join-Path $Destination "WebrtcAudioEngine-logs-$stamp"
New-Item -ItemType Directory -Force $dir | Out-Null
$segments + $trayLogs | Copy-Item -Destination $dir
Write-Host "Copied $($segments.Count) engine segment(s) and $($trayLogs.Count) tray log(s) to $dir"
$segments + $trayLogs | ForEach-Object { Write-Host ('  {0}  {1,8:N0} KB' -f $_.Name, ($_.Length / 1KB)) }

if ($Zip) {
    $zipPath = "$dir.zip"
    Compress-Archive -Path (Join-Path $dir '*') -DestinationPath $zipPath -Force
    Write-Host "Packed into $zipPath"
}
if ($Tail -gt 0 -and $segments.Count -gt 0) {
    Write-Host "`n--- end of $($segments[0].Name) ---"
    Get-Content -LiteralPath ($segments[0].FullName) -Tail $Tail
}
