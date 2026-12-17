# Invoked by test/overlay/portable-app.ps1 with an already prepared portable app image.
param([Parameter(Mandatory)] [string] $ResultPath)

$profile = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'timed-profile')).FullName
function Get-Median([double[]] $Values) {
    $sorted = @($Values | Sort-Object)
    $middle = [int][Math]::Floor($sorted.Count / 2)
    if ($sorted.Count % 2) { return $sorted[$middle] }
    ($sorted[$middle - 1] + $sorted[$middle]) / 2.0
}

function Get-PortableSample([string] $Arm, [string] $Phase, [int] $Round, $State) {
    $app = Open-PortableEditor $State.Mount $profile -Name $benchmarkDocument -Length $benchmarkText.Length
    try {
        $mountMs = if ($Phase -eq 'fresh') { $State.MountMs } else { 0 }
        [pscustomobject]@{ arm = $Arm; phase = $Phase; round = $Round; mount_ms = $mountMs
            app_ms = $app.ReadyMs; total_ms = $mountMs + $app.ReadyMs }
    } finally { Close-PortableEditor $app }
}

$arms = @('direct', 'default', 'batch')
$warm = @{}
$samples = [Collections.Generic.List[object]]::new()
try {
    foreach ($arm in $arms) {
        $warm[$arm] = New-PortableMount $arm "warm-$arm"
        if ($arm -eq 'direct') {
            Copy-Item -LiteralPath (Join-Path $warm[$arm].Mount "$relative\config.xml") -Destination $profile
        }
        $null = Get-PortableSample $arm 'warm' 0 $warm[$arm]
    }
    foreach ($round in 0..8) {
        foreach ($slot in 0..2) {
            $arm = $arms[($round + $slot) % 3]
            $samples.Add((Get-PortableSample $arm 'warm' ($round + 1) $warm[$arm]))
        }
    }
} finally { foreach ($state in $warm.Values) { Remove-PortableMount $state } }

foreach ($round in 0..5) {
    foreach ($slot in 0..2) {
        $arm = $arms[($round + $slot) % 3]
        $state = New-PortableMount $arm "fresh-$arm-$round"
        try { $samples.Add((Get-PortableSample $arm 'fresh' ($round + 1) $state)) }
        finally { Remove-PortableMount $state }
    }
}
foreach ($phase in @('warm', 'fresh')) {
    foreach ($arm in $arms) {
        $set = @($samples | Where-Object { $_.phase -eq $phase -and $_.arm -eq $arm })
        $total = @($set | ForEach-Object total_ms)
        Write-Host ('PORTABLE-APP {0} {1} n={2} total_ms={3:F3} min_ms={4:F3} max_ms={5:F3} mount_ms={6:F3} app_ms={7:F3}' -f
            $phase, $arm, $set.Count, (Get-Median $total), ($total | Measure-Object -Minimum).Minimum,
            ($total | Measure-Object -Maximum).Maximum, (Get-Median @($set | ForEach-Object mount_ms)),
            (Get-Median @($set | ForEach-Object app_ms)))
    }
}
$samples | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
