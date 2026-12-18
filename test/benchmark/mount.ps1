[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $OverlayPath,
    [Parameter(Mandatory)] [string] $Dwarfs,
    [Parameter(Mandatory)] [string] $MkDwarfs,
    [Parameter(Mandatory)] [string] $Sdk,
    [Parameter(Mandatory)] [uint16] $FixtureOwner,
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $ResultPath,
    [hashtable] $BenchmarkSummary,
    [switch] $Extended
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../../scripts/download.ps1')
# After atomic copy-up and before the three open/lookup optimizations.
$baselineRef = $env:BENCHMARK_BASELINE
if (!$baselineRef) { $baselineRef = '79d93e62b9f93c66f261cd48c304d425dbc63e76' }
if ($baselineRef -notmatch '^[0-9a-fA-F]{40}$') { throw 'Benchmark baseline must be a full commit SHA' }
if ($BenchmarkSummary) { $BenchmarkSummary.Baseline = $baselineRef }
$null = [IO.Directory]::CreateDirectory($WorkDir)
$baseline = Join-Path $WorkDir 'baseline.exe'
$fixture = Join-Path $WorkDir 'fixture'
$image = Join-Path $WorkDir 'bench.dwarfs'
$probe = Join-Path $fixture 'open-read.exe'
$null = [IO.Directory]::CreateDirectory($fixture)

function Start-BenchProcess([string] $Exe, [string[]] $Arguments, [string] $Directory, [switch] $Capture) {
    $info = [Diagnostics.ProcessStartInfo]::new($Exe)
    $info.UseShellExecute = $false
    $info.WorkingDirectory = $Directory
    $info.RedirectStandardOutput = $Capture
    foreach ($arg in $Arguments) { $info.ArgumentList.Add($arg) }
    [Diagnostics.Process]::Start($info)
}

function Wait-BenchMount($Process, [string] $RootDir) {
    $deadline = (Get-Date).AddSeconds(20)
    $ready = [IO.Path]::Combine($RootDir, 'open-read.exe')
    while (![IO.File]::Exists($ready)) {
        if ($Process.HasExited -or (Get-Date) -ge $deadline) { throw "Could not mount $RootDir" }
        Start-Sleep -Milliseconds 150
    }
}

function Get-Sample([string] $Workload, [string] $MountPath, [int] $Round = 0) {
    $isApp = $Workload -eq 'app-full'
    $exe = if ($isApp) { Join-Path $MountPath 'packaged\bin\x64\fixture-app.exe' }
        elseif ($Workload -eq 'startup') { Join-Path $MountPath 'open-read.exe' } else { $probe }
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $arguments = @(if ($isApp) { 'full' } else { $Workload })
    if ($Workload -in @('copy-up', 'copy-deep', 'copy-boundary')) { $arguments += [string]$Round }
    $sampleDir = if ($isApp) { $WorkDir } else { $MountPath }
    $process = Start-BenchProcess $exe $arguments $sampleDir -Capture:($Workload -ne 'startup')
    try {
        if (!$process.WaitForExit(45000)) { throw "Benchmark timed out: $Workload on $MountPath" }
        $watch.Stop()
        if ($process.ExitCode -ne 0) { throw "Benchmark failed ($($process.ExitCode)): $Workload on $MountPath" }
        if ($isApp) {
            if ($process.StandardOutput.ReadToEnd().Trim() -notmatch '^\d+(,\d+){4}$') {
                throw 'Packaged resource profile did not produce valid measurements'
            }
            return $watch.Elapsed.TotalMilliseconds
        }
        if ($Workload -ne 'startup') {
            return ([long] $process.StandardOutput.ReadToEnd().Trim()) / 1000.0
        }
        $watch.Elapsed.TotalMilliseconds
    } finally {
        if (!$process.HasExited) { $process.Kill($true) }
        $process.Dispose()
    }
}

function Get-Median([double[]] $Values) {
    $sorted = @($Values | Sort-Object)
    $middle = [int][Math]::Floor($sorted.Count / 2)
    if ($sorted.Count % 2) { return $sorted[$middle] }
    ($sorted[$middle - 1] + $sorted[$middle]) / 2.0
}

function New-UpperOpenFixture([string] $Root, [string] $Kind, [bool] $UpperPayload) {
    $data = [byte[]]::new(128)
    for ($folder = 0; $folder -lt 8; $folder++) {
        $dir = Join-Path $Root ("$Kind\d{0:D2}" -f $folder)
        $null = [IO.Directory]::CreateDirectory($dir)
        $data[63] = [byte]$folder
        for ($i = 0; $i -lt 64; $i++) {
            $index = 64 * $folder + $i
            $value = $index % 256
            if ($UpperPayload) { $value = $value -bxor 0x80 }
            $data[0] = [byte]$value
            [IO.File]::WriteAllBytes((Join-Path $dir ('f{0:D4}.txt' -f $index)), $data)
        }
    }
}

function New-LargeEnumFixture([string] $Root, [string] $Kind, [bool] $Upper) {
    $dir = [IO.Directory]::CreateDirectory((Join-Path $Root $Kind)).FullName
    $bytes = if ($Upper) { [byte[]]::new(256) } else { [byte[]]::new(128) }
    $step = if ($Upper -and $Kind -eq 'enum-merged') { 2 } else { 1 }
    for ($i = 0; $i -lt 8192; $i += $step) {
        [IO.File]::WriteAllBytes((Join-Path $dir ('f{0:D5}.bin' -f $i)), $bytes)
    }
    if ($Upper -and $Kind -eq 'enum-merged') {
        $markerName = ([string][char]0xF03A) + 'whiteout' + [char]0xF02E
        $markers = [IO.Directory]::CreateDirectory((Join-Path $dir $markerName)).FullName
        for ($i = 0; $i -lt 1024; $i++) {
            [IO.File]::WriteAllBytes((Join-Path $dir ('u{0:D5}.bin' -f $i)), $bytes)
            [IO.File]::WriteAllBytes((Join-Path $markers ('f{0:D5}.bin' -f ($i * 8 + 1))), [byte[]]::new(0))
        }
    }
}

$archive = Join-Path $WorkDir 'baseline.zip'
$checkout = Join-Path $WorkDir 'baseline-src'
Get-VerifiedDownload -Uri "https://github.com/TRSSo/WinFsp-OverlayFS/archive/$baselineRef.zip" -Path $archive
Expand-Archive -LiteralPath $archive -DestinationPath $checkout -Force
$roots = @(Get-ChildItem -LiteralPath $checkout -Directory)
if ($roots.Count -ne 1) { throw 'Expected one source directory in benchmark baseline archive' }
$source = Join-Path $roots[0].FullName 'src/ovlfs.c'
if (!(Test-Path -LiteralPath $source -PathType Leaf)) {
    $source = Join-Path $roots[0].FullName 'ovlfs.c'
}
if (!(Test-Path -LiteralPath $source -PathType Leaf)) {
    throw "No OverlayFS source entry point in baseline $baselineRef"
}
$baselineSupportsBatch = Select-String -LiteralPath $source -Pattern '--batch-lower-parents' -SimpleMatch -Quiet
if ($BenchmarkSummary) { $BenchmarkSummary.BaselineBatch = $baselineSupportsBatch }
& cl.exe /nologo /utf-8 /O2 /W3 /I (Join-Path $Sdk 'inc') $source "/Fo:$(Join-Path $WorkDir 'baseline.obj')" /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$baseline"
if ($LASTEXITCODE -ne 0) { throw 'Baseline build failed' }
# Same current sources and optimization flags; only the copy buffer changes.
$sourceDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../src')).Path
$entry = Get-Content -LiteralPath (Join-Path $sourceDir 'ovlfs.c') -Raw
$define = [regex]'(?m)^#define COPY_BUF_SIZE [^\r\n]+'
if ($define.Matches($entry).Count -ne 1 -or
    $define.Match($entry).Value -ne '#define COPY_BUF_SIZE (1024 * 1024)' -or
    $entry -notmatch '(?m)^#define OVL_EA_CAPACITY \(64 \* 1024\)\r?$') {
    throw 'Review the 64 KiB copy buffer comparison for the current buffer and EA limits'
}
$copy64Source = Join-Path $WorkDir 'copy64.c'
$copy64 = Join-Path $WorkDir 'copy64.exe'
Set-Content -LiteralPath $copy64Source -Value ($define.Replace($entry, '#define COPY_BUF_SIZE (64 * 1024)')) -NoNewline -Encoding utf8NoBOM
& cl.exe /nologo /utf-8 /O2 /W3 /I (Join-Path $Sdk 'inc') /I $sourceDir $copy64Source "/Fo:$(Join-Path $WorkDir 'copy64.obj')" /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$copy64"
if ($LASTEXITCODE -ne 0) { throw '64 KiB copy buffer comparison build failed' }
& cl.exe /nologo /O2 /W3 (Join-Path $PSScriptRoot 'native/open-read.c') "/Fo:$(Join-Path $WorkDir 'open-read.obj')" "/Fe:$probe"
if ($LASTEXITCODE -ne 0) { throw 'Fixture build failed' }

$bytes = [byte[]]::new(128)
$oneParent = [IO.Directory]::CreateDirectory((Join-Path $fixture 'shallow')).FullName
for ($folder = 0; $folder -lt 32; $folder++) {
    $dir = Join-Path $fixture ('files\d{0:D2}' -f $folder)
    $null = [IO.Directory]::CreateDirectory($dir)
    $bytes[63] = [byte]$folder
    for ($offset = 0; $offset -lt 64; $offset++) {
        $index = $folder * 64 + $offset
        $bytes[0] = [byte]($index % 256)
        $name = 'f{0:D4}.txt' -f $index
        [IO.File]::WriteAllBytes((Join-Path $dir $name), $bytes)
        if ($folder -lt 8) {
            [IO.File]::WriteAllBytes((Join-Path $fixture ('root{0:D4}.txt' -f $index)), $bytes)
            [IO.File]::WriteAllBytes((Join-Path $oneParent $name), $bytes)
            foreach ($walk in @('depth3\a', 'depth4\a\b')) {
                $walkDir = Join-Path $fixture (Join-Path $walk ('d{0:D2}' -f $folder))
                if ($offset -eq 0) { $null = [IO.Directory]::CreateDirectory($walkDir) }
                [IO.File]::WriteAllBytes((Join-Path $walkDir $name), $bytes)
            }
            $deepDir = Join-Path $fixture ('deep\a\b\c\d{0:D2}' -f $folder)
            if ($offset -eq 0) { $null = [IO.Directory]::CreateDirectory($deepDir) }
            [IO.File]::WriteAllBytes((Join-Path $deepDir $name), $bytes)
        }
    }
}
New-UpperOpenFixture $fixture 'upper-shadow' $false
New-LargeEnumFixture $fixture 'enum-merged' $false
# A different lower-only batch for warmup and each measured copy-up sample.
$bytes[63] = 0
foreach ($layout in @('copy', 'copy-deep\a\b\c\d\e')) {
    for ($round = 0; $round -le 5; $round++) {
        $dir = Join-Path $fixture ("$layout\r{0:D2}" -f $round)
        $null = [IO.Directory]::CreateDirectory($dir)
        for ($i = 0; $i -lt 64; $i++) {
            $bytes[0] = [byte]$i
            [IO.File]::WriteAllBytes((Join-Path $dir ('f{0:D4}.txt' -f $i)), $bytes)
        }
    }
}
# Include empty and boundary-sized dense files without relying on filesystem
# compression or sparsity; exercise both ends of the adaptive buffer range.
$boundarySizes = @(0, (64KB - 1), 64KB, (64KB + 1), (1MB - 1), 1MB, (1MB + 1))
$boundaryBytes = [byte[]]::new(1MB + 1)
[Random]::new(31).NextBytes($boundaryBytes)
# Make the final original byte visibly different from the probe's 0xA5 write.
for ($group = 1; $group -lt $boundarySizes.Count; $group++) {
    $boundaryBytes[$boundarySizes[$group] - 1] = 0x5A
}
for ($round = 0; $round -le 5; $round++) {
    $dir = Join-Path $fixture ('copy-boundary\r{0:D2}' -f $round)
    $null = [IO.Directory]::CreateDirectory($dir)
    for ($group = 0; $group -lt $boundarySizes.Count; $group++) {
        for ($i = 0; $i -lt 4; $i++) {
            $file = [IO.File]::Create((Join-Path $dir ('s{0}-{1}.bin' -f $group, $i)))
            try { $file.Write($boundaryBytes, 0, $boundarySizes[$group]) }
            finally { $file.Dispose() }
        }
    }
}
# Deterministic, nonzero fixture. Repeat the same payload layout on every arm.
$block = [byte[]]::new(1MB)
$random = [Random]::new(42)
$stream = [IO.File]::Create((Join-Path $fixture 'sequential.bin'))
try {
    for ($i = 0; $i -lt 16; $i++) {
        $random.NextBytes($block)
        $block[0] = [byte]$i
        $block[-1] = [byte](255 - $i)
        $stream.Write($block, 0, $block.Length)
    }
} finally {
    $stream.Dispose()
}
$attributeLinks = Join-Path $fixture 'attribute-probe\links'
$null = [IO.Directory]::CreateDirectory($attributeLinks)
$null = [IO.Directory]::CreateDirectory((Join-Path $fixture 'attribute-probe\target'))
for ($i = 0; $i -lt 8; $i++) {
    $null = [IO.Directory]::CreateSymbolicLink((Join-Path $attributeLinks ('a{0:D2}' -f $i)), '..\target')
    $null = [IO.File]::CreateSymbolicLink((Join-Path $attributeLinks ('m{0:D2}' -f $i)), '..\missing.txt')
}
$parentFixture = [IO.Directory]::CreateDirectory((Join-Path $fixture 'parent-query\hidden\a\b\c')).FullName
[IO.File]::WriteAllText((Join-Path $parentFixture 'child.txt'), 'lower hidden child')
[IO.File]::WriteAllText((Join-Path $fixture 'attribute-probe\target\parent-query.txt'), 'direct lower target')
$parentNested = [IO.Directory]::CreateDirectory((Join-Path $fixture 'attribute-probe\target\nested')).FullName
[IO.File]::WriteAllText((Join-Path $parentNested 'parent-query.txt'), 'direct nested target')
$shadowParent = [IO.Directory]::CreateDirectory((Join-Path $fixture 'shadow-parent\a\b')).FullName
[IO.File]::WriteAllText((Join-Path $shadowParent 'entry.txt'), 'lower child')
$metadata = [IO.Directory]::CreateDirectory((Join-Path $fixture 'meta-query')).FullName
[IO.File]::WriteAllText((Join-Path $metadata 'value.bin'), 'metadata payload')
& (Join-Path $PSScriptRoot 'app-launch.ps1') -WorkDir $WorkDir -Fixture $fixture

& $MkDwarfs -i $fixture -o $image '--chmod=u+wx' "--set-owner=$FixtureOwner" "--set-group=$FixtureOwner"
if ($LASTEXITCODE -ne 0) { throw 'Benchmark image creation failed' }

$processes = [Collections.Generic.List[Diagnostics.Process]]::new()
$samples = [Collections.Generic.List[object]]::new()
try {
    $mounts = [ordered]@{
        direct = Join-Path $WorkDir 'lower'
        baseline = Join-Path $WorkDir 'baseline-mount'
        current = Join-Path $WorkDir 'current-mount'
        copy64 = Join-Path $WorkDir 'copy64-mount'
    }
    $child = Start-BenchProcess $Dwarfs @($image, 'lower', '-o', 'case_insensitive') $WorkDir
    $processes.Add($child)
    Wait-BenchMount $child $mounts.direct
    if (![IO.File]::Exists((Join-Path $mounts.direct 'FILES\D00\F0000.TXT'))) {
        throw 'Benchmark DwarFS lower did not mount case-insensitively'
    }
    Write-Host 'PASS benchmark DwarFS lower case-insensitive lookup'
    & (Join-Path $PSScriptRoot 'path-attributes.ps1') -WorkDir $WorkDir -Ntfs $fixture `
        -Dwarfs $mounts.direct -ResultPath ([IO.Path]::ChangeExtension($ResultPath, '.profile-attributes.csv'))
    & (Join-Path $PSScriptRoot 'backing-open.ps1') -WorkDir $WorkDir -Ntfs $fixture `
        -Dwarfs $mounts.direct -ResultPath ([IO.Path]::ChangeExtension($ResultPath, '.profile-backing-open.csv'))
    & (Join-Path $PSScriptRoot 'handle-metadata.ps1') -Sdk $Sdk -WorkDir $WorkDir -Ntfs $fixture `
        -Dwarfs $mounts.direct -ResultPath ([IO.Path]::ChangeExtension($ResultPath, '.profile-handle-metadata.csv'))
    foreach ($name in @('baseline', 'current')) {
        $upper = Join-Path $WorkDir "$name-upper"
        $null = [IO.Directory]::CreateDirectory($upper)
        New-UpperOpenFixture $upper 'upper-only' $true
        New-UpperOpenFixture $upper 'upper-shadow' $true
        New-LargeEnumFixture $upper 'enum-upper' $true
        New-LargeEnumFixture $upper 'enum-merged' $true
        $exe = if ($name -eq 'baseline') { $baseline } else { $OverlayPath }
        $argsForMount = @('-l', $mounts.direct, '-u', $upper, '-m', "$name-mount")
        if ($name -eq 'current' -or $baselineSupportsBatch) { $argsForMount += '--batch-lower-parents' }
        $child = Start-BenchProcess $exe $argsForMount $WorkDir
        $processes.Add($child)
        Wait-BenchMount $child $mounts[$name]
    }

    $upper64 = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'copy64-upper')).FullName
    $child = Start-BenchProcess $copy64 @('-l', $mounts.direct, '-u', $upper64, '-m', 'copy64-mount', '--batch-lower-parents') $WorkDir
    $processes.Add($child)
    Wait-BenchMount $child $mounts.copy64

    $workloads = [ordered]@{
        batch      = @{ Rounds = 9;  Units = 2048; Unit = 'files' }
        startup    = @{ Rounds = 15; Units = 1;    Unit = 'launch' }
        depth0     = @{ Rounds = 6;  Units = 512;  Unit = 'files' }
        depth1     = @{ Rounds = 6;  Units = 512;  Unit = 'files' }
        depth2     = @{ Rounds = 6;  Units = 512;  Unit = 'files' }
        deep       = @{ Rounds = 5;  Units = 512;  Unit = 'files' }
        missing    = @{ Rounds = 5;  Units = 512;  Unit = 'lookups' }
        enumerate  = @{ Rounds = 5;  Units = 2048; Unit = 'entries' }
        sequential = @{ Rounds = 5;  Units = 16;   Unit = 'MiB' }
        'copy-up'       = @{ Rounds = 5; Units = 64; Unit = 'files' }
        'copy-deep'     = @{ Rounds = 5; Units = 64; Unit = 'files' }
        'copy-boundary' = @{ Rounds = 5; Units = ($boundarySizes.Count * 4); Unit = 'files' }
        'upper-only'    = @{ Rounds = 6; Units = 512; Unit = 'files' }
        'upper-shadow'  = @{ Rounds = 6; Units = 512; Unit = 'files' }
        'enum-upper'    = @{ Rounds = 8; Units = 8192; Unit = 'entries' }
        'enum-merged'   = @{ Rounds = 8; Units = 8192; Unit = 'entries' }
    }
    Write-Host "BENCH baseline=$baselineRef current=$env:GITHUB_SHA startup_reads=32 read_cache=warm copy_up=fresh-paths-no-flush"
    foreach ($workload in $workloads.Keys) {
        $order = if ($workload -in @('copy-up', 'copy-boundary')) { @('baseline', 'current', 'copy64') }
                 elseif ($workload -in @('copy-deep', 'upper-only', 'upper-shadow', 'enum-upper', 'enum-merged')) { @('baseline', 'current') }
                 else { @('direct', 'baseline', 'current') }
        $spec = $workloads[$workload]
        foreach ($arm in $order) { $null = Get-Sample $workload $mounts[$arm] }
        $rounds = $spec.Rounds
        for ($round = 0; $round -lt $rounds; $round++) {
            for ($index = 0; $index -lt $order.Count; $index++) {
                $arm = $order[($round + $index) % $order.Count]
                $ms = Get-Sample $workload $mounts[$arm] (1 + $round)
                $samples.Add([pscustomobject]@{ workload = $workload; round = 1 + $round; order = 1 + $index; arm = $arm; milliseconds = $ms; units = $spec.Units; unit = $spec.Unit })
            }
        }
        foreach ($arm in $order) {
            $values = @($samples | Where-Object { $_.workload -eq $workload -and $_.arm -eq $arm } | ForEach-Object milliseconds)
            $min = ($values | Measure-Object -Minimum).Minimum
            $max = ($values | Measure-Object -Maximum).Maximum
            Write-Host ('BENCH {0} {1} n={2} median_ms={3:F3} min_ms={4:F3} max_ms={5:F3}' -f $workload, $arm, $values.Count, (Get-Median $values), $min, $max)
        }
    }
    # Verify actual upper publication outside the timed sample, and confirm that the lower source is unchanged at the write offset.
    foreach ($layout in @('copy', 'copy-deep\a\b\c\d\e')) {
        $checkArms = @('direct', 'baseline', 'current')
        if ($layout -eq 'copy') { $checkArms += 'copy64' }
        for ($round = 0; $round -le 5; $round++) {
            for ($i = 0; $i -lt 64; $i++) {
                $relative = "$layout\r{0:D2}\f{1:D4}.txt" -f $round, $i
                foreach ($arm in $checkArms) {
                    $root = if ($arm -eq 'direct') { $mounts.direct } else { Join-Path $WorkDir "$arm-upper" }
                    $data = [IO.File]::ReadAllBytes((Join-Path $root $relative))
                    $marker = if ($arm -eq 'direct') { 0 } else { 0xA5 }
                    if ($data.Length -ne 128 -or $data[0] -ne $i -or $data[63] -ne 0 -or $data[64] -ne $marker) {
                        throw "Unexpected copy-up contents: $arm $relative"
                    }
                }
            }
        }
    }
    # Check the entire payload, not only the expected EOF, after timing.
    $sha256 = [Security.Cryptography.SHA256]::Create()
    try {
        for ($group = 0; $group -lt $boundarySizes.Count; $group++) {
            $size = $boundarySizes[$group]
            $original = [Convert]::ToHexString($sha256.ComputeHash($boundaryBytes, 0, $size))
            $offset = [Math]::Max(0, $size - 1)
            $saved = $boundaryBytes[$offset]
            $boundaryBytes[$offset] = 0xA5
            $updated = [Convert]::ToHexString($sha256.ComputeHash($boundaryBytes, 0, [Math]::Max(1, $size)))
            $boundaryBytes[$offset] = $saved
            for ($round = 0; $round -le 5; $round++) {
                for ($i = 0; $i -lt 4; $i++) {
                    $relative = 'copy-boundary\r{0:D2}\s{1}-{2}.bin' -f $round, $group, $i
                    foreach ($arm in @('direct', 'baseline', 'current', 'copy64')) {
                        $root = if ($arm -eq 'direct') { $mounts.direct } else { Join-Path $WorkDir "$arm-upper" }
                        $expected = if ($arm -eq 'direct') { $original } else { $updated }
                        if ((Get-FileHash -LiteralPath (Join-Path $root $relative)).Hash -cne $expected) {
                            throw "Copy boundary hash mismatch: $arm $relative"
                        }
                    }
                }
            }
        }
    } finally {
        $sha256.Dispose()
    }
    Write-Host 'PASS copy-up boundary sizes / full payload and lower hashes'
    $samples | Export-Csv -LiteralPath $ResultPath -NoTypeInformation

    # A separate binary records Win32 call timings. Do not mix its
    # instrumented timings into the ordinary startup/batch measurements.

    $sources = @{
        baseline = Split-Path -Parent $source
        current = Join-Path $PSScriptRoot '../../src'
    }
    $profileBinaries = @{}
    foreach ($arm in @('baseline', 'current')) {
        $profileExe = Join-Path $WorkDir "$arm-open-profile.exe"
        # Historic baseline or standalone sweep builds may not have the native query.
        $profileFlags = @(if ($arm -eq 'current') { '/DOVL_PROFILE_NATIVE_PARENT' })
        & cl.exe /nologo /utf-8 /O2 /W3 @profileFlags /I (Join-Path $Sdk 'inc') /I $sources[$arm] (Join-Path $PSScriptRoot 'native/profile-open.c') "/Fo:$(Join-Path $WorkDir "$arm-open-profile.obj")" /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$profileExe"
        if ($LASTEXITCODE -ne 0) { throw "Profile build failed: $arm" }
        $profileBinaries[$arm] = $profileExe
    }

    $workloads['app-full'] = @{ Units = 128 }
    $profiles = [ordered]@{
        'app-default' = @('current', 'app-full')
        'app-batch' = @('current', 'app-full')
        batch = @('current', 'batch')
        depth0 = @('current', 'depth0')
        depth1 = @('current', 'depth1')
        depth2 = @('current', 'depth2')
        deep = @('current', 'deep')
        missing = @('current', 'missing')
        'copy-up-baseline' = @('baseline', 'copy-up')
        'copy-up-current' = @('current', 'copy-up')
        'copy-deep-baseline' = @('baseline', 'copy-deep')
        'copy-deep-current' = @('current', 'copy-deep')
        'copy-boundary-current' = @('current', 'copy-boundary')
        'upper-shadow-baseline' = @('baseline', 'upper-shadow')
        'upper-shadow-current'  = @('current', 'upper-shadow')
        'enum-merged-baseline'  = @('baseline', 'enum-merged')
        'enum-merged-current'   = @('current', 'enum-merged')
    }
    foreach ($label in $profiles.Keys) {
        $arm, $workload = $profiles[$label]
        $profileUpper = Join-Path $WorkDir "profile-$label-upper"
        $profileMount = Join-Path $WorkDir "profile-$label-mount"
        $profilePath = [IO.Path]::ChangeExtension($ResultPath, ".profile-$label.csv")
        $null = [IO.Directory]::CreateDirectory($profileUpper)
        if ($workload -eq 'upper-shadow') { New-UpperOpenFixture $profileUpper $workload $true }
        if ($workload -eq 'enum-merged') { New-LargeEnumFixture $profileUpper $workload $true }
        $token = [guid]::NewGuid().ToString('N')
        $commandName = "overlay-profile-command-$token"
        $ackName = "overlay-profile-ack-$token"
        $command = [Threading.EventWaitHandle]::new($false, 'AutoReset', $commandName)
        $ack = [Threading.EventWaitHandle]::new($false, 'AutoReset', $ackName)
        try {
            $profileArgs = @('-l', $mounts.direct, '-u', $profileUpper, '-m', "profile-$label-mount")
            if ($label -eq 'app-batch') { $profileArgs += '--batch-lower-parents' }
            $profileArgs += @($commandName, $ackName, $profilePath)
            $child = Start-BenchProcess $profileBinaries[$arm] $profileArgs $WorkDir
            $processes.Add($child)
            Wait-BenchMount $child $profileMount
            $null = Get-Sample $workload $profileMount
            $null = $command.Set()
            if (!$ack.WaitOne(5000)) { throw 'Profile did not start' }
            $traceSamples = @(1..3 | ForEach-Object { Get-Sample $workload $profileMount $_ })
            $null = $command.Set()
            if (!$ack.WaitOne(5000)) { throw 'Profile did not finish' }
            $profile = Import-Csv -LiteralPath $profilePath
            if ($workload -eq 'app-full') {
                $successful = [long]($profile | Where-Object category -eq 'ParentBatch.native_success').calls
                if (($label -eq 'app-batch' -and $successful -lt 384) -or
                    ($label -eq 'app-default' -and $successful -ne 0)) {
                    throw "Unexpected native parent query coverage: $label, $successful successes"
                }
            }
            $category = switch ($workload) {
                'copy-up' { 'Copy.publish_rename' }
                'copy-deep' { 'Copy.publish_rename' }
                'copy-boundary' { 'Copy.publish_rename' }
                'upper-shadow' { 'CreateFile.upper' }
                'enum-merged' { 'Callback.directory_inclusive' }
                'missing' { 'Callback.security_by_name_inclusive' }
                default { 'CreateFile.lower' }
            }
            # A repeated negative lookup can be cached above the user-mode callbacks.
            $minimum = switch ($workload) {
                'missing' { 1 }
                'enum-merged' { 3 }
                default { 3 * $workloads[$workload].Units }
            }
            if ([long]($profile | Where-Object category -eq $category).calls -lt $minimum) {
                throw "Profile did not cover the expected requests: $label"
            }
            if ($workload -in @('batch', 'deep', 'depth0', 'depth1', 'depth2')) {
                foreach ($detail in @('Open.lower_handle', 'SecurityByName.lower_handle')) {
                    $row = $profile | Where-Object category -eq $detail
                    if ([long]$row.calls -lt $minimum) {
                        throw "Lower open profile did not cover ${detail}: $label"
                    }
                }
            }
            if ($workload -eq 'depth0') {
                if (@($profile | Where-Object { $_.category -like '*.lower_parent_attrs' -and [long]$_.calls -gt 0 }).Count) {
                    throw 'Root-level reads unexpectedly walked lower ancestors'
                }
            }
            if ($workload -in @('batch', 'deep', 'depth1', 'depth2')) {
                foreach ($detail in @('Open.lower_parent_attrs', 'SecurityByName.lower_parent_attrs')) {
                    $row = $profile | Where-Object category -eq $detail
                    if ([long]$row.calls -lt $minimum) {
                        throw "Lower path profile did not cover ${detail}: $label"
                    }
                }
            }
            if ($workload -in @('copy-up', 'copy-deep')) {
                $sample = if ($workload -eq 'copy-up') { 'copy\r03\f0063.txt' }
                          else { 'copy-deep\a\b\c\d\e\r03\f0063.txt' }
                $data = [IO.File]::ReadAllBytes((Join-Path $profileUpper $sample))
                if ($data.Length -ne 128 -or $data[0] -ne 63 -or $data[64] -ne 0xA5) {
                    throw "Copy-up profiling did not publish the expected upper data: $label"
                }
            }
            Write-Host ("PROFILE {0} batches={1} operations_per_batch={2} diagnostic_median_ms={3:F3}" -f $label, $traceSamples.Count, $workloads[$workload].Units, (Get-Median $traceSamples))
            foreach ($row in ($profile | Sort-Object { [long]$_.ticks } -Descending)) {
                if ([long]$row.calls -eq 0) { continue }
                $ms = 1000.0 * [long]$row.ticks / [long]$row.frequency
                Write-Host ("PROFILE {0} calls={1} total_ms={2:F3} mean_us={3:F3}" -f $row.category, $row.calls, $ms, (1000 * $ms / [long]$row.calls))
            }
        } finally {
            $command.Dispose()
            $ack.Dispose()
        }
    }

    # Compare the same release binary with the manual flag off and on.
    $packagedUpper = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'packaged-default-upper')).FullName
    $packagedDefault = Join-Path $WorkDir 'packaged-default-mount'
    $packagedProcess = Start-BenchProcess $OverlayPath @('-l', $mounts.direct, '-u', $packagedUpper, '-m', 'packaged-default-mount') $WorkDir
    $processes.Add($packagedProcess)
    Wait-BenchMount $packagedProcess $packagedDefault
    $packagedMounts = [ordered]@{ direct = $mounts.direct; default = $packagedDefault; batch = $mounts.current }
    & (Join-Path $PSScriptRoot 'app-launch.ps1') -WorkDir $WorkDir -Mounts $packagedMounts `
        -ResultPath ([IO.Path]::ChangeExtension($ResultPath, '.profile-app-launch.csv'))

    & (Join-Path $PSScriptRoot 'app-mount-startup.ps1') -Dwarfs $Dwarfs -OverlayPath $OverlayPath `
        -Image $image -WorkDir (Join-Path $WorkDir 'fresh-app') `
        -ResultPath ([IO.Path]::ChangeExtension($ResultPath, '.profile-app-mount-startup.csv'))

    if ($Extended) {
        & (Join-Path $PSScriptRoot 'parent-root-change.ps1') -Dwarfs $Dwarfs -MkDwarfs $MkDwarfs `
            -WorkDir (Join-Path $WorkDir 'parent-root-change')

        & (Join-Path $PSScriptRoot 'parent-query.ps1') -Lower $mounts.direct -NtfsLower $fixture `
            -OverlayPath $OverlayPath -BaselinePath $baseline -Sdk $Sdk `
            -BaselineSupportsBatch:$baselineSupportsBatch `
            -CurrentMount $mounts.current -CurrentUpper (Join-Path $WorkDir 'current-upper') `
            -BaselineMount $mounts.baseline -BaselineUpper (Join-Path $WorkDir 'baseline-upper') `
            -WorkDir (Join-Path $WorkDir 'parent-query') `
            -ResultPath ([IO.Path]::ChangeExtension($ResultPath, '.profile-parent-depth.csv'))

        & (Join-Path $PSScriptRoot 'directory-batch.ps1') -OverlayPath $OverlayPath `
            -ProfilePath $profileBinaries.current -Lower $mounts.direct -Upper (Join-Path $WorkDir 'current-upper') `
            -Mount $mounts.current -Sdk $Sdk -WorkDir (Join-Path $WorkDir 'directory-batch') `
            -ResultPath ([IO.Path]::ChangeExtension($ResultPath, '.profile-directory-batch.csv'))
    }
} finally {
    for ($i = $processes.Count - 1; $i -ge 0; $i--) {
        $process = $processes[$i]
        if (!$process.HasExited) {
            $process.Kill($true)
            $null = $process.WaitForExit(5000)
        }
        $process.Dispose()
    }
}
