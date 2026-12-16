# Called by mount.ps1 while its validated benchmark fixtures are mounted.
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $OverlayPath,
    [Parameter(Mandatory)] [string] $ProfilePath,
    [Parameter(Mandatory)] [string] $Lower,
    [Parameter(Mandatory)] [string] $Upper,
    [Parameter(Mandatory)] [string] $Mount,
    [Parameter(Mandatory)] [string] $Sdk,
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $ResultPath
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../mount-process.ps1')
$null = [IO.Directory]::CreateDirectory($WorkDir)
$sourceDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../src')).Path
$implementation = Get-Content -LiteralPath (Join-Path $sourceDir 'directory-query.inc') -Raw
$capacity = [regex]'(?m)^  const DWORD Capacity = 64 \* 1024;(?=\r?$)'
if ($capacity.Matches($implementation).Count -ne 1) {
    throw 'Update the directory batch sweep to match its production baseline'
}

$sizes = @(32, 64, 128, 256)
$normal = @{ 64 = $OverlayPath }
$diagnostic = @{ 64 = $ProfilePath }
foreach ($size in $sizes | Where-Object { $_ -ne 64 }) {
    $variant = [IO.Directory]::CreateDirectory((Join-Path $WorkDir "src-$size")).FullName
    Copy-Item -LiteralPath (Join-Path $sourceDir 'ovlfs.c') -Destination $variant
    $source = Join-Path $variant 'ovlfs.c'
    Set-Content -LiteralPath (Join-Path $variant 'directory-query.inc') -Encoding utf8NoBOM -NoNewline -Value (
        $capacity.Replace($implementation, "  const DWORD Capacity = $size * 1024;"))
    foreach ($kind in @('normal', 'profile')) {
        $entry = if ($kind -eq 'normal') { $source } else { Join-Path $PSScriptRoot 'native/profile-open.c' }
        $output = Join-Path $WorkDir "dir-$kind-$size.exe"
        $object = Join-Path $WorkDir "dir-$kind-$size.obj"
        & cl.exe /nologo /utf-8 /O2 /W3 /I (Join-Path $Sdk 'inc') /I $variant /I $sourceDir $entry "/Fo:$object" /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$output"
        if ($LASTEXITCODE -ne 0) { throw "Directory batch build failed: $kind $size KiB" }
        if ($kind -eq 'normal') { $normal[$size] = $output } else { $diagnostic[$size] = $output }
    }
}

$mounts = @{ 64 = $Mount }
$servers = [Collections.Generic.List[Diagnostics.Process]]::new()
$results = [Collections.Generic.List[object]]::new()
try {
    foreach ($size in $sizes | Where-Object { $_ -ne 64 }) {
        $point = Join-Path $WorkDir "directory-$size"
        $process = Start-BenchProcess $normal[$size] @('-l', $Lower, '-u', $Upper, '-m', $point) $WorkDir
        $servers.Add($process)
        Wait-BenchMount $process $point
        $mounts[$size] = $point
    }

    foreach ($workload in @('enum-upper', 'enum-merged', 'enumerate')) {
        foreach ($size in $sizes) { $null = Get-Sample $workload $mounts[$size] }
        for ($round = 0; $round -lt 8; $round++) {
            for ($slot = 0; $slot -lt $sizes.Count; $slot++) {
                $size = $sizes[($round + $slot) % $sizes.Count]
                $elapsed = Get-Sample $workload $mounts[$size]
                $results.Add([pscustomobject]@{
                    workload = $workload; buffer_kib = $size; round = 1 + $round
                    order = 1 + $slot; milliseconds = $elapsed
                })
            }
        }
        foreach ($size in $sizes) {
            $ms = @($results | Where-Object { $_.workload -eq $workload -and $_.buffer_kib -eq $size } |
                ForEach-Object milliseconds)
            $range = $ms | Measure-Object -Minimum -Maximum
            Write-Host ('DIR-BATCH {0} {1}KiB n={2} median_ms={3:F3} min_ms={4:F3} max_ms={5:F3}' -f
                $workload, $size, $ms.Count, (Get-Median $ms), $range.Minimum, $range.Maximum)
        }
    }
} finally {
    for ($i = $servers.Count - 1; $i -ge 0; $i--) { Stop-Filesystem $servers[$i] }
}
$results | Export-Csv -LiteralPath $ResultPath -NoTypeInformation

# Compare actual backing query counts, separately from wall-clock timing.
foreach ($size in $sizes) {
    $point = Join-Path $WorkDir "profile-directory-$size"
    $raw = [IO.Path]::ChangeExtension($ResultPath, "$size-kib.csv")
    $suffix = [guid]::NewGuid().ToString('N')
    $commandName = "dir-batch-command-$suffix"
    $ackName = "dir-batch-ack-$suffix"
    $command = [Threading.EventWaitHandle]::new($false, 'AutoReset', $commandName)
    $ack = [Threading.EventWaitHandle]::new($false, 'AutoReset', $ackName)
    $process = $null
    try {
        $process = Start-BenchProcess $diagnostic[$size] @(
            '-l', $Lower, '-u', $Upper, '-m', $point, $commandName, $ackName, $raw
        ) $WorkDir
        Wait-BenchMount $process $point
        $null = Get-Sample 'enum-merged' $point
        $null = $command.Set()
        if (!$ack.WaitOne(5000)) { throw "Directory batch counters did not start: $size" }
        foreach ($repeat in 1..3) { $null = Get-Sample 'enum-merged' $point }
        $null = $command.Set()
        if (!$ack.WaitOne(5000)) { throw "Directory batch counters did not finish: $size" }
        $row = Import-Csv -LiteralPath $raw | Where-Object category -eq 'Enum.backing_query'
        if ([long]$row.calls -lt 3) { throw "Missing directory backing query counters: $size" }
        Write-Host ('DIR-BATCH-COUNT enum-merged {0}KiB scans=3 backing_calls={1} backing_ms={2:F3}' -f
            $size, $row.calls, (1000.0 * [long]$row.ticks / [long]$row.frequency))
    } finally {
        if ($process) { Stop-Filesystem $process }
        $command.Dispose()
        $ack.Dispose()
    }
}
