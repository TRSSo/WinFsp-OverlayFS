param([string] $OverlayPath, [string] $Dwarfs, [string] $MkDwarfs,
      [uint16] $FixtureOwner, [uint16] $FixtureGroup, [string] $WorkDir, [string] $ResultPath,
      [string] $Sdk, [switch] $CompareHash, [switch] $ComparePattern)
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
if ($ComparePattern) {
    $spellingFixture = [IO.Directory]::CreateDirectory((Join-Path $seed 'case-probe')).FullName
    [IO.File]::WriteAllText((Join-Path $spellingFixture 'entry-099999-abcdefghijklmnopqrstuvwxyz.dat'), '')
}
$image = Join-Path $WorkDir 'large-dir.dwarfs'
& $MkDwarfs -i $seed -o $image "--set-owner=$FixtureOwner" "--set-group=$FixtureGroup" '--chmod=u+w'
if ($LASTEXITCODE -ne 0) { throw 'Could not build large-directory DwarFS fixture' }
$hash = (Get-FileHash -LiteralPath $image).Hash
$rows = [Collections.Generic.List[object]]::new()
$patterns = [Collections.Generic.List[object]]::new()
$patternFailures = [Collections.Generic.List[string]]::new()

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
            $exe = if ($CompareHash) { $hashServers[$Arm] } else { $OverlayPath }
            $process = Start-Filesystem $exe @('-l', $Lower, '-u', $Upper, '-m', $tag)
            Wait-Path $ready $process
            $process.Refresh()
            $before = $process.PeakWorkingSet64
        }
        if ($ComparePattern) {
            $entryRoot = Join-Path $mount 'entries'
            $patternOutput = & $probe patterns $entryRoot
            $patternExit = $LASTEXITCODE
            if ($Round -eq 1) {
                $spelling = & $probe exact-spelling (Join-Path $mount 'case-probe')
                $spellingExit = $LASTEXITCODE
                foreach ($line in $spelling) { Write-Host "DIR-EXACT-CASE $Arm $line" }
                if ($spellingExit -ne 0) { $patternFailures.Add("${tag}: spelling diagnostic exit $spellingExit") }
            }
            if ($patternExit -ne 0) {
                $patternFailures.Add("${tag}: pattern probe exit $patternExit")
                return
            }
            $samples = @($patternOutput | ConvertFrom-Csv)
            if ($samples.Count -ne 4) { throw "Incomplete pattern results for $tag" }
            foreach ($sample in $samples) {
                $patterns.Add([pscustomobject]@{ arm = $Arm; round = $Round; pattern = $sample.pattern; search_ms = $sample.search_ms })
                Write-Host "DIR-PATTERN $Arm round=$Round pattern=$($sample.pattern) search_ms=$($sample.search_ms)"
            }
            return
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
        $label = if ($CompareHash) { "DWARFS-DIR-HASH $Pair $Arm" } else { "LARGE-DIR $Arm" }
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
        if ($CompareHash) {
            # Warm only the shared backing mount; each overlay sample gets a fresh process.
            $null = & $probe single (Join-Path $lower 'entries')
            if ($LASTEXITCODE -ne 0) { throw 'DwarFS hash fixture failed the direct control' }
            $cases = @(
                @{ Pair = 'direct-dwarfs'; Upper = ''; Merged = $false },
                @{ Pair = 'lower-only'; Upper = $empty; Merged = $false },
                @{ Pair = 'merged-ntfs'; Upper = $mergedDisk; Merged = $true },
                @{ Pair = 'merged-memfs'; Upper = $Memory; Merged = $true })
            # Alternate which build goes first within a pair, while rotating the workloads.
            foreach ($round in 1..6) {
                $order = 0
                for ($slot = 0; $slot -lt $cases.Count; ++$slot) {
                    $case = $cases[($round - 1 + $slot) % $cases.Count]
                    $arms = if (!$case.Upper) { @('direct') }
                            elseif ($round % 2) { @('uncached', 'cached') }
                            else { @('cached', 'uncached') }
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
if ($ComparePattern) {
    if ($patternFailures.Count) {
        throw ("Directory pattern checks failed: " + ($patternFailures -join '; '))
    }
    if ($patterns.Count -ne 72) { throw 'Incomplete paired directory pattern benchmark' }
    $patterns | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
    return
}
$expected = if ($CompareHash) { 42 } else { 18 }
if ($rows.Count -ne $expected) { throw 'Incomplete large-directory benchmark' }
if ($CompareHash) {
    $rows | Export-Csv -LiteralPath $ResultPath -NoTypeInformation

} else {
    $rows | Select-Object arm, round, entries, first_ms, full_ms, peak_ws_growth_mib |
        Export-Csv -LiteralPath $ResultPath -NoTypeInformation
}
