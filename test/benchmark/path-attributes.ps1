[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $Ntfs,
    [Parameter(Mandatory)] [string] $Dwarfs,
    [Parameter(Mandatory)] [string] $ResultPath
)

$ErrorActionPreference = 'Stop'
$exe = Join-Path $WorkDir 'path-attributes.exe'
& cl.exe /nologo /std:c17 /O2 /W3 (Join-Path $PSScriptRoot 'native/path-attributes.c') "/Fo:$(Join-Path $WorkDir 'path-attributes.obj')" "/Fe:$exe"
if ($LASTEXITCODE -ne 0) { throw 'Attribute probe build failed' }

$mounts = [ordered]@{ ntfs = $Ntfs; dwarfs = $Dwarfs }
$samples = foreach ($backend in $mounts.Keys) {
    $output = & $exe $mounts[$backend]
    if ($LASTEXITCODE -ne 0) { throw "Attribute probe failed on $backend ($LASTEXITCODE)" }
    $results = $output | ConvertFrom-Csv
    foreach ($group in ($results | Group-Object workload, api)) {
        $row = $group.Group[0]
        if ($row.status -eq 'ok') {
            $values = @($group.Group | ForEach-Object { [double]$_.mean_us } | Sort-Object)
            if ($values.Count -ne 5) { throw "Unexpected attribute sample count: $backend $($group.Name)" }
            Write-Host ('ATTR {0} {1} {2} median_us={3:F3} min_us={4:F3} max_us={5:F3}' -f
                $backend, $row.workload, $row.api, $values[2], $values[0], $values[4])
        } else {
            Write-Host ('ATTR {0} {1} {2} {3} expected={4}/{5} actual={6}/{7}' -f
                $backend, $row.workload, $row.api, $row.status, $row.expected_error,
                $row.expected_attributes, $row.error, $row.attributes)
        }
        $group.Group | Select-Object @{Name='backend'; Expression={ $backend }}, *
    }
}
$samples | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
