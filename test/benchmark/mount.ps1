[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $OverlayPath,
    [Parameter(Mandatory)] [string] $Dwarfs,
    [Parameter(Mandatory)] [string] $MkDwarfs,
    [Parameter(Mandatory)] [string] $Sdk,
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $ResultPath
)

$ErrorActionPreference = 'Stop'
# After atomic copy-up and before the three open/lookup optimizations.
$baselineRef = $env:BENCHMARK_BASELINE
if (!$baselineRef) { $baselineRef = '79d93e62b9f93c66f261cd48c304d425dbc63e76' }
if ($baselineRef -notmatch '^[0-9a-fA-F]{40}$') { throw 'Benchmark baseline must be a full commit SHA' }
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

function Get-Sample([string] $Workload, [string] $MountPath) {
    $exe = if ($Workload -eq 'startup') { Join-Path $MountPath 'open-read.exe' } else { $probe }
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $process = Start-BenchProcess $exe @($Workload) $MountPath -Capture:($Workload -eq 'batch')
    try {
        if (!$process.WaitForExit(45000)) { throw "Benchmark timed out: $Workload on $MountPath" }
        $watch.Stop()
        if ($process.ExitCode -ne 0) { throw "Benchmark failed ($($process.ExitCode)): $Workload on $MountPath" }
        if ($Workload -eq 'batch') {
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

$archive = Join-Path $WorkDir 'baseline.zip'
$checkout = Join-Path $WorkDir 'baseline-src'
Invoke-WebRequest -Uri "https://github.com/TRSSo/WinFsp-OverlayFS/archive/$baselineRef.zip" -OutFile $archive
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
& cl.exe /nologo /utf-8 /O2 /W3 /I (Join-Path $Sdk 'inc') $source "/Fo:$(Join-Path $WorkDir 'baseline.obj')" /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$baseline"
if ($LASTEXITCODE -ne 0) { throw 'Baseline build failed' }
& cl.exe /nologo /O2 /W3 (Join-Path $PSScriptRoot 'native/open-read.c') "/Fo:$(Join-Path $WorkDir 'open-read.obj')" "/Fe:$probe"
if ($LASTEXITCODE -ne 0) { throw 'Fixture build failed' }

$bytes = [byte[]]::new(128)
for ($folder = 0; $folder -lt 32; $folder++) {
    $dir = Join-Path $fixture ('files\d{0:D2}' -f $folder)
    $null = [IO.Directory]::CreateDirectory($dir)
    $bytes[63] = [byte]$folder
    for ($offset = 0; $offset -lt 64; $offset++) {
        $index = $folder * 64 + $offset
        $bytes[0] = [byte]($index % 256)
        [IO.File]::WriteAllBytes((Join-Path $dir ('f{0:D4}.txt' -f $index)), $bytes)
    }
}
& $MkDwarfs -i $fixture -o $image '--chmod=a+x'
if ($LASTEXITCODE -ne 0) { throw 'Benchmark image creation failed' }

$processes = [Collections.Generic.List[Diagnostics.Process]]::new()
$samples = [Collections.Generic.List[object]]::new()
try {
    $mounts = [ordered]@{
        direct = Join-Path $WorkDir 'lower'
        baseline = Join-Path $WorkDir 'baseline-mount'
        current = Join-Path $WorkDir 'current-mount'
    }
    $child = Start-BenchProcess $Dwarfs @($image, 'lower', '-o', 'case_insensitive') $WorkDir
    $processes.Add($child)
    Wait-BenchMount $child $mounts.direct
    if (![IO.File]::Exists((Join-Path $mounts.direct 'FILES\D00\F0000.TXT'))) {
        throw 'Benchmark DwarFS lower did not mount case-insensitively'
    }
    Write-Host 'PASS benchmark DwarFS lower case-insensitive lookup'
    foreach ($name in @('baseline', 'current')) {
        $upper = Join-Path $WorkDir "$name-upper"
        $null = [IO.Directory]::CreateDirectory($upper)
        $exe = if ($name -eq 'baseline') { $baseline } else { $OverlayPath }
        $child = Start-BenchProcess $exe @('-l', $mounts.direct, '-u', $upper, '-m', "$name-mount") $WorkDir
        $processes.Add($child)
        Wait-BenchMount $child $mounts[$name]
    }

    $order = @($mounts.Keys)
    Write-Host "BENCH baseline=$baselineRef current=$env:GITHUB_SHA files=2048 startup_reads=32 cache=warm"
    foreach ($workload in @('batch', 'startup')) {
        foreach ($arm in $order) { $null = Get-Sample $workload $mounts[$arm] }
        $rounds = if ($workload -eq 'batch') { 9 } else { 15 }
        for ($round = 0; $round -lt $rounds; $round++) {
            for ($index = 0; $index -lt $order.Count; $index++) {
                $arm = $order[($round + $index) % $order.Count]
                $ms = Get-Sample $workload $mounts[$arm]
                $samples.Add([pscustomobject]@{ workload = $workload; round = 1 + $round; order = 1 + $index; arm = $arm; milliseconds = $ms })
            }
        }
        foreach ($arm in $order) {
            $values = @($samples | Where-Object { $_.workload -eq $workload -and $_.arm -eq $arm } | ForEach-Object milliseconds)
            $min = ($values | Measure-Object -Minimum).Minimum
            $max = ($values | Measure-Object -Maximum).Maximum
            Write-Host ('BENCH {0} {1} n={2} median_ms={3:F3} min_ms={4:F3} max_ms={5:F3}' -f $workload, $arm, $values.Count, (Get-Median $values), $min, $max)
        }
    }
    $samples | Export-Csv -LiteralPath $ResultPath -NoTypeInformation

    # A separate binary records Win32 call timings. Do not mix its
    # instrumented timings into the ordinary startup/batch measurements.
    $profileExe = Join-Path $WorkDir 'open-profile.exe'
    & cl.exe /nologo /utf-8 /O2 /W3 /I (Join-Path $Sdk 'inc') (Join-Path $PSScriptRoot 'native/profile-open.c') "/Fo:$(Join-Path $WorkDir 'open-profile.obj')" /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$profileExe"
    if ($LASTEXITCODE -ne 0) { throw 'Profile build failed' }

    $profileUpper = Join-Path $WorkDir 'profile-upper'
    $profileMount = Join-Path $WorkDir 'profile-mount'
    $profilePath = [IO.Path]::ChangeExtension($ResultPath, '.profile.csv')
    $null = [IO.Directory]::CreateDirectory($profileUpper)
    $token = [guid]::NewGuid().ToString('N')
    $commandName = "overlay-profile-command-$token"
    $ackName = "overlay-profile-ack-$token"
    $command = [Threading.EventWaitHandle]::new($false, 'AutoReset', $commandName)
    $ack = [Threading.EventWaitHandle]::new($false, 'AutoReset', $ackName)
    try {
        $child = Start-BenchProcess $profileExe @('-l', $mounts.direct, '-u', $profileUpper, '-m', 'profile-mount', $commandName, $ackName, $profilePath) $WorkDir
        $processes.Add($child)
        Wait-BenchMount $child $profileMount
        $null = Get-Sample 'batch' $profileMount
        $null = $command.Set()
        if (!$ack.WaitOne(5000)) { throw 'Profile did not start' }
        $traceSamples = @(1..3 | ForEach-Object { Get-Sample 'batch' $profileMount })
        $null = $command.Set()
        if (!$ack.WaitOne(5000)) { throw 'Profile did not finish' }
        $profile = Import-Csv -LiteralPath $profilePath
        if ([long]($profile | Where-Object category -eq 'CreateFile.lower').calls -lt 6144) {
            throw 'Profile did not cover the lower-layer open workload'
        }
        Write-Host ("PROFILE warm batches={0} opens_per_batch=2048 diagnostic_median_ms={1:F3}" -f $traceSamples.Count, (Get-Median $traceSamples))
        foreach ($row in ($profile | Sort-Object { [long]$_.ticks } -Descending)) {
            if ([long]$row.calls -eq 0) { continue }
            $ms = 1000.0 * [long]$row.ticks / [long]$row.frequency
            Write-Host ("PROFILE {0} calls={1} total_ms={2:F3} mean_us={3:F3}" -f $row.category, $row.calls, $ms, (1000 * $ms / [long]$row.calls))
        }
    } finally {
        $command.Dispose()
        $ack.Dispose()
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
