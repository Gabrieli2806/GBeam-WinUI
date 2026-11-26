# Prints one line per run from runs\<label>\summary.json. Spike tooling.
param([Parameter(Mandatory)][string[]]$Labels)

$runs = Join-Path (Split-Path $PSScriptRoot -Parent) 'runs'
$rows = foreach ($label in $Labels) {
    $path = Join-Path $runs "$label\summary.json"
    if (-not (Test-Path $path)) { Write-Warning "No summary for $label"; continue }
    $j = Get-Content $path -Raw | ConvertFrom-Json
    [pscustomobject]@{
        run        = $label
        codec      = $j.codec
        out        = "$($j.outputWidth)x$($j.outputHeight)"
        vsr        = $j.vsrRequested
        frames     = $j.framesRendered
        fps        = $j.renderedFps
        lost       = $j.framesLostNetwork
        decErr     = $j.decodeErrors
        decodeAvg  = $j.decodeMs.avg
        decodeP99  = $j.decodeMs.p99
        gpuAvg     = $j.gpuCompleteMs.avg
        gpuP99     = $j.gpuCompleteMs.p99
        clientAvg  = $j.clientTotalMs.avg
        clientP99  = $j.clientTotalMs.p99
        cpuPct     = $j.cpuPercentOfOneCore
        ramMb      = $j.workingSetAvgMb
        privateMb  = $j.privateBytesAvgMb
    }
}
$rows | Format-Table -AutoSize | Out-String -Width 250
