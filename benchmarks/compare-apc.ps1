param(
    [Parameter(Mandatory)] [string] $Baseline,
    [string] $Candidate = (Join-Path $PSScriptRoot '../bin/pawncc.exe'),
    [Parameter(Mandatory)] [string] $OutputDirectory,
    [string] $Source = (Join-Path $PSScriptRoot 'samp-large-project/gamemodes/big_test.pwn'),
    [string] $Include = (Join-Path $PSScriptRoot 'samp-large-project/include'),
    [string[]] $ExtraFlags = @(),
    [ValidateRange(1,100)] [int] $Runs = 5,
    [switch] $Raw
)

$ErrorActionPreference = 'Stop'
$sourceFile = (Resolve-Path -LiteralPath $Source).Path
$includeDir = (Resolve-Path -LiteralPath $Include).Path
$root = New-Item -ItemType Directory -Force -Path $OutputDirectory
$runDir = New-Item -ItemType Directory -Path (Join-Path $root ([guid]::NewGuid().ToString('N')))
$builds = @{
    baseline = (Resolve-Path -LiteralPath $Baseline).Path
    candidate = (Resolve-Path -LiteralPath $Candidate).Path
}
$compact = if ($Raw) {'-C-'} else {'-C+'}
$expectedHash = $null
$results = foreach ($run in 0..$Runs) {
    $order = if ($run % 2 -eq 0) {@('baseline','candidate')} else {@('candidate','baseline')}
    foreach ($build in $order) {
        $amx = Join-Path $runDir "$build-$run.amx"
        $timer = [Diagnostics.Stopwatch]::StartNew()
        $messages = (& $builds[$build] $sourceFile "-i$includeDir" "-o$amx" '-p' @ExtraFlags '-O1' '-d1' $compact 2>&1 | Out-String)
        $exitCode = $LASTEXITCODE
        $timer.Stop()
        if ($exitCode -ne 0 -or !(Test-Path -LiteralPath $amx)) {
            throw "$build run $run failed (exit $exitCode). $messages"
        }
        $bytes = [IO.File]::ReadAllBytes($amx)
        if ($bytes.Length -lt 56 -or $bytes[6] -ne 8 -or $bytes[7] -ne 8) {
            throw "$build run $run did not emit an AMX 8/8 image."
        }
        $hash = (Get-FileHash -LiteralPath $amx).Hash
        if (!$expectedHash) {$expectedHash = $hash}
        if ($hash -ne $expectedHash) {throw "The AMX changed. Images are in $runDir."}
        if ($run -gt 0) {
            [pscustomobject]@{ Run=$run; Build=$build; Seconds=$timer.Elapsed.TotalSeconds; Bytes=$bytes.Length; SHA256=$hash }
        }
        Remove-Item -LiteralPath $amx
    }
}
$results | Export-Csv (Join-Path $runDir 'results.csv')
foreach ($build in 'baseline','candidate') {
    $times = @($results | Where-Object Build -eq $build | Select-Object -ExpandProperty Seconds | Sort-Object)
    $lower = [math]::Floor(($times.Count-1)/2)
    $upper = [math]::Ceiling(($times.Count-1)/2)
    $median = ($times[$lower]+$times[$upper])/2
    "{0} median {1:F3} s (min {2:F3}, max {3:F3})" -f $build,$median,$times[0],$times[-1]
}
"CSV: $(Join-Path $runDir 'results.csv')"
