# Runs the installed Moonlight for a fixed time with given settings, closes it cleanly and
# collects its own end-of-session statistics plus CPU and memory. Spike tooling.
param(
    [string]$HostName = 'GaboNow',
    [string]$App = 'Desktop',
    [string]$Codec = 'H.264',
    [int]$Seconds = 15,
    [string]$Label = 'cmp-moonlight-h264'
)

$exe = 'C:\Program Files\Moonlight Game Streaming\Moonlight.exe'
$out = Join-Path (Split-Path $PSScriptRoot -Parent) "runs\$Label"
New-Item -ItemType Directory -Force $out | Out-Null
$started = Get-Date

$arguments = @('stream', $HostName, $App, '--resolution', '1920x1080', '--fps', '60', '--bitrate', '20000',
               '--video-codec', $Codec, '--display-mode', 'windowed', '--vsync', '--no-frame-pacing', '--no-hdr')
$process = Start-Process -FilePath $exe -ArgumentList $arguments -PassThru

$workingSet = @(); $privateBytes = @()
$deadline = (Get-Date).AddSeconds($Seconds + 8)   # connecting takes a few seconds
$streamStart = $null
while ((Get-Date) -lt $deadline -and -not $process.HasExited) {
    Start-Sleep -Milliseconds 500
    $process.Refresh()
    if (-not $streamStart -and $process.MainWindowHandle -ne 0) { $streamStart = Get-Date }
    $workingSet += $process.WorkingSet64; $privateBytes += $process.PrivateMemorySize64
}
$cpuSeconds = 0; $wallSeconds = ((Get-Date) - $started).TotalSeconds
if (-not $process.HasExited) {
    $process.Refresh(); $cpuSeconds = $process.TotalProcessorTime.TotalSeconds
    [void]$process.CloseMainWindow()                  # same as closing the window: a clean stop
    if (-not $process.WaitForExit(15000)) { Write-Warning 'Moonlight did not close by itself; stopping it.'; $process.Kill() }
}

# Moonlight writes one log per run to the temp folder.
$log = Get-ChildItem $env:TEMP -Filter 'Moonlight-*.log' | Where-Object { $_.LastWriteTime -ge $started } |
       Sort-Object LastWriteTime -Descending | Select-Object -First 1
$stats = @()
if ($log) {
    Copy-Item $log.FullName (Join-Path $out 'moonlight.log') -Force
    $lines = Get-Content $log.FullName
    $index = ($lines | Select-String -Pattern 'Global video stats' | Select-Object -Last 1).LineNumber
    if ($index) { $stats = $lines[($index - 1)..([math]::Min($index + 14, $lines.Count - 1))] }
}

[pscustomobject]@{
    label               = $Label
    wallSeconds         = [math]::Round($wallSeconds, 1)
    cpuPercentOfOneCore = [math]::Round($cpuSeconds / $wallSeconds * 100, 1)
    workingSetAvgMb     = if ($workingSet) { [math]::Round(($workingSet | Measure-Object -Average).Average / 1MB, 1) } else { 0 }
    privateBytesAvgMb   = if ($privateBytes) { [math]::Round(($privateBytes | Measure-Object -Average).Average / 1MB, 1) } else { 0 }
    log                 = if ($log) { $log.Name } else { 'not found' }
} | ConvertTo-Json | Set-Content (Join-Path $out 'summary.json') -Encoding utf8

Get-Content (Join-Path $out 'summary.json')
'--- Moonlight end-of-session stats ---'
$stats
