param([string] $OverlayPath, [string] $Dwarfs, [string] $MkDwarfs,
      [uint16] $FixtureOwner, [uint16] $FixtureGroup, [string] $WorkDir, [string] $ResultPath)
$ErrorActionPreference = 'Stop'
$null = [IO.Directory]::CreateDirectory($WorkDir)
$probe = Join-Path $WorkDir 'large-directory.exe'
& cl.exe /nologo /utf-8 /O2 /W3 (Join-Path $PSScriptRoot 'native/large-directory.c') "/Fo:$(Join-Path $WorkDir 'large-directory.obj')" "/Fe:$probe"
if ($LASTEXITCODE -ne 0) { throw 'Could not build large-directory probe' }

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
                                [string] $Upper = '', [switch] $Merged) {
    $tag = "large-dir-$Arm-$Round"
    $mount = if ($Upper) { Join-Path $root $tag } else { $Lower }
    $ready = Join-Path $mount 'ready.txt'
    $options = if ($Merged) { 'merged' } else { 'single' }
    $process = $null
    $peakGrowth = $null
    try {
        if ($Upper) {
            $process = Start-Filesystem $OverlayPath @('-l', $Lower, '-u', $Upper, '-m', $tag)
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
            arm = $Arm; round = $Round; entries = [long]$sample.entries
            first_ms = $sample.first_ms; full_ms = $sample.full_ms; peak_ws_growth_mib = $peakGrowth
        })
        Write-Host "LARGE-DIR $Arm round=$Round entries=$($sample.entries) first_ms=$($sample.first_ms) full_ms=$($sample.full_ms) peak_ws_growth_mib=$peakGrowth"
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
if ($rows.Count -ne 18) { throw 'Incomplete large-directory benchmark' }
$rows | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
