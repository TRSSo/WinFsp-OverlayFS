param([string] $OverlayPath, [string] $Dwarfs, [string] $MkDwarfs,
      [uint16] $FixtureOwner, [uint16] $FixtureGroup, [string] $WorkDir, [string] $ResultPath,
      [string] $Sdk, [switch] $CompareHash, [switch] $CompareScratch)
$ErrorActionPreference = 'Stop'
$null = [IO.Directory]::CreateDirectory($WorkDir)
$probe = Join-Path $WorkDir 'large-directory.exe'
& cl.exe /nologo /utf-8 /O2 /W3 (Join-Path $PSScriptRoot 'native/large-directory.c') "/Fo:$(Join-Path $WorkDir 'large-directory.obj')" "/Fe:$probe"
if ($LASTEXITCODE -ne 0) { throw 'Could not build large-directory probe' }

if ($CompareHash) {
    $plusReport = Join-Path (Split-Path -Parent $ResultPath) 'windows-mount-bench.profile-fuse-readdir-plus.csv'
    & (Join-Path $PSScriptRoot 'dwarfs-readdir-plus.ps1') -Dwarfs $Dwarfs -MkDwarfs $MkDwarfs -Sdk $Sdk -Probe $probe `
        -FixtureOwner $FixtureOwner -FixtureGroup $FixtureGroup -WorkDir (Join-Path $WorkDir 'readdir-plus') -ResultPath $plusReport
}

# Build both arms with identical options. The cached arm uses the shipped
# source; the uncached arm reconstructs the old representation in scratch.
$hashServers = @{}
if ($CompareHash) {
    . (Join-Path $PSScriptRoot 'directory-variants.ps1')
    $sourceDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../src')).Path
    $cachedNames = [IO.File]::ReadAllText((Join-Path $sourceDir 'directory-names.inc')).Replace([string][char]13, '')
    foreach ($arm in @('uncached', 'cached')) {
        $scratch = [IO.Directory]::CreateDirectory((Join-Path $WorkDir "src-$arm")).FullName
        Copy-Item -LiteralPath (Join-Path $sourceDir 'ovlfs.c') -Destination $scratch
        $source = if ($arm -eq 'cached') { $cachedNames } else { Get-UncachedDirectoryNameSource $cachedNames }
        [IO.File]::WriteAllText((Join-Path $scratch 'directory-names.inc'), $source)
        $exe = Join-Path $WorkDir "large-dir-$arm.exe"
        & cl.exe /nologo /utf-8 /O2 /W3 /I (Join-Path $Sdk 'inc') /I $sourceDir (Join-Path $scratch 'ovlfs.c') `
            "/Fo:$(Join-Path $scratch 'ovlfs.obj')" /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$exe"
        if ($LASTEXITCODE -ne 0) { throw "Could not build large-directory hash arm: $arm" }
        $hashServers[$arm] = $exe
    }
}

if ($CompareScratch) {
    . (Join-Path $PSScriptRoot '../../scripts/download.ps1')
    $baseline = $env:BENCHMARK_BASELINE
    if ($baseline -notmatch '^[0-9a-fA-F]{40}$') { throw 'Directory scratch comparison needs a full baseline commit SHA' }
    $archive = Join-Path $WorkDir 'baseline.zip'
    $checkout = Join-Path $WorkDir 'baseline-src'
    Get-VerifiedDownload -Uri "https://github.com/TRSSo/WinFsp-OverlayFS/archive/$baseline.zip" -Path $archive
    Expand-Archive -LiteralPath $archive -DestinationPath $checkout
    $roots = @(Get-ChildItem -LiteralPath $checkout -Directory)
    if ($roots.Count -ne 1) { throw 'Expected one baseline source directory' }
    $sources = @{
        baseline = Join-Path $roots[0].FullName 'src/ovlfs.c'
        reuse = Join-Path $PSScriptRoot '../../src/ovlfs.c'
    }
    foreach ($arm in @('baseline', 'reuse')) {
        $exe = Join-Path $WorkDir "large-dir-$arm.exe"
        $obj = Join-Path $WorkDir "$arm.obj"
        & cl.exe /nologo /utf-8 /O2 /W3 /I (Join-Path $Sdk 'inc') $sources[$arm] "/Fo:$obj" /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$exe"
        if ($LASTEXITCODE -ne 0) { throw "Could not build directory scratch arm: $arm" }
        $hashServers[$arm] = $exe
    }
}

function New-DirectoryFixture([string] $Path, [switch] $MergedUpper) {
    $dir = [IO.Directory]::CreateDirectory((Join-Path $Path 'entries')).FullName
    $mode = if ($MergedUpper) { 'seed-upper' } else { 'seed' }
    & $probe $mode $dir
    if ($LASTEXITCODE -ne 0) { throw "Could not seed $mode large-directory fixture" }
}
$seed = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'seed')).FullName
$empty = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'empty')).FullName
$mergedDisk = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'merged-disk')).FullName
[IO.File]::WriteAllText((Join-Path $seed 'ready.txt'), 'ready')
New-DirectoryFixture $seed
New-DirectoryFixture $mergedDisk -MergedUpper
$image = Join-Path $WorkDir 'large-dir.dwarfs'
& $MkDwarfs -i $seed -o $image "--set-owner=$FixtureOwner" "--set-group=$FixtureGroup" '--chmod=u+w'
if ($LASTEXITCODE -ne 0) { throw 'Could not build large-directory DwarFS fixture' }
$hash = (Get-FileHash -LiteralPath $image).Hash
$rows = [Collections.Generic.List[object]]::new()

function Measure-LargeDirectory([string] $Arm, [int] $Round, [string] $Lower,
                                [string] $Upper = '', [switch] $Merged, [string] $Pair = '', [int] $Order = 0) {
    $tag = if ($Pair) { "large-dir-$Pair-$Arm-$Round" } else { "large-dir-$Arm-$Round" }
    $mount = if ($Upper) { Join-Path $root $tag } else { $Lower }
    $ready = Join-Path $mount 'ready.txt'
    $options = if ($Merged) { 'merged' } else { 'single' }
    $process = $null
    $peakGrowth = $null
    try {
        if ($Upper) {
            $exe = if ($CompareHash -or $CompareScratch) { $hashServers[$Arm] } else { $OverlayPath }
            $process = Start-Filesystem $exe @('-l', $Lower, '-u', $Upper, '-m', $tag)
            Wait-Path $ready $process
            $process.Refresh()
            $before = $process.PeakWorkingSet64
        }
        $result = & $probe $options (Join-Path $mount 'entries')
        if ($LASTEXITCODE -ne 0) { throw "Large directory probe failed for $tag" }
        $sample = $result | ConvertFrom-Csv
        if ($process) {
            $process.Refresh()
            $peakGrowth = ($process.PeakWorkingSet64 - $before) / 1MB
        }
        $rows.Add([pscustomobject]@{
            pair = $Pair; arm = $Arm; round = $Round; order = $Order; entries = [long]$sample.entries
            first_ms = $sample.first_ms; full_ms = $sample.full_ms; peak_ws_growth_mib = $peakGrowth
        })
        $label = if ($CompareHash) { "DWARFS-DIR-HASH $Pair $Arm" } elseif ($CompareScratch) { "DIR-SCRATCH $Pair $Arm" } else { "LARGE-DIR $Arm" }
        Write-Host "$label round=$Round entries=$($sample.entries) first_ms=$($sample.first_ms) full_ms=$($sample.full_ms) peak_ws_growth_mib=$peakGrowth"
    } finally {
        if ($process) {
            Stop-Filesystem $process
            Wait-Path $ready $null -Unmounted
        }
    }
}

$lower = Join-Path $root 'large-dir-lower'
$lowerReady = Join-Path $lower 'ready.txt'
$dwarfsProcess = Start-Filesystem $Dwarfs @($image, 'large-dir-lower', '-o', 'case_insensitive')
try {
    Wait-Path $lowerReady $dwarfsProcess
    Invoke-Memfs 'large-dir-memory' -Body {
        param($Memory)
        New-DirectoryFixture $Memory -MergedUpper
        if ($CompareHash -or $CompareScratch) {
            # Warm only the shared backing mount; each overlay sample gets a fresh process.
            $null = & $probe single (Join-Path $lower 'entries')
            if ($LASTEXITCODE -ne 0) { throw 'DwarFS hash fixture failed the direct control' }
            $cases = @(
                @{ Pair = 'direct-dwarfs'; Upper = ''; Merged = $false },
                @{ Pair = 'lower-only'; Upper = $empty; Merged = $false },
                @{ Pair = 'merged-ntfs'; Upper = $mergedDisk; Merged = $true },
                @{ Pair = 'merged-memfs'; Upper = $Memory; Merged = $true })
            $variants = if ($CompareScratch) { @('baseline', 'reuse') } else { @('uncached', 'cached') }
            # Alternate which build goes first within a pair, while rotating the workloads.
            foreach ($round in 1..6) {
                $order = 0
                for ($slot = 0; $slot -lt $cases.Count; ++$slot) {
                    $case = $cases[($round - 1 + $slot) % $cases.Count]
                    $arms = if (!$case.Upper) { @('direct') }
                            elseif ($round % 2) { $variants }
                            else { @($variants[1], $variants[0]) }
                    foreach ($arm in $arms) {
                        $order++
                        Measure-LargeDirectory $arm $round $lower $case.Upper -Merged:$case.Merged -Pair $case.Pair -Order $order
                    }
                }
            }
            return
        }
        $arms = @('direct-ntfs', 'direct-dwarfs', 'upper-only-ntfs', 'lower-only-dwarfs', 'merged-ntfs', 'merged-memfs')
        foreach ($round in 1..3) {
            for ($slot = 0; $slot -lt $arms.Count; ++$slot) {
                switch ($arms[($round - 1 + $slot) % $arms.Count]) {
                    'direct-ntfs' { Measure-LargeDirectory 'direct-ntfs' $round $seed }
                    'direct-dwarfs' { Measure-LargeDirectory 'direct-dwarfs' $round $lower }
                    'upper-only-ntfs' { Measure-LargeDirectory 'upper-only-ntfs' $round $empty $seed }
                    'lower-only-dwarfs' { Measure-LargeDirectory 'lower-only-dwarfs' $round $lower $empty }
                    'merged-ntfs' { Measure-LargeDirectory 'merged-ntfs' $round $lower $mergedDisk -Merged }
                    'merged-memfs' { Measure-LargeDirectory 'merged-memfs' $round $lower $Memory -Merged }
                }
            }
        }
    }
} finally {
    Stop-Filesystem $dwarfsProcess
}
Wait-Path $lowerReady $null -Unmounted
if ((Get-FileHash -LiteralPath $image).Hash -ne $hash) { throw 'Large directory DwarFS fixture changed' }
$expected = if ($CompareHash -or $CompareScratch) { 42 } else { 18 }
if ($rows.Count -ne $expected) { throw 'Incomplete large-directory benchmark' }
if ($CompareHash -or $CompareScratch) {
    $rows | Export-Csv -LiteralPath $ResultPath -NoTypeInformation

} else {
    $rows | Select-Object arm, round, entries, first_ms, full_ms, peak_ws_growth_mib |
        Export-Csv -LiteralPath $ResultPath -NoTypeInformation
}
