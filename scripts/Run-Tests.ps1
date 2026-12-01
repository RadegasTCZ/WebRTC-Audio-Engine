# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 RadegasTCZ
<#
.SYNOPSIS
  Runs the offline tests: ProcessorTests.exe (the processing core) and AppTests.exe (the settings app's
  pure logic). Neither opens an audio device or changes a setting. Exits with 1 when either one fails or is
  missing, so a script can stop on it.
.PARAMETER BuildDir
  Folder with the test programs. Default: <workspace>\build\Release.
#>
param([string]$BuildDir)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'ApoConfig.ps1')
if (-not $BuildDir) { $BuildDir = Join-Path $WorkspaceRoot 'build\Release' }

$failed = @()
foreach ($name in 'ProcessorTests', 'AppTests') {
    $exe = Join-Path $BuildDir "$name.exe"
    if (-not (Test-Path -LiteralPath $exe -PathType Leaf)) {
        Write-Host "$name.exe not found in $BuildDir (build the $name target first)" -ForegroundColor Red
        $failed += $name
        continue
    }
    Write-Host "== $name" -ForegroundColor Cyan
    & $exe
    if ($LASTEXITCODE -ne 0) {
        Write-Host "$name failed (exit code $LASTEXITCODE)" -ForegroundColor Red
        $failed += $name
    }
}
if ($failed) {
    Write-Host "FAILED: $($failed -join ', ')" -ForegroundColor Red
    exit 1
}
Write-Host 'All tests passed.' -ForegroundColor Green
