<#
.SYNOPSIS
  Build beat-nick (and optionally run vibe-check) from the SDK folder.
.EXAMPLE
  powershell -ExecutionPolicy Bypass -File scripts/build.ps1 -Check
#>
param(
  [switch]$Check,
  [switch]$WasmTest,
  [string]$Script = 'script.json',
  [string]$Out = 'out'
)

$ErrorActionPreference = 'Stop'
$root = Split-Path -Parent $PSScriptRoot
$sdk = Join-Path $root 'sdk'
$wasm = Join-Path $sdk 'build/beat-nick.wasm'
$zip = Join-Path $sdk 'build/beat-nick.zip'

# Git Bash on Windows ships a python3.exe Store stub; point build.sh at real Python.
$env:PATH = (Join-Path $root 'tools/shim') + ';' + $env:PATH
# vibe-check looks for WABT under $HOME/.local; Windows has USERPROFILE instead.
if (-not $env:HOME) { $env:HOME = $env:USERPROFILE }

Push-Location $sdk
try {
  Write-Host "Building beat-nick..." -ForegroundColor Cyan
  sh tools/build.sh ../firmware/beat-nick
  python3 scripts/package.py
  if ($LASTEXITCODE -ne 0) { throw "licence packaging failed" }
  if ($LASTEXITCODE -ne 0) { throw "build.sh failed with exit code $LASTEXITCODE" }

  if ($Check) {
    Write-Host "Running vibe-check..." -ForegroundColor Cyan
    node tools/vibe-check.mjs build/beat-nick.wasm
    if ($LASTEXITCODE -ne 0) { throw "vibe-check failed with exit code $LASTEXITCODE" }
  }

  if ($WasmTest) {
    Write-Host "Running wasmtest..." -ForegroundColor Cyan
    $scriptPath = if ([System.IO.Path]::IsPathRooted($Script)) { $Script } else { Join-Path $root $Script }
    # wasmtest resolves "media" relative to the script path by splitting on '/'.
    $scriptPath = $scriptPath.Replace('\', '/')
    $outPath = if ([System.IO.Path]::IsPathRooted($Out)) { $Out } else { Join-Path $root $Out }
    New-Item -ItemType Directory -Force -Path $outPath | Out-Null
    node tools/wasmtest.mjs build/beat-nick.wasm $scriptPath $outPath
    if ($LASTEXITCODE -ne 0) { throw "wasmtest failed with exit code $LASTEXITCODE" }
  }

  Write-Host "OK: $wasm" -ForegroundColor Green
  if (Test-Path $zip) { Write-Host "OK: $zip" -ForegroundColor Green }
}
finally {
  Pop-Location
}
