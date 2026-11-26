<#
.SYNOPSIS
    Builds GBeam as a signed MSIX and installs it on this PC for testing.

.DESCRIPTION
    Every run:
      1. bumps the third version part (an MSIX with the same version and
         different contents refuses to install over the old one),
      2. builds Release x64 with a local test certificate,
      3. closes the running app, installs the package, and starts it again.

    The first run creates a self-signed certificate whose subject matches the
    manifest's Publisher and asks, through one UAC prompt, to trust it in
    LocalMachine\TrustedPeople. Windows will not install a package signed by a
    certificate it does not trust. Later runs need no elevation.

    This is for local testing only. The Store package is built unsigned by
    publish-store.ps1.

.EXAMPLE
    powershell -File install-dev.ps1
    powershell -File install-dev.ps1 -NoBump -NoLaunch
#>
[CmdletBinding()]
param(
    # Keeps the current version. Only works when that version is not installed yet.
    [switch]$NoBump,

    # Installs without starting the app afterwards.
    [switch]$NoLaunch
)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
$project = Join-Path $root 'GBeam.Windows\GBeam.Windows.csproj'
$manifest = Join-Path $root 'GBeam.Windows\Package.appxmanifest'

# ---------------------------------------------------------------- dotnet
$dotnet = @(
    'C:\Program Files\dotnet\dotnet.exe',
    (Get-Command dotnet -ErrorAction SilentlyContinue | Select-Object -ExpandProperty Source -First 1),
    (Join-Path $env:USERPROFILE 'Epic Games\UE_5.9\Engine\Binaries\ThirdParty\DotNet\10.0\win-x64\dotnet.exe')
) | Where-Object { $_ -and (Test-Path $_) } | Select-Object -First 1

if (-not $dotnet) { throw 'No .NET SDK found. Install the .NET 11 SDK.' }
if ($dotnet -notlike 'C:\Program Files\dotnet\*') { $env:DOTNET_ROOT = Split-Path $dotnet }

# ---------------------------------------------------------------- certificate
[xml]$manifestXml = Get-Content $manifest -Raw
$publisher = $manifestXml.Package.Identity.Publisher
$packageName = $manifestXml.Package.Identity.Name

$cert = Get-ChildItem Cert:\CurrentUser\My |
    Where-Object { $_.Subject -eq $publisher -and $_.HasPrivateKey -and $_.NotAfter -gt (Get-Date).AddDays(1) } |
    Sort-Object NotAfter -Descending | Select-Object -First 1

if (-not $cert) {
    Write-Host "Creating a local test certificate for $publisher" -ForegroundColor Cyan
    $cert = New-SelfSignedCertificate -Type Custom -Subject $publisher `
        -FriendlyName 'GBeam local test signing' `
        -KeyUsage DigitalSignature `
        -TextExtension @('2.5.29.37={text}1.3.6.1.5.5.7.3.3', '2.5.29.19={text}') `
        -CertStoreLocation Cert:\CurrentUser\My `
        -NotAfter (Get-Date).AddYears(3)
}

$trusted = Get-ChildItem Cert:\LocalMachine\TrustedPeople | Where-Object Thumbprint -eq $cert.Thumbprint
if (-not $trusted) {
    Write-Host 'Trusting the test certificate (one UAC prompt)...' -ForegroundColor Cyan
    $cer = Join-Path $env:TEMP 'GBeam-test-signing.cer'
    Export-Certificate -Cert $cert -FilePath $cer | Out-Null

    $import = "Import-Certificate -FilePath '$cer' -CertStoreLocation Cert:\LocalMachine\TrustedPeople | Out-Null"
    $elevated = Start-Process powershell -Verb RunAs -Wait -PassThru -WindowStyle Hidden `
        -ArgumentList '-NoProfile', '-Command', $import
    Remove-Item $cer -ErrorAction SilentlyContinue

    if (-not (Get-ChildItem Cert:\LocalMachine\TrustedPeople | Where-Object Thumbprint -eq $cert.Thumbprint)) {
        throw "The certificate was not trusted (exit code $($elevated.ExitCode)). The package cannot be installed without it."
    }
}

# ---------------------------------------------------------------- version
$current = (Select-String -Path $project -Pattern '<Version>([\d.]+)</Version>').Matches[0].Groups[1].Value
$version = $current

if (-not $NoBump) {
    $parts = $current.Split('.')
    $parts[2] = [string]([int]$parts[2] + 1)
    $version = $parts -join '.'

    foreach ($file in @($project, $manifest)) {
        (Get-Content $file -Raw).Replace($current, $version) | Set-Content $file -NoNewline -Encoding utf8
    }

    Write-Host "Version $current -> $version"
}

# ---------------------------------------------------------------- native engine
# gbeam_engine.dll is built with the CMake that ships with Visual Studio Build Tools and is then
# packaged by the app project as content.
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
& $cmake --build (Join-Path $engine 'build') --config Release --target gbeam_engine -- /m /v:m /nologo
if ($LASTEXITCODE -ne 0) { throw 'Building the engine failed.' }

# ---------------------------------------------------------------- build
Write-Host "Building GBeam $version" -ForegroundColor Cyan

# The app host is rebuilt so the csproj's stale-signature fix always applies.
Get-ChildItem (Join-Path $root 'GBeam.Windows\obj') -Recurse -Filter apphost.exe -ErrorAction SilentlyContinue |
    Remove-Item -Force -ErrorAction SilentlyContinue

& $dotnet build $project -c Release -p:Platform=x64 -r win-x64 -nologo -v minimal `
    -p:AppxPackageSigningEnabled=true `
    -p:PackageCertificateKeyFile= `
    -p:PackageCertificateThumbprint=$($cert.Thumbprint) `
    -p:AppxBundle=Always `
    -p:AppxBundlePlatforms=x64
if ($LASTEXITCODE -ne 0) { throw "Build failed with exit code $LASTEXITCODE" }

$package = Get-ChildItem -Path (Join-Path $root 'GBeam.Windows\AppPackages') -Recurse `
        -Include "*_$($version)_x64.msixbundle", "*_$($version)_x64.msix" |
    Sort-Object LastWriteTime -Descending | Select-Object -First 1
if (-not $package) { throw "No package produced for version $version" }

# ---------------------------------------------------------------- install
Get-Process GBeam.Windows -ErrorAction SilentlyContinue | Stop-Process -Force
Write-Host "Installing $($package.Name)" -ForegroundColor Cyan
Add-AppxPackage -Path $package.FullName -ForceApplicationShutdown

$installed = Get-AppxPackage -Name $packageName
if (-not $installed -or $installed.Version -ne $version) {
    throw "Install did not take: expected $version, found '$($installed.Version)'."
}

Write-Host "Installed $($installed.PackageFullName)" -ForegroundColor Green

if (-not $NoLaunch) {
    Start-Process "shell:AppsFolder\$($installed.PackageFamilyName)!App"
}
