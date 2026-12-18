# Standalone experiment for the dedicated Windows job. All mounts and input
# changes are confined to isolated CI fixtures; neither driver is installed.
param([string] $WorkDir, [string] $SDK)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../mount-process.ps1')
. (Join-Path $PSScriptRoot '../../scripts/download.ps1')
$root = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'mounts')).FullName
$bin = Join-Path $SDK 'bin'
$env:PATH = "$bin;$env:PATH"
$driver = @{
    baseline = Join-Path $WorkDir 'baseline/dwarfs.exe'
    plus = Join-Path $WorkDir 'plus/dwarfs.exe'
}
foreach ($exe in $driver.Values) {
    if (!(Test-Path -LiteralPath $exe -PathType Leaf)) { throw "DwarFS build is missing: $exe" }
}
$overlay = Join-Path $WorkDir 'ovlfs.exe'
& (Join-Path $PSScriptRoot '../../scripts/build.ps1') -OutputPath $overlay -Sdk $SDK
$probe = Join-Path $WorkDir 'enumerate.exe'
& cl.exe /nologo /utf-8 /O2 /W3 (Join-Path $PSScriptRoot 'native/large-directory.c') "/Fo:$(Join-Path $WorkDir 'enumerate.obj')" "/Fe:$probe"
if ($LASTEXITCODE -ne 0) { throw 'Could not build large-directory probe' }

$archive = Join-Path $WorkDir $env:DWARFS_NAME
$tools = Join-Path $WorkDir 'release-tools'
Get-VerifiedDownload -Uri "https://github.com/mhx/dwarfs/releases/download/$env:DWARFS_VER/$env:DWARFS_NAME" `
    -Path $archive -Sha256 $env:DWARFS_SHA256
& 7z x $archive "-o$tools" -y
if ($LASTEXITCODE -ne 0) { throw 'Could not extract pinned image builder' }
$mkdwarfs = @(Get-ChildItem -LiteralPath $tools -Recurse -File -Filter 'mkdwarfs.exe')
if ($mkdwarfs.Count -ne 1) { throw 'Expected exactly one pinned mkdwarfs.exe' }

Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;
public static class DwarfsExperimentWinFsp {
    [DllImport("winfsp-x64.dll", ExactSpelling = true)]
    public static extern int FspPosixMapSidToUid(IntPtr sid, out uint uid);
}
'@
$admins = [Security.Principal.SecurityIdentifier]::new('S-1-5-32-544')
$sid = [byte[]]::new($admins.BinaryLength)
$admins.GetBinaryForm($sid, 0)
$pin = [Runtime.InteropServices.GCHandle]::Alloc($sid, 'Pinned')
try {
    [uint32] $owner = 0
    $mapResult = [DwarfsExperimentWinFsp]::FspPosixMapSidToUid($pin.AddrOfPinnedObject(), [ref]$owner)
    if ($mapResult -ne 0 -or $owner -gt [uint16]::MaxValue) { throw "Cannot map fixture owner: $mapResult / $owner" }
} finally { $pin.Free() }

function Seed-Large([string] $Top, [string] $SeedMode) {
    $entries = [IO.Directory]::CreateDirectory((Join-Path $Top 'entries')).FullName
    & $probe $SeedMode $entries
    if ($LASTEXITCODE -ne 0) { throw "Could not prepare $SeedMode ($entries)" }
}

$seed = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'image-fixture')).FullName
$metadata = [IO.Directory]::CreateDirectory((Join-Path $seed 'metadata')).FullName
$sub = [IO.Directory]::CreateDirectory((Join-Path $metadata 'Sub')).FullName
[IO.File]::WriteAllText((Join-Path $seed 'ready.txt'), 'ready')
[IO.File]::WriteAllText((Join-Path $metadata 'MixedCase.txt'), 'known file contents')
[IO.File]::WriteAllText((Join-Path $sub 'child.txt'), 'known directory contents')
$referenceTime = [datetime]::new(2023, 1, 2, 3, 4, 5, [DateTimeKind]::Utc)
[IO.File]::SetLastWriteTimeUtc((Join-Path $metadata 'MixedCase.txt'), $referenceTime)
# Keep this regular entry independent of both symlink targets for the trace.
[IO.File]::WriteAllText((Join-Path $metadata 'Unlinked.txt'), 'ordinary entry')
$null = [IO.File]::CreateSymbolicLink((Join-Path $metadata 'FileLink'), 'MixedCase.txt')
$null = [IO.Directory]::CreateSymbolicLink((Join-Path $metadata 'DirectoryLink'), 'Sub')
Seed-Large $seed 'seed'
$image = Join-Path $WorkDir 'readdir-ab.dwarfs'
& $mkdwarfs[0].FullName -i $seed -o $image "--set-owner=$owner" "--set-group=$owner" '--chmod=u+w'
if ($LASTEXITCODE -ne 0) { throw 'Could not create the common DwarFS image' }
$digest = (Get-FileHash -LiteralPath $image).Hash

function Compare-Metadata([string] $Mount, [string] $Pair, [string] $Arm) {
    $dir = Join-Path $Mount 'metadata'
    $entries = @(Get-ChildItem -LiteralPath $dir -Force | Sort-Object Name)
    if ($entries.Count -ne 5 -or
        [IO.File]::ReadAllText((Join-Path $dir 'mIxEdCaSe.TxT')) -cne 'known file contents' -or
        [IO.File]::ReadAllText((Join-Path $dir 'FileLink')) -cne 'known file contents' -or
        [IO.File]::ReadAllText((Join-Path $dir 'DirectoryLink/child.txt')) -cne 'known directory contents') {
        throw "Metadata, symlink or case-insensitive lookup failed: $Pair/$Arm"
    }
    $rows = foreach ($entry in $entries) {
        $size = if ($entry -is [IO.FileInfo]) { $entry.Length } else { $null }
        $acl = if (!($entry.Attributes -band [IO.FileAttributes]::ReparsePoint)) {
            (Get-Acl -LiteralPath $entry.FullName).GetSecurityDescriptorSddlForm('Owner, Group, Access')
        } else { '' }
        [pscustomobject]@{
            name = $entry.Name; attrs = [int]$entry.Attributes; bytes = $size
            modified = $entry.LastWriteTimeUtc.Ticks; target = $entry.LinkTarget; security = $acl
        }
    }
    $normalized = ConvertTo-Json -InputObject @($rows) -Compress -Depth 3
    if (!$references.ContainsKey($Pair)) { $references[$Pair] = $normalized }
    if ($references[$Pair] -cne $normalized) {
        throw "Directory metadata differs in $Pair/$Arm : expected $($references[$Pair]); got $normalized"
    }
}

function Test-RealDwarfsFallback([string] $Arm) {
    $tag = "dwarfs-metadata-trace-$Arm"
    $path = Join-Path $root $tag
    $ready = Join-Path $path 'ready.txt'
    $process = Start-Filesystem $driver[$Arm] @($image, $tag, '-o', 'case_insensitive,debuglevel=debug', '-f') -CaptureError
    $reader = $process.StandardError.ReadToEndAsync()
    try {
        Wait-Path $ready $process
        $names = @([IO.Directory]::GetFileSystemEntries((Join-Path $path 'metadata')))
        if ($names.Count -ne 5) { throw "Could not enumerate the trace fixture for $Arm" }
        Start-Sleep -Milliseconds 150
    } finally {
        try {
            if (!$process.HasExited) { $process.Kill($true); $null = $process.WaitForExit(5000) }
            $log = $reader.GetAwaiter().GetResult()
        } finally { $process.Dispose() }
    }
    Wait-Path $ready $null -Unmounted
    $listing = [regex]::Matches($log, '\bop_readdir\(/metadata,\s*0\)').Count
    $normal = [regex]::Matches($log, '\bop_getattr\(/metadata/Unlinked\.txt\)').Count
    $fileLink = [regex]::Matches($log, '\bop_getattr\(/metadata/FileLink\)').Count
    $dirLink = [regex]::Matches($log, '\bop_getattr\(/metadata/DirectoryLink\)').Count
    $linkedTarget = [regex]::Matches($log, '\bop_getattr\(/metadata/MixedCase\.txt\)').Count
    $expected = if ($Arm -eq 'plus') { 0 } else { 1 }
    Write-Host "REAL-READDIR-TRACE $Arm readdir=$listing regular_getattr=$normal file_link_getattr=$fileLink dir_link_getattr=$dirLink linked_target_getattr=$linkedTarget"
    if ($listing -ne 1 -or $normal -ne $expected -or $fileLink -lt 1 -or $dirLink -lt 1) {
        Write-Host ($log -split '\r?\n' | Select-Object -Last 15 | Out-String)
        throw "Unexpected READDIRPLUS fallback behavior for $Arm"
    }
}

$rows = [Collections.Generic.List[object]]::new()
$references = @{}
$disk = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'disk-upper')).FullName
Seed-Large $disk 'seed-upper'
$mem = Join-Path $root 'memory-upper'
$memProcess = $null
try {
    foreach ($arm in @('baseline', 'plus')) { Test-RealDwarfsFallback $arm }
    $memProcess = Start-Filesystem (Join-Path $bin 'memfs-x64.exe') @('-i', '-n', '65536', '-s', '268435456', '-m', 'memory-upper')
    Wait-Path $mem $memProcess -Directory
    Seed-Large $mem 'seed-upper'
    $pairs = @(@{ Name = 'direct'; Upper = '' }, @{ Name = 'overlay-ntfs'; Upper = $disk }, @{ Name = 'overlay-memfs'; Upper = $mem })
    foreach ($round in 1..4) {
        for ($slot = 0; $slot -lt $pairs.Count; ++$slot) {
            $pair = $pairs[($round - 1 + $slot) % $pairs.Count]
            $arms = if ($round % 2) { @('baseline', 'plus') } else { @('plus', 'baseline') }
            foreach ($arm in $arms) {
                $tag = "source-ab-$($pair.Name)-$arm-$round"
                $lower = Join-Path $root "$tag-lower"
                $mount = if ($pair.Upper) { Join-Path $root $tag } else { $lower }
                $d = $o = $null
                try {
                    $d = Start-Filesystem $driver[$arm] @($image, "$tag-lower", '-o', 'case_insensitive')
                    Wait-Path (Join-Path $lower 'ready.txt') $d
                    if ($pair.Upper) {
                        $o = Start-Filesystem $overlay @('-l', $lower, '-u', $pair.Upper, '-m', $tag)
                        Wait-Path (Join-Path $mount 'ready.txt') $o
                    }
                    $mode = if ($pair.Upper) { 'merged' } else { 'single' }
                    $raw = & $probe $mode (Join-Path $mount 'entries')
                    if ($LASTEXITCODE -ne 0) { throw "Invalid directory listing for $tag" }
                    $sample = $raw | ConvertFrom-Csv
                    Compare-Metadata $mount $pair.Name $arm
                    $rows.Add([pscustomobject]@{
                        pair = $pair.Name; arm = $arm; round = $round; entries = [long]$sample.entries
                        first_ms = $sample.first_ms; full_ms = $sample.full_ms
                    })
                    Write-Host "REAL-DWARFS-AB $($pair.Name) $arm round=$round entries=$($sample.entries) first_ms=$($sample.first_ms) full_ms=$($sample.full_ms)"
                } finally {
                    try {
                        if ($o) { Stop-Filesystem $o; Wait-Path (Join-Path $mount 'ready.txt') $null -Unmounted }
                    } finally {
                        if ($d) { Stop-Filesystem $d; Wait-Path (Join-Path $lower 'ready.txt') $null -Unmounted }
                    }
                }
            }
        }
    }
} finally {
    if ($memProcess) { Stop-Filesystem $memProcess; Wait-Path $mem $null -Unmounted -Directory }
}
if ($rows.Count -ne 24 -or (Get-FileHash -LiteralPath $image).Hash -ne $digest) {
    throw 'Incomplete DwarFS A/B or changed image'
}
$resultPath = Join-Path $env:GITHUB_WORKSPACE 'dwarfs-readdirplus-ab.csv'
$rows | Export-Csv -LiteralPath $resultPath -NoTypeInformation
$summary = [Collections.Generic.List[string]]::new()
$summary.Add('### DwarFS v0.15.10 source A/B')
$summary.Add('')
$summary.Add('Four rotated pairs per mount. Both builds use the same source, dependencies and Release flags. Names, metadata, ACL and link resolution were verified for every sample; original image hash is unchanged.')
$summary.Add('')
$summary.Add('| Path | Variant | First entry median (ms) | Full scan median (ms) |')
$summary.Add('| --- | --- | ---: | ---: |')
foreach ($group in ($rows | Group-Object pair, arm)) {
    $v = $group.Group
    $first = @($v | ForEach-Object { [double]$_.first_ms } | Sort-Object)
    $full = @($v | ForEach-Object { [double]$_.full_ms } | Sort-Object)
    $summary.Add(('| {0} | {1} | {2:F2} | {3:F2} |' -f $v[0].pair, $v[0].arm,
        (($first[1] + $first[2]) / 2), (($full[1] + $full[2]) / 2)))
}
[IO.File]::WriteAllLines((Join-Path $env:GITHUB_WORKSPACE 'dwarfs-readdirplus-summary.md'), $summary)
if ($env:GITHUB_STEP_SUMMARY) { $summary | Add-Content -LiteralPath $env:GITHUB_STEP_SUMMARY -Encoding utf8NoBOM }
