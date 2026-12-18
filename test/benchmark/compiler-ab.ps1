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
$source = Join-Path $PSScriptRoot '../../src/ovlfs.c'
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
$obj = Join-Path $WorkDir 'ovlfs-gl.obj'
$compiler = (Get-Item (Get-Command cl.exe).Source).VersionInfo.FileVersion
$watch = [Diagnostics.Stopwatch]::StartNew()
& cl.exe /nologo /c /utf-8 /O2 /GL /W3 /I $inc "/FI$header" "/Fo:$obj" $source
if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath $obj -PathType Leaf)) { throw 'Compiler /GL object build failed' }
Write-Host "COMPILER-BUILD compiler=$compiler stage=gl-object elapsed_ms=$($watch.ElapsedMilliseconds)"

function Link-CompilerArm([string] $Arm, [string[]] $ProfileFlags) {
    $dir = [IO.Directory]::CreateDirectory((Join-Path $WorkDir $Arm)).FullName
    $exe = Join-Path $dir 'ovlfs.exe'
    $watch = [Diagnostics.Stopwatch]::StartNew()
    & link.exe /nologo /LTCG '/OPT:REF,ICF' @ProfileFlags "/LIBPATH:$lib" winfsp-x64.lib advapi32.lib "/OUT:$exe" $obj | Out-Host
    if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath $exe -PathType Leaf)) {
        throw "$Arm link failed: $LASTEXITCODE"
    }
    Write-Host "COMPILER-BUILD arm=$Arm elapsed_ms=$($watch.ElapsedMilliseconds) exe_bytes=$((Get-Item -LiteralPath $exe).Length)"
    return $exe
}
$arms = @('o2', 'ltcg', 'pgo')
$drivers = @{ o2 = $OverlayPath; ltcg = (Link-CompilerArm 'ltcg') }
Write-Host "COMPILER-BUILD arm=o2 exe_bytes=$((Get-Item -LiteralPath $OverlayPath).Length)"
$training = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'training')).FullName
$pgd = Join-Path $training 'ovlfs.pgd'
$instrumented = Link-CompilerArm 'training' @("/GENPROFILE:PGD=$pgd")
$null = Get-Command pgosweep.exe -ErrorAction Stop

$seed = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'lower')).FullName
[IO.File]::WriteAllText((Join-Path $seed 'ready.txt'), 'ready')
& $probe seed $seed
if ($LASTEXITCODE -ne 0) { throw 'Compiler workload seed failed' }
$image = Join-Path $WorkDir 'compiler.dwarfs'
& $MkDwarfs -i $seed -o $image "--set-owner=$FixtureOwner" "--set-group=$FixtureGroup" '--chmod=u+w'
if ($LASTEXITCODE -ne 0) { throw 'Compiler DwarFS fixture build failed' }
$digest = (Get-FileHash -LiteralPath $image).Hash

$rows = [Collections.Generic.List[object]]::new()
$lower = Join-Path $root 'compiler-ab-dwarfs'
$lowerReady = Join-Path $lower 'ready.txt'
$dwarfsProcess = Start-Filesystem $Dwarfs @($image, 'compiler-ab-dwarfs', '-o', 'case_insensitive')
try {
    Wait-Path $lowerReady $dwarfsProcess
    Invoke-Memfs 'compiler-ab-memory' -Body {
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
        # Capture profiles before the normal mount teardown kills the process.
        # Use 2/8 threads for training; measurements use separate processes and 1/4/16.
        $trainingWatch = [Diagnostics.Stopwatch]::StartNew()
        $profileIndex = 0
        foreach ($backend in $backends) {
            foreach ($trainingWorkers in @(2, 8)) {
                $profileIndex++
                $tag = "compiler-train-$profileIndex"
                $mount = Join-Path $root $tag
                $ready = Join-Path $mount 'ready.txt'
                $server = $null
                try {
                    $server = Start-Filesystem $instrumented @('-l', $backend.Lower, '-u', $backend.Upper, '-m', $tag)
                    Wait-Path $ready $server
                    foreach ($kind in @('read', 'enum')) {
                        $null = & $probe $kind $mount $trainingWorkers
                        if ($LASTEXITCODE -ne 0) { throw "PGO training $tag $kind failed: $LASTEXITCODE" }
                    }
                    $pgc = Join-Path $training "ovlfs!$profileIndex.pgc"
                    & pgosweep.exe "/pid:$($server.Id)" 'ovlfs.exe' $pgc | Out-Host
                    if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath $pgc -PathType Leaf) -or
                        !(Get-Item -LiteralPath $pgc).Length) {
                        throw "No PGO profile captured for $tag"
                    }
                    Write-Host "COMPILER-TRAIN backend=$($backend.Name) workers=$trainingWorkers pgc_bytes=$((Get-Item -LiteralPath $pgc).Length)"
                } finally {
                    Stop-Filesystem $server
                    Wait-Path $ready $null -Unmounted
                }
            }
        }
        Write-Host "COMPILER-BUILD stage=training elapsed_ms=$($trainingWatch.ElapsedMilliseconds)"
        $drivers['pgo'] = Link-CompilerArm 'pgo' @("/USEPROFILE:PGD=$pgd")
        $workerCounts = @(1, 4, 16)
        foreach ($round in 0..2) {
            foreach ($backend in $backends) {
                foreach ($workerSlot in 0..2) {
                    $workers = $workerCounts[($workerSlot + $round) % 3]
                    foreach ($slot in 0..2) {
                        $arm = $arms[($slot + $round) % 3]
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
                                Write-Host "COMPILER-AB $($row | ConvertTo-Json -Compress)"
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
if ($rows.Count -ne 108) { throw 'Incomplete compiler comparison' }
$rows | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
