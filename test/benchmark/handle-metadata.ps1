[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Sdk,
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $Ntfs,
    [Parameter(Mandatory)] [string] $Dwarfs,
    [Parameter(Mandatory)] [string] $ResultPath
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../mount-process.ps1')
$exe = Join-Path $WorkDir 'handle-metadata.exe'
& cl.exe /nologo /utf-8 /O2 /W3 (Join-Path $PSScriptRoot 'native/handle-metadata.c') "/Fo:$(Join-Path $WorkDir 'handle-metadata.obj')" "/Fe:$exe"
if ($LASTEXITCODE -ne 0) { throw 'Handle metadata probe build failed' }

function Add-WritableMetadataFixture([string] $Directory) {
    & $exe $Directory 'seed'
    if ($LASTEXITCODE -ne 0) { throw "Could not seed metadata EA fixture: $Directory ($LASTEXITCODE)" }
    [IO.File]::WriteAllText((Join-Path $Directory 'meta-query\value.bin:probe'), 'named stream')
}

$memfs = Join-Path $WorkDir 'metadata-memfs'
$process = Start-BenchProcess (Join-Path $Sdk 'bin/memfs-x64.exe') @(
    '-i', '-n', '65536', '-s', '268435456', '-m', $memfs
) $WorkDir
try {
    $deadline = (Get-Date).AddSeconds(20)
    while (![IO.Directory]::Exists($memfs)) {
        if ($process.HasExited -or (Get-Date) -ge $deadline) { throw 'Could not mount MemFS for metadata comparison' }
        Start-Sleep -Milliseconds 100
    }
    $null = [IO.Directory]::CreateDirectory((Join-Path $memfs 'meta-query'))
    [IO.File]::Copy((Join-Path $Ntfs 'meta-query\value.bin'), (Join-Path $memfs 'meta-query\value.bin'))
    $links = [IO.Directory]::CreateDirectory((Join-Path $memfs 'attribute-probe\links')).FullName
    $null = [IO.Directory]::CreateDirectory((Join-Path $memfs 'attribute-probe\target'))
    $null = [IO.Directory]::CreateSymbolicLink((Join-Path $links 'a00'), '..\target')
    $null = [IO.File]::CreateSymbolicLink((Join-Path $links 'm00'), '..\missing.txt')

    $mounts = [ordered]@{ ntfs = $Ntfs; dwarfs = $Dwarfs; memfs = $memfs }
    $samples = foreach ($backend in $mounts.Keys) {
        $path = $mounts[$backend]
        $arguments = @($path)
        if ($backend -ne 'dwarfs') {
            Add-WritableMetadataFixture $path
            $arguments += 'writable'
        }
        $output = & $exe @arguments
        if ($LASTEXITCODE -ne 0) { throw "Handle metadata probe failed: $backend ($LASTEXITCODE)" }
        $rows = $output | ConvertFrom-Csv
        foreach ($group in ($rows | Group-Object workload, api)) {
            $row = $group.Group[0]
            if ($row.status -eq 'ok') {
                $values = @($group.Group | ForEach-Object { [double]$_.mean_us } | Sort-Object)
                if ($values.Count -ne 5) { throw "Unexpected handle metadata sample count: $backend $($group.Name)" }
                Write-Host ('META {0} {1} {2} median_us={3:F3} min_us={4:F3} max_us={5:F3} ea_bytes={6}' -f
                    $backend, $row.workload, $row.api, $values[2], $values[0], $values[4], $row.existing_ea_bytes)
            } else {
                Write-Host ('META {0} {1} {2} {3} error={4} diff_mask={5}' -f
                    $backend, $row.workload, $row.api, $row.status, $row.error, $row.diff_mask)
            }
            $group.Group | Select-Object @{Name='backend'; Expression={ $backend }}, *
        }
    }
    $samples | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
} finally {
    Stop-Filesystem $process
}
