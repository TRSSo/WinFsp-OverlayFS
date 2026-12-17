# Fresh mount processes on a warm image; not a cold-disk startup claim.
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Dwarfs,
    [Parameter(Mandatory)] [string] $OverlayPath,
    [Parameter(Mandatory)] [string] $Image,
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $ResultPath
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../mount-process.ps1')
$null = [IO.Directory]::CreateDirectory($WorkDir)

function Wait-LaunchReady([string] $Mount, $Process) {
    $ready = Join-Path $Mount 'open-read.exe'
    $deadline = [DateTime]::UtcNow.AddSeconds(15)
    while (![IO.File]::Exists($ready)) {
        if ($Process.HasExited -or [DateTime]::UtcNow -ge $deadline) {
            throw "Fresh launch mount did not become ready: $Mount"
        }
        # Report the polling interval with results; this is not precise enough
        # to infer small changes in the mount handshake.
        Start-Sleep -Milliseconds 5
    }
}

function Measure-MountLaunch([string] $Arm, [int] $Round) {
    $tag = "$Arm-$Round"
    $mountName = "$tag-lower"
    $lower = Join-Path $WorkDir $mountName
    $dwarfsProcess = $overlayProcess = $app = $null
    $watch = [Diagnostics.Stopwatch]::StartNew()
    try {
        $dwarfsProcess = Start-BenchProcess $Dwarfs @($Image, $mountName, '-o', 'case_insensitive') $WorkDir
        Wait-LaunchReady $lower $dwarfsProcess
        $lowerMs = $watch.Elapsed.TotalMilliseconds
        $mount = $lower
        if ($Arm -ne 'direct') {
            $upper = [IO.Directory]::CreateDirectory((Join-Path $WorkDir "$tag-upper")).FullName
            $mountName = "$tag-overlay"
            $mount = Join-Path $WorkDir $mountName
            $options = @('-l', $lower, '-u', $upper, '-m', $mountName)
            if ($Arm -eq 'batch') { $options += '--batch-lower-parents' }
            $overlayProcess = Start-BenchProcess $OverlayPath $options $WorkDir
            Wait-LaunchReady $mount $overlayProcess
        }
        $readyMs = $watch.Elapsed.TotalMilliseconds
        $app = Start-BenchProcess (Join-Path $mount 'packaged\bin\x64\fixture-app.exe') @('full') $WorkDir -Capture
        if (!$app.WaitForExit(20000)) { throw "Fresh packaged startup timed out: $Arm" }
        $totalMs = $watch.Elapsed.TotalMilliseconds
        $output = $app.StandardOutput.ReadToEnd().Trim()
        if ($app.ExitCode -ne 0 -or $output -notmatch '^\d+(,\d+){4}$') {
            throw "Fresh packaged startup failed: $Arm ($($app.ExitCode)) $output"
        }
        $phases = $output.Split(',')
        [pscustomobject]@{
            arm = $Arm; round = $Round; dwarfs_mount_ms = $lowerMs; overlay_mount_ms = $readyMs - $lowerMs
            app_ms = $totalMs - $readyMs; total_ms = $totalMs; resources_ms = [double]$phases[1] / 1000
        }
    } finally {
        Stop-Filesystem $app
        Stop-Filesystem $overlayProcess
        Stop-Filesystem $dwarfsProcess
    }
}

$arms = @('direct', 'default', 'batch')
foreach ($arm in $arms) { $null = Measure-MountLaunch $arm 0 }
$samples = for ($round = 0; $round -lt 6; $round++) {
    for ($slot = 0; $slot -lt $arms.Count; $slot++) {
        Measure-MountLaunch $arms[($round + $slot) % $arms.Count] (1 + $round)
    }
}
foreach ($arm in $arms) {
    $set = @($samples | Where-Object arm -eq $arm)
    $total = @($set | ForEach-Object total_ms)
    Write-Host ('FRESH-APP {0} n={1} total_ms={2:F3} min_ms={3:F3} max_ms={4:F3} dwarfs_mount_ms={5:F3} overlay_mount_ms={6:F3} app_ms={7:F3} resources_ms={8:F3} poll_ms=5' -f
        $arm, $set.Count, (Get-Median $total), ($total | Measure-Object -Minimum).Minimum,
        ($total | Measure-Object -Maximum).Maximum, (Get-Median @($set | ForEach-Object dwarfs_mount_ms)),
        (Get-Median @($set | ForEach-Object overlay_mount_ms)), (Get-Median @($set | ForEach-Object app_ms)),
        (Get-Median @($set | ForEach-Object resources_ms)))
}
$samples | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
