<#
.SYNOPSIS
    Builds the streaming engine and its tests, and runs them. Shows no window and makes no sound.

.PARAMETER Filter
    Runs only the tests with this text in their name.
#>
param([string]$Filter)
$ErrorActionPreference = 'Stop'
& "$PSScriptRoot\Build-Engine.ps1" -Target gbeam_engine, gbeam_engine_tests
$tests = Join-Path (Split-Path $PSScriptRoot) 'GBeam.Engine\build\Release\gbeam_engine_tests.exe'
if ($Filter) { & $tests $Filter } else { & $tests }
exit $LASTEXITCODE
