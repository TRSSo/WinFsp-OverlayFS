[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $OverlayPath,
    [Parameter(Mandatory)] [string] $Dwarfs,
    [Parameter(Mandatory)] [string] $MkDwarfs,
    [Parameter(Mandatory)] [string] $Sdk,
    [Parameter(Mandatory)] [uint16] $FixtureOwner,
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $ResultPath
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../mount-process.ps1')
$root = [IO.Directory]::CreateDirectory($WorkDir).FullName
$sourceDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../src')).Path
$entry = Get-Content -LiteralPath (Join-Path $sourceDir 'ovlfs.c') -Raw
$define = [regex]'(?m)^#define COPY_BUF_SIZE [^\r\n]+'
if ($define.Matches($entry).Count -ne 1 -or
    $define.Match($entry).Value -ne '#define COPY_BUF_SIZE (1024 * 1024)') {
    throw 'Update the benchmark baseline arm to match the production copy buffer'
}

$buffers = @(256, 1024, '1024-fixed', 4096, 8192)
$binaries = @{ 1024 = $OverlayPath }
foreach ($size in $buffers | Where-Object { $_ -ne 1024 }) {
    $source = Join-Path $root "buffer-$size.c"
    $binary = Join-Path $root "buffer-$size.exe"
    $obj = Join-Path $root "buffer-$size.obj"
    if ($size -eq '1024-fixed') {
        $start = [regex]'(?m)^#define COPY_START_SIZE OVL_EA_CAPACITY(?=\r?$)'
        if ($start.Matches($entry).Count -ne 1) { throw 'Expected the current adaptive copy buffer' }
        $variant = $start.Replace($entry, '#define COPY_START_SIZE COPY_BUF_SIZE')
    } else {
        $variant = $define.Replace($entry, "#define COPY_BUF_SIZE ($size * 1024)")
    }
    Set-Content -LiteralPath $source -Value $variant -NoNewline -Encoding utf8NoBOM
    & cl.exe /nologo /utf-8 /O2 /W3 /I (Join-Path $Sdk 'inc') /I $sourceDir $source "/Fo:$obj" /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$binary"
    if ($LASTEXITCODE -ne 0) { throw "Could not build the $size KiB benchmark variant" }
    $binaries[$size] = $binary
}
$probe = Join-Path $root 'copy-buffer-probe.exe'
& cl.exe /nologo /O2 /W3 (Join-Path $PSScriptRoot 'native/copy-buffer.c') "/Fo:$(Join-Path $root 'copy-buffer-probe.obj')" "/Fe:$probe"
if ($LASTEXITCODE -ne 0) { throw 'Could not build the large copy-up probe' }

# Each trial gets a fresh upper, but hits the same prewarmed lower image.
# Distinct pseudorandom data prevent deduplication from making the test tiny.
$fixture = [IO.Directory]::CreateDirectory((Join-Path $root 'seed')).FullName
$block = [byte[]]::new(1MB)
$random = [Random]::new(86231)
$original = @{}
$updated = @{}
for ($i = 0; $i -le 4; $i++) {
    $name = "large-$i.bin"
    $count = if ($i -eq 0) { 64 } else { 32 }
    $stream = [IO.File]::Create((Join-Path $fixture $name))
    $hash = [Security.Cryptography.IncrementalHash]::CreateHash([Security.Cryptography.HashAlgorithmName]::SHA256)
    try {
        for ($chunk = 1; $chunk -le $count; $chunk++) {
            $random.NextBytes($block)
            if ($chunk -eq $count) { $block[-1] = 0x5A }
            $stream.Write($block, 0, $block.Length)
            if ($chunk -eq $count) { $block[-1] = 0xA5 }
            $hash.AppendData($block)
        }
        $updated[$name] = [Convert]::ToHexString($hash.GetHashAndReset())
    } finally {
        $hash.Dispose()
        $stream.Dispose()
    }
    $original[$name] = (Get-FileHash -LiteralPath (Join-Path $fixture $name)).Hash
}
$image = Join-Path $root 'copy-buffer.dwarfs'
& $MkDwarfs -i $fixture -o $image '--chmod=u+w' "--set-owner=$FixtureOwner" "--set-group=$FixtureOwner"
if ($LASTEXITCODE -ne 0) { throw 'Could not build the large copy-up image' }

function Get-SweepMedian([double[]] $Values) {
    $sorted = @($Values | Sort-Object)
    $mid = [int][Math]::Floor($sorted.Count / 2)
    if ($sorted.Count % 2) { return $sorted[$mid] }
    ($sorted[$mid - 1] + $sorted[$mid]) / 2
}

function Assert-BufferHashes([string] $Directory, [string[]] $Names, [hashtable] $Expected) {
    foreach ($name in $Names) {
        if ((Get-FileHash -LiteralPath (Join-Path $Directory $name)).Hash -cne $Expected[$name]) {
            throw "Unexpected large copy-up payload: $Directory/$name"
        }
    }
}

$lower = Join-Path $root 'buffer-lower'
$dwarfsMount = Start-Filesystem $Dwarfs @($image, $lower, '-o', 'case_insensitive')
$results = [Collections.Generic.List[object]]::new()
try {
    Wait-Path (Join-Path $lower 'large-0.bin') $dwarfsMount
    Assert-BufferHashes $lower @($original.Keys) $original
    foreach ($workload in @('serial', 'parallel')) {
        $indices = if ($workload -eq 'serial') { @(0) } else { @(1..4) }
        $totalMiB = if ($workload -eq 'serial') { 64 } else { 128 }
        $names = @($indices | ForEach-Object { "large-$_.bin" })
        for ($round = 0; $round -lt $buffers.Count; $round++) {
            for ($slot = 0; $slot -lt $buffers.Count; $slot++) {
                $size = $buffers[($round + $slot) % $buffers.Count]
                $tag = "$workload-$round-$size"
                $upper = [IO.Directory]::CreateDirectory((Join-Path $root "upper-$tag")).FullName
                $mount = Join-Path $root "mount-$tag"
                $ready = Join-Path $mount $names[0]
                $process = $null
                try {
                    $process = Start-Filesystem $binaries[$size] @('-l', $lower, '-u', $upper, '-m', $mount)
                    Wait-Path $ready $process
                    $output = & $probe $mount $workload "$($process.Id)"
                    if ($LASTEXITCODE -ne 0) { throw "Large copy-up probe failed: $tag ($LASTEXITCODE)" }
                    $sample = $output | ConvertFrom-Csv
                    if (!$sample -or [long]$sample.microseconds -le 0 -or
                        [long]$sample.peak_commit -lt [long]$sample.idle_commit) {
                        throw "Invalid large copy-up sample: $tag"
                    }
                    # The probe has closed its handles, but the live filesystem
                    # can still be draining cleanup. Hash the published bytes
                    # after the server exits, outside the timed interval.
                    Stop-Filesystem $process
                    $process = $null
                    Wait-Path $ready $null -Unmounted
                    Assert-BufferHashes $upper $names $updated
                    $results.Add([pscustomobject]@{
                        workload = $workload
                        round = 1 + $round
                        order = 1 + $slot
                        buffer_kib = $size
                        transferred_mib = $totalMiB
                        milliseconds = [long]$sample.microseconds / 1000.0
                        mib_per_second = $totalMiB * 1000000.0 / [long]$sample.microseconds
                        idle_commit_bytes = [long]$sample.idle_commit
                        peak_commit_bytes = [long]$sample.peak_commit
                        commit_growth_mib = ([long]$sample.peak_commit - [long]$sample.idle_commit) / 1MB
                        idle_working_set_bytes = [long]$sample.idle_working_set
                        peak_working_set_bytes = [long]$sample.peak_working_set
                    })
                } finally {
                    if ($process) {
                        Stop-Filesystem $process
                        Wait-Path $ready $null -Unmounted
                    }
                    Remove-Item -LiteralPath $upper -Recurse -Force
                }
            }
        }
        foreach ($size in $buffers) {
            $samples = @($results | Where-Object { $_.workload -eq $workload -and $_.buffer_kib -eq $size })
            $rates = @($samples | ForEach-Object mib_per_second)
            $range = $rates | Measure-Object -Minimum -Maximum
            $growth = Get-SweepMedian @($samples | ForEach-Object commit_growth_mib)
            $peakWs = (Get-SweepMedian @($samples | ForEach-Object peak_working_set_bytes)) / 1MB
            Write-Host ('BUFFER {0} {1}KiB n={2} median_mib_s={3:F1} min_mib_s={4:F1} max_mib_s={5:F1} commit_growth_mib={6:F2} peak_ws_mib={7:F2}' -f
                $workload, $size, $samples.Count, (Get-SweepMedian $rates), $range.Minimum, $range.Maximum, $growth, $peakWs)
        }
    }
    Assert-BufferHashes $lower @($original.Keys) $original
    Write-Host 'PASS large copy-up buffer sweep / full upper payloads and unchanged lower hashes'
    $results | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
} finally {
    Stop-Filesystem $dwarfsMount
}
