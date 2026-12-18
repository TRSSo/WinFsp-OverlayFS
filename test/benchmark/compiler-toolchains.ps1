[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Sdk,
    [Parameter(Mandatory)] [string] $OverlayPath,
    [Parameter(Mandatory)] [string] $Dwarfs,
    [Parameter(Mandatory)] [string] $MkDwarfs,
    [Parameter(Mandatory)] $FixtureOwner,
    [Parameter(Mandatory)] $FixtureGroup,
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $ResultPath
)

$ErrorActionPreference = 'Stop'
$WorkDir = [IO.Directory]::CreateDirectory($WorkDir).FullName
# WinFsp v2.2 declares these callbacks with PWSTR. MSVC accepts the
# existing read-only annotation mismatch, but clang-cl rejects the
# function-pointer assignment. Match SDK signatures in the test copy,
# never cast callbacks or relax Clang diagnostics.
$sourceDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../src')).Path
$scratchSource = Join-Path $WorkDir 'src-matching-sdk'
Copy-Item -LiteralPath $sourceDir -Destination $scratchSource -Recurse
$source = Join-Path $scratchSource 'ovlfs.c'
$callbacks = [ordered]@{
    'security.inc' = @('OvlGetSecurityByName')
    'open-create.inc' = @('OvlCreate', 'OvlOpen')
    'cleanup.inc' = @('OvlCleanup')
    'delete-disposition.inc' = @('OvlCanDelete', 'OvlSetDelete')
    'rename.inc' = @('OvlRename')
    'directory-query.inc' = @('OvlGetDirInfoByName')
}
foreach ($file in $callbacks.Keys) {
    $destination = Join-Path $scratchSource $file
    $sourceText = [IO.File]::ReadAllText($destination)
    foreach ($fn in $callbacks[$file]) {
        $signature = [regex]::new('\b' + [regex]::Escape($fn) + '\s*\([^{}]*?\)(?=\s*\{)')
        $match = $signature.Matches($sourceText)
        if ($match.Count -ne 1 -or $match[0].Value -notmatch '\bPCWSTR\b') {
            throw "Expected exactly one WinFsp callback signature for $fn"
        }
        $sourceText = $signature.Replace($sourceText, {
            param($m)
            ($m.Value -creplace '\bPCWSTR\b', 'PWSTR')
        }, 1)
    }
    [IO.File]::WriteAllText($destination, $sourceText, [Text.UTF8Encoding]::new($false))
}
Write-Host 'TOOLCHAIN-SOURCE scratch variants only: eight WinFsp callback pointer qualifiers matched to v2.2 SDK; bodies unchanged'
$inc = Join-Path $Sdk 'inc'
$lib = Join-Path $Sdk 'lib'
$probe = Join-Path $WorkDir 'compiler-load.exe'
& cl.exe /nologo /utf-8 /O2 /W3 (Join-Path $PSScriptRoot 'native/compiler-load.c') `
    "/Fo:$(Join-Path $WorkDir 'compiler-load.obj')" /link "/OUT:$probe"
if ($LASTEXITCODE -ne 0) { throw 'Compiler workload probe build failed' }

# The baseline is the artifact already built and tested by scripts/build.ps1.
# Match its production source, version, warning and linker options.
$version = if ($env:GITHUB_REF_TYPE -eq 'tag') { $env:GITHUB_REF_NAME }
           elseif ($env:GITHUB_SHA) { $env:GITHUB_SHA.Substring(0, 7) }
           else { 'v0.0.0' }
$header = Join-Path $WorkDir 'build-version.h'
Set-Content -LiteralPath $header -Value ('#define OVL_BUILD_VERSION ' + (ConvertTo-Json -InputObject $version -Compress)) -Encoding utf8NoBOM
$clang = Get-Command clang-cl.exe -ErrorAction SilentlyContinue
if ($clang) {
    $clangPath = $clang.Source
} else {
    if (!$env:VCINSTALLDIR) { throw 'MSVC developer environment is missing VCINSTALLDIR' }
    $clangPath = Join-Path $env:VCINSTALLDIR 'Tools/Llvm/x64/bin/clang-cl.exe'
    if (!(Test-Path -LiteralPath $clangPath -PathType Leaf)) { throw 'clang-cl is not available on the Windows runner' }
}
$msvc = (Get-Command cl.exe).Source
$linker = (Get-Command link.exe).Source
$versionText = (& $clangPath --version | Select-Object -First 1)
if ($LASTEXITCODE -ne 0 -or !$versionText) { throw 'Could not identify clang-cl' }
$msvcVersion = (Get-Item -LiteralPath $msvc).VersionInfo.FileVersion
$linkVersion = (Get-Item -LiteralPath $linker).VersionInfo.FileVersion
Write-Host "TOOLCHAIN-VERSIONS msvc=$msvcVersion linker=$linkVersion llvm=$versionText"

$arms = @('msvc-o2', 'msvc-ltcg', 'clang-o2', 'clang-o3')
$drivers = @{ 'msvc-o2' = $OverlayPath }
Write-Host "TOOLCHAIN-BUILD arm=msvc-o2 exe_bytes=$((Get-Item -LiteralPath $OverlayPath).Length)"
foreach ($arm in $arms | Select-Object -Skip 1) {
    $dir = [IO.Directory]::CreateDirectory((Join-Path $WorkDir $arm)).FullName
    $exe = Join-Path $dir 'ovlfs.exe'
    $obj = Join-Path $dir 'ovlfs.obj'
    $isLtcg = $arm -eq 'msvc-ltcg'
    $compiler = if ($isLtcg) { $msvc } else { $clangPath }
    $extraCompile = if ($isLtcg) { '/GL' } elseif ($arm -eq 'clang-o2') { '/clang:-O2' } else { '/clang:-O3' }
    $linkFlags = @()
    if ($isLtcg) { $linkFlags += '/LTCG' }
    $watch = [Diagnostics.Stopwatch]::StartNew()
    Write-Host "TOOLCHAIN-OPTIONS arm=$arm compile=/O2,/MT,$extraCompile link=$($linkFlags -join ',')"
    & $compiler /nologo /c /utf-8 /O2 /MT $extraCompile /W3 /I $inc "/FI$header" "/Fo:$obj" $source
    if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath $obj -PathType Leaf)) {
        throw "$arm compile failed: $LASTEXITCODE"
    }
    $compileMs = $watch.ElapsedMilliseconds
    & $linker /nologo @linkFlags "/LIBPATH:$lib" winfsp-x64.lib advapi32.lib "/OUT:$exe" $obj
    if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath $exe -PathType Leaf)) {
        throw "$arm link failed: $LASTEXITCODE"
    }
    $drivers[$arm] = $exe
    Write-Host "TOOLCHAIN-BUILD arm=$arm compile_ms=$compileMs elapsed_ms=$($watch.ElapsedMilliseconds) exe_bytes=$((Get-Item -LiteralPath $exe).Length)"
}

$seed = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'lower')).FullName
[IO.File]::WriteAllText((Join-Path $seed 'ready.txt'), 'ready')
& $probe seed $seed
if ($LASTEXITCODE -ne 0) { throw 'Compiler workload seed failed' }
$image = Join-Path $WorkDir 'compiler.dwarfs'
& $MkDwarfs -i $seed -o $image "--set-owner=$FixtureOwner" "--set-group=$FixtureGroup" '--chmod=u+w'
if ($LASTEXITCODE -ne 0) { throw 'Compiler DwarFS fixture build failed' }
$digest = (Get-FileHash -LiteralPath $image).Hash

$rows = [Collections.Generic.List[object]]::new()
$lower = Join-Path $root 'compiler-toolchains-dwarfs'
$lowerReady = Join-Path $lower 'ready.txt'
$dwarfsProcess = Start-Filesystem $Dwarfs @($image, 'compiler-toolchains-dwarfs', '-o', 'case_insensitive')
try {
    Wait-Path $lowerReady $dwarfsProcess
    Invoke-Memfs 'compiler-toolchains-memory' -Body {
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
        foreach ($round in 0..3) {
            foreach ($backend in $backends) {
                foreach ($workerSlot in 0..2) {
                    $workers = $workerCounts[($workerSlot + $round) % 3]
                    foreach ($slot in 0..3) {
                        $arm = $arms[($slot + $round) % $arms.Count]
                        $tag = "compiler-$($backend.Name)-$arm-$workers-$round"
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
                                    backend = $backend.Name; compiler = $arm; round = (1 + $round)
                                    workers = $workers; workload = $kind; operations = $sample.operations
                                    elapsed_ms = $sample.elapsed_ms; p95_us = $sample.p95_us
                                    server_cpu_ms = [math]::Round($server.TotalProcessorTime.TotalMilliseconds - $cpu, 3)
                                    server_peak_ws_mib_so_far = [math]::Round($server.PeakWorkingSet64 / 1MB, 3)
                                    server_private_mib_after = [math]::Round($server.PrivateMemorySize64 / 1MB, 3)
                                }
                                $rows.Add($row)
                                Write-Host "TOOLCHAIN-AB $($row | ConvertTo-Json -Compress)"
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
if ((Get-FileHash -LiteralPath $image).Hash -cne $digest) { throw 'Compiler benchmark changed the DwarFS image' }
if ($rows.Count -ne 192) { throw 'Incomplete compiler toolchain comparison' }
$rows | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
