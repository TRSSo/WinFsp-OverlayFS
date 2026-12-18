# Benchmark variants only: do not install allocators or publish variant binaries.
param(
    [string] $Dwarfs, [string] $MkDwarfs, [string] $Sdk, [uint16] $FixtureOwner,
    [uint16] $FixtureGroup, [string] $WorkDir, [string] $ResultPath
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../../scripts/download.ps1')
$null = [IO.Directory]::CreateDirectory($WorkDir)
$source = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../src')).Path
$inc = Join-Path $Sdk 'inc'
$lib = Join-Path $Sdk 'lib'
$probe = Join-Path $WorkDir 'allocator-load.exe'
& cl.exe /nologo /utf-8 /O2 /W3 (Join-Path $PSScriptRoot 'native/allocator-load.c') "/Fo:$(Join-Path $WorkDir 'probe.obj')" "/Fe:$probe"
if ($LASTEXITCODE -ne 0) { throw 'Allocator workload build failed' }

function Get-AllocatorSource([string] $Name, [string] $Repo, [string] $Commit) {
    $dest = Join-Path $WorkDir "vendor-$Name"
    $zip = Join-Path $WorkDir "$Name.zip"
    Get-VerifiedDownload -Uri "https://github.com/$Repo/archive/$Commit.zip" -Path $zip
    Expand-Archive -LiteralPath $zip -DestinationPath $dest
    $dirs = @(Get-ChildItem -LiteralPath $dest -Directory)
    if ($dirs.Count -ne 1 -or !$dirs[0].Name.EndsWith($Commit, [StringComparison]::Ordinal)) {
        throw "Unexpected source root for $Name"
    }
    return $dirs[0].FullName
}

$ar = @{
    mimalloc = @{
        Root = (Get-AllocatorSource 'mimalloc' 'microsoft/mimalloc' 'd152301e379fd5040408a9a1f60b4b0db9811ab4')
        Header = 'include'; Source = 'src/static.c'
        Opt = @('/DMI_STATIC_LIB')
    }
    rpmalloc = @{
        Root = (Get-AllocatorSource 'rpmalloc' 'mjansson/rpmalloc' 'beef233c176b235587c0145f765e4316e5ca60d1')
        Header = 'rpmalloc'; Source = 'rpmalloc/rpmalloc.c'
        # The Windows overflow checks use SizeTMult from the SDK header.
        Opt = @('/experimental:c11atomics', '/FIintsafe.h', '/DENABLE_OVERRIDE=0', '/DENABLE_VALIDATE_ARGS=1')
    }
}
$arms = @('ucrt', 'mimalloc', 'rpmalloc')
$drivers = @{}
$entry = [IO.File]::ReadAllText((Join-Path $source 'ovlfs.c')).Replace([string][char]13, '')
$anchor = '#include "state.inc"'
if ($entry.Split([string[]]@($anchor), [StringSplitOptions]::None).Count -ne 2) {
    throw 'Expected a single allocator insertion boundary after WinFsp and CRT headers'
}
$systemLibs = @('winfsp-x64.lib', 'advapi32.lib', 'psapi.lib', 'shell32.lib', 'user32.lib', 'bcrypt.lib')
foreach ($arm in $arms) {
    $scratch = [IO.Directory]::CreateDirectory((Join-Path $WorkDir "driver-$arm")).FullName
    $variant = Join-Path $scratch 'ovlfs.c'
    $exe = Join-Path $scratch 'ovlfs.exe'
    $obj = Join-Path $scratch 'ovlfs.obj'
    $objects = @()
    $headers = @()
    $text = $entry
    if ($arm -ne 'ucrt') {
        $pkg = $ar[$arm]
        $vendor = Join-Path $pkg.Root $pkg.Source
        $vendorInc = Join-Path $pkg.Root $pkg.Header
        $vendorObj = Join-Path $scratch 'allocator.obj'
        $flags = $pkg.Opt
        & cl.exe /nologo /c /std:c11 /MD /utf-8 /O2 /DNDEBUG /I $vendorInc @flags $vendor "/Fo:$vendorObj"
        if ($LASTEXITCODE -ne 0) { throw "$arm allocator build failed" }
        $objects += $vendorObj
        $headers += @('/I', $vendorInc)
        $adapter = [IO.File]::ReadAllText((Join-Path $PSScriptRoot "native/allocator-$arm.h"))
        $text = $entry.Replace($anchor, $adapter + [Environment]::NewLine + $anchor)
        if ($arm -eq 'rpmalloc') {
            $main = 'int wmain(int argc, wchar_t **argv) {'
            if (!$text.Contains($main)) { throw 'Cannot locate rpmalloc process initialization point' }
            $text = $text.Replace($main, $main + [Environment]::NewLine + '  if (rpmalloc_initialize(NULL) != 0) return 1;')
        }
    }
    [IO.File]::WriteAllText($variant, $text)
    & cl.exe /nologo /MD /utf-8 /O2 /W3 /DNDEBUG /I $inc /I $source @headers $variant @objects "/Fo:$obj" /link "/LIBPATH:$lib" @systemLibs "/OUT:$exe"
    if ($LASTEXITCODE -ne 0) { throw "$arm variant build failed" }
    $drivers[$arm] = $exe
}

$seed = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'lower')).FullName
[IO.File]::WriteAllText((Join-Path $seed 'ready.txt'), 'ready')
& $probe seed $seed
if ($LASTEXITCODE -ne 0) { throw 'Allocator workload seed failed' }
$image = Join-Path $WorkDir 'allocator.dwarfs'
& $MkDwarfs -i $seed -o $image "--set-owner=$FixtureOwner" "--set-group=$FixtureGroup" '--chmod=u+w'
if ($LASTEXITCODE -ne 0) { throw 'Allocator DwarFS fixture build failed' }
$digest = (Get-FileHash -LiteralPath $image).Hash

$rows = [Collections.Generic.List[object]]::new()
$lower = Join-Path $root 'allocator-ab-dwarfs'
$lowerReady = Join-Path $lower 'ready.txt'
$dwarfsProcess = Start-Filesystem $Dwarfs @($image, 'allocator-ab-dwarfs', '-o', 'case_insensitive')
try {
    Wait-Path $lowerReady $dwarfsProcess
    Invoke-Memfs 'allocator-ab-memory' -Body {
        param($Memory)
        $disk = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'upper')).FullName
        $backends = @(@{ Name = 'ntfs-ntfs'; Lower = $seed; Upper = $disk },
                      @{ Name = 'dwarfs-memfs'; Lower = $lower; Upper = $Memory })
        foreach ($backend in $backends) {
            # Same two backing layers and the same payloads for all arms.
            foreach ($dir in Get-ChildItem -LiteralPath $seed -Directory) {
                $target = [IO.Directory]::CreateDirectory((Join-Path $backend.Upper $dir.Name)).FullName
                [IO.File]::Copy((Join-Path $dir.FullName 'f255.bin'), (Join-Path $target 'f255.bin'))
            }
        }
        $workerCounts = @(1, 4, 16)
        foreach ($round in 0..2) {
            foreach ($backend in $backends) {
                foreach ($workerSlot in 0..2) {
                    $workers = $workerCounts[($workerSlot + $round) % 3]
                    foreach ($slot in 0..2) {
                        $arm = $arms[($slot + $round) % 3]
                        $tag = "allocator-$($backend.Name)-$arm-$workers-$round"
                        $mount = Join-Path $root $tag
                        $ready = Join-Path $mount 'ready.txt'
                        $server = $null
                        try {
                            $server = Start-Filesystem $drivers[$arm] @('-l', $backend.Lower, '-u', $backend.Upper, '-m', $tag)
                            Wait-Path $ready $server
                            $work = if (($round + $workerSlot) % 2) { @('enum', 'read') } else { @('read', 'enum') }
                            foreach ($kind in $work) {
                                $server.Refresh()
                                $cpu = $server.TotalProcessorTime.TotalMilliseconds
                                $out = & $probe $kind $mount $workers
                                if ($LASTEXITCODE -ne 0) { throw "$tag $kind failed: $LASTEXITCODE" }
                                $sample = $out | ConvertFrom-Csv
                                if ($sample.operations -ne $(if ($kind -eq 'read') { 4096 } else { 128 })) {
                                    throw "Invalid sample count for $tag $kind"
                                }
                                $server.Refresh()
                                $row = [pscustomobject]@{
                                    backend = $backend.Name; allocator = $arm; round = (1 + $round)
                                    workers = $workers; workload = $kind; operations = $sample.operations
                                    elapsed_ms = $sample.elapsed_ms; p95_us = $sample.p95_us
                                    server_cpu_ms = [math]::Round($server.TotalProcessorTime.TotalMilliseconds - $cpu, 3)
                                    server_peak_ws_mib_so_far = [math]::Round($server.PeakWorkingSet64 / 1MB, 3)
                                    server_private_mib_after = [math]::Round($server.PrivateMemorySize64 / 1MB, 3)
                                }
                                $rows.Add($row)
                                Write-Host "ALLOC-AB $($row | ConvertTo-Json -Compress)"
                            }
                        } finally {
                            Stop-Filesystem $server
                            Wait-Path $ready $null -Unmounted
                        }
                    }
                }
            }
        }
    }
} finally {
    Stop-Filesystem $dwarfsProcess
}
Wait-Path $lowerReady $null -Unmounted
if ((Get-FileHash -LiteralPath $image).Hash -cne $digest) { throw 'Allocator benchmark changed the DwarFS image' }
if ($rows.Count -ne 108) { throw 'Incomplete allocator comparison' }
$rows | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
