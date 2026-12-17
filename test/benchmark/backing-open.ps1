[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $Ntfs,
    [Parameter(Mandatory)] [string] $Dwarfs,
    [Parameter(Mandatory)] [string] $ResultPath
)
$ErrorActionPreference = 'Stop'
$exe = Join-Path $WorkDir 'backing-open.exe'
& cl.exe /nologo /utf-8 /O2 /W3 (Join-Path $PSScriptRoot 'native/backing-open.c') "/Fo:$(Join-Path $WorkDir 'backing-open.obj')" /link advapi32.lib "/OUT:$exe"
if ($LASTEXITCODE -ne 0) { throw 'Backing-open probe build failed' }

$volumes = [ordered]@{ ntfs = $Ntfs; dwarfs = $Dwarfs }
$all = foreach ($volume in $volumes.Keys) {
    $out = & $exe $volumes[$volume]
    if ($LASTEXITCODE -ne 0) { throw "Backing-open probe failed: $volume ($LASTEXITCODE)" }
    $rows = $out | ConvertFrom-Csv
    foreach ($group in $rows | Group-Object workload, api) {
        $first = $group.Group[0]
        if ($first.status -eq 'ok') {
            $open = @($group.Group | ForEach-Object { [double]$_.open_us } | Sort-Object)
            $close = @($group.Group | ForEach-Object { [double]$_.close_us } | Sort-Object)
            if ($open.Count -ne 5) { throw "Expected five backing-open samples: $volume $($group.Name)" }
            if ($first.workload -in @('fresh-parent-root', 'copy-up-source')) {
                $query = @($group.Group | ForEach-Object { [double]$_.query_us } | Sort-Object)
                $total = @($group.Group | ForEach-Object { [double]$_.total_us } | Sort-Object)
                Write-Host ('BACKING-PHASES {0} {1} {2} pre_metadata_us={3:F3} metadata_us={4:F3} close_us={5:F3} total_us={6:F3} range={7:F3}..{8:F3}' -f
                    $first.workload, $volume, $first.api, $open[2], $query[2], $close[2], $total[2], $total[0], $total[4])
            } else {
                Write-Host ('BACKING-OPEN {0} {1} {2} open_us={3:F3} range={4:F3}..{5:F3} close_us={6:F3}' -f
                    $volume, $first.workload, $first.api, $open[2], $open[0], $open[4], $close[2])
            }
        } else {
            Write-Host "BACKING-OPEN $volume $($first.workload) $($first.api) mismatch expected=$($first.expected_error) actual=$($first.actual_error)"
        }
        $group.Group | Select-Object @{ Name = 'backend'; Expression = { $volume } }, *
    }
}
$all | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
