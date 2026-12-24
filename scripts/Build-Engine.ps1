<#
.SYNOPSIS
    Builds gbeam_engine.dll, the native streaming engine the app project packages as content.

.DESCRIPTION
    Uses the CMake that ships with Visual Studio Build Tools (or the one on PATH). Configures once, then
    builds Release. Called by install-dev.ps1 as Install-Dev.ps1's -PreBuild step; it can also be run alone.
    A build of GBeam.Windows without this step fails or packs an old DLL.

.PARAMETER Target
    What to build: the engine, and also its tests when Test-Engine.ps1 asks.
#>
param([string[]]$Target = 'gbeam_engine')
$ErrorActionPreference = 'Stop'
$root = Split-Path $PSScriptRoot

$cmake = @(
    (Get-Command cmake -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source -First 1),
    'C:\Program Files (x86)\Microsoft Visual Studio\18\BuildTools\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe',
    'C:\Program Files\Microsoft Visual Studio\18\Community\Common7\IDE\CommonExtensions\Microsoft\CMake\CMake\bin\cmake.exe'
) | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1
if (-not $cmake) { throw 'CMake not found. Install Visual Studio Build Tools with the C++ workload.' }

$engine = Join-Path $root 'GBeam.Engine'
Write-Host 'Building the streaming engine' -ForegroundColor Cyan
if (-not (Test-Path (Join-Path $engine 'build\CMakeCache.txt'))) {
    & $cmake -S $engine -B (Join-Path $engine 'build') -A x64 | Out-Null
    if ($LASTEXITCODE -ne 0) { throw 'Configuring the engine failed.' }
}
& $cmake --build (Join-Path $engine 'build') --config Release --target $Target -- /m /v:m /nologo
if ($LASTEXITCODE -ne 0) { throw 'Building the engine failed.' }
