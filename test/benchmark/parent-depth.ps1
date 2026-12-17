# Same control and batched executables across the supported backend pairs.
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $DwarfsLower,
    [Parameter(Mandatory)] [string] $NtfsLower,
    [Parameter(Mandatory)] [string] $ControlPath,
    [Parameter(Mandatory)] [string] $BatchedPath,
    [switch] $BaselineSupportsBatch,
    [Parameter(Mandatory)] [string] $Sdk,
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $ResultPath
)
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../mount-process.ps1')
$null = [IO.Directory]::CreateDirectory($WorkDir)
$memfs = Join-Path $WorkDir 'depth-memfs'
$mem = Start-BenchProcess (Join-Path $Sdk 'bin/memfs-x64.exe') @(
    '-i', '-n', '65536', '-s', '268435456', '-m', $memfs
) $WorkDir
$rows = [Collections.Generic.List[object]]::new()
try {
    $deadline = [DateTime]::UtcNow.AddSeconds(20)
    while (![IO.Directory]::Exists($memfs)) {
        if ($mem.HasExited -or [DateTime]::UtcNow -ge $deadline) { throw 'Could not mount MemFS for parent-depth benchmarks' }
        Start-Sleep -Milliseconds 100
    }
    foreach ($pair in @('ntfs-ntfs', 'dwarfs-ntfs', 'dwarfs-memfs')) {
        $lower = if ($pair -eq 'ntfs-ntfs') { $NtfsLower } else { $DwarfsLower }
        $upperRoot = if ($pair -eq 'dwarfs-memfs') { $memfs } else { $WorkDir }
        $mounts = @{}
        $uppers = @{}
        $servers = [Collections.Generic.List[Diagnostics.Process]]::new()
        try {
            foreach ($arm in @('control', 'batched')) {
                $name = "$pair-$arm"
                $mounts[$arm] = Join-Path $WorkDir $name
                $uppers[$arm] = [IO.Directory]::CreateDirectory((Join-Path $upperRoot "$name-upper")).FullName
                $exe = if ($arm -eq 'control') { $ControlPath } else { $BatchedPath }
                $argsForMount = @('-l', $lower, '-u', $uppers[$arm], '-m', $name)
                if ($pair -ne 'ntfs-ntfs' -and ($arm -eq 'batched' -or $BaselineSupportsBatch)) { $argsForMount += '--batch-lower-parents' }
                $server = Start-BenchProcess $exe $argsForMount $WorkDir
                $servers.Add($server)
                Wait-BenchMount $server $mounts[$arm]
            }
            foreach ($scenario in @('depth2', 'depth3', 'depth4', 'depth5', 'mixed5-upper1', 'mixed5-upper2', 'mixed5-upper3')) {
                $workload = if ($scenario -eq 'depth5' -or $scenario.StartsWith('mixed5-')) { 'deep' } else { $scenario }
                if ($scenario.StartsWith('mixed5-')) {
                    $prefixes = @{ 'mixed5-upper1' = 'deep'; 'mixed5-upper2' = 'deep\a'; 'mixed5-upper3' = 'deep\a\b' }
                    foreach ($upper in $uppers.Values) {
                        $null = [IO.Directory]::CreateDirectory((Join-Path $upper $prefixes[$scenario]))
                    }
                }
                foreach ($arm in @('control', 'batched')) { $null = Get-Sample $workload $mounts[$arm] }
                for ($round = 0; $round -lt 6; $round++) {
                    $order = if ($round % 2) { @('batched', 'control') } else { @('control', 'batched') }
                    foreach ($arm in $order) {
                        $elapsed = Get-Sample $workload $mounts[$arm]
                        $rows.Add([pscustomobject]@{ pair = $pair; scenario = $scenario; round = $round; arm = $arm; milliseconds = $elapsed })
                    }
                }
                foreach ($arm in @('control', 'batched')) {
                    $values = @($rows | Where-Object { $_.pair -eq $pair -and $_.scenario -eq $scenario -and $_.arm -eq $arm } |
                        ForEach-Object milliseconds)
                    Write-Host ('PARENT-DEPTH {0} {1} {2} n={3} median_ms={4:F3} min_ms={5:F3} max_ms={6:F3}' -f
                        $pair, $scenario, $arm, $values.Count, (Get-Median $values),
                        ($values | Measure-Object -Minimum).Minimum, ($values | Measure-Object -Maximum).Maximum)
                }
            }
        } finally {
            foreach ($server in $servers) { Stop-Filesystem $server }
        }
    }
    $rows | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
} finally {
    Stop-Filesystem $mem
}
