<#
.SYNOPSIS
  Build picox86: the PC tools (host/: pcemu, sst_runner) and the Pico firmware (picox86/).

.DESCRIPTION
  Needs no setup beyond the Raspberry Pi Pico VS Code extension having been
  installed once (it provides CMake, Ninja, the SDK and the ARM compiler in
  ~/.pico-sdk) and Visual Studio / Build Tools with C++ for the PC tools.
  Tools already on the PATH are used first.

.EXAMPLE
  .\build.ps1                    # PC tools + Pico 2 firmware
  .\build.ps1 -Board pico        # firmware for the original Pico (RP2040)
  .\build.ps1 -Board all         # firmware for both boards
  .\build.ps1 -Only host         # just the PC tools (or -Only firmware)
  .\build.ps1 -Clean             # delete the build folders first
#>
param(
    [ValidateSet('pico2', 'pico', 'all')] [string]$Board = 'pico2',
    [ValidateSet('all', 'host', 'firmware')] [string]$Only = 'all',
    [switch]$Clean
)
$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$picoHome = Join-Path $env:USERPROFILE '.pico-sdk'

# A tool from the PATH, else the newest copy the Pico extension installed.
function Find-Tool([string]$name, [string]$pattern) {
    $cmd = Get-Command $name -ErrorAction SilentlyContinue
    if ($cmd) { return $cmd.Source }
    $hit = Get-ChildItem -Path (Join-Path $picoHome $pattern) -ErrorAction SilentlyContinue |
        Sort-Object FullName -Descending | Select-Object -First 1
    if ($hit) { return $hit.FullName }
    throw "$name not found: install it, or the Raspberry Pi Pico VS Code extension"
}

# Run a native tool; judge it by its exit code only (Windows PowerShell 5.1
# would otherwise turn CMake's status messages on stderr into errors).
function Invoke-Checked([string]$exe, [string[]]$arguments) {
    $saved = $ErrorActionPreference
    $ErrorActionPreference = 'Continue'
    try { & $exe @arguments 2>&1 | ForEach-Object { "$_" } }
    finally { $ErrorActionPreference = $saved }
    if ($LASTEXITCODE -ne 0) { throw "failed: $exe $($arguments -join ' ')" }
}

$cmake = Find-Tool 'cmake' 'cmake\v*\bin\cmake.exe'
Write-Host "cmake: $cmake"

if ($Only -ne 'firmware') {
    $dir = Join-Path $root 'host\build'
    if ($Clean -and (Test-Path $dir)) { Remove-Item -Recurse -Force $dir }
    Invoke-Checked $cmake @('-S', (Join-Path $root 'host'), '-B', $dir)
    Invoke-Checked $cmake @('--build', $dir, '--config', 'Release')
    Write-Host "PC tools: $dir\Release\pcemu.exe, sst_runner.exe" -ForegroundColor Green
}

if ($Only -ne 'host') {
    $ninja = Find-Tool 'ninja' 'ninja\v*\ninja.exe'
    $boards = if ($Board -eq 'all') { @('pico', 'pico2') } else { @($Board) }
    foreach ($b in $boards) {
        $dir = Join-Path $root "picox86\build-$b"
        if ($Clean -and (Test-Path $dir)) { Remove-Item -Recurse -Force $dir }
        Invoke-Checked $cmake @('-G', 'Ninja', "-DCMAKE_MAKE_PROGRAM=$ninja", "-DPICO_BOARD=$b",
                                '-S', (Join-Path $root 'picox86'), '-B', $dir)
        Invoke-Checked $cmake @('--build', $dir)
        Write-Host "firmware ($b): $dir\picox86.uf2" -ForegroundColor Green
    }
}
