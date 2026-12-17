# Invoked with the already prepared image and portable editor helpers.
param([Parameter(Mandatory)] [string] $Path)

$native = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'save-bench-native')).FullName
Copy-Item -LiteralPath (Join-Path $fixture 'portable') -Destination $native -Recurse -Force
$settings = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'save-bench-settings')).FullName
Copy-Item -LiteralPath (Join-Path $fixture "$relative\config.xml") -Destination $settings

function Get-SaveSample([string] $Arm, [string] $Size, [string] $Original, [int] $Round, $State) {
    $name = Get-SaveBenchDocument $Original.Length $Round
    $file = Join-Path $relative $name
    $backing = Join-Path $State.Upper $file
    $onOverlay = $Arm.StartsWith('overlay-', [StringComparison]::Ordinal)
    $app = Open-PortableEditor $State.Mount $settings -Name $name -Length $Original.Length
    $done = $false
    try {
        if ($onOverlay -and [IO.File]::Exists($backing)) {
            throw "$Arm copied up $name before its first save"
        }
        $ms = @(foreach ($mark in @('!', '?')) {
            $Original += $mark
            if ([OvlPortableEditor]::Send($app.Editor, 2318, 0) -eq -1 -or
                [OvlPortableEditor]::Send($app.Editor, 0x102, [int][char]$mark) -eq -1) {
                throw "$Arm could not edit $name"
            }
            Assert-PortableSave $app $backing $Original -Measure
        })
        if ($onOverlay -and [IO.File]::ReadAllText((Join-Path $State.Lower $file)) -cne $Original.Substring(0, $Original.Length - 2)) {
            throw "$Arm changed the lower file $name"
        }
        $done = $true
        [pscustomobject]@{
            arm = $Arm
            size = $Size
            round = $Round
            app_ms = $app.ReadyMs
            first_save_ms = $ms[0]
            overwrite_ms = $ms[1]
        }
    } finally {
        if ($done) { Close-PortableEditor $app }
        else { Stop-Filesystem $app.Process }
    }
}

$arms = @('native-ntfs', 'overlay-ntfs', 'native-memfs', 'overlay-memfs')
$samples = [Collections.Generic.List[object]]::new()
function Invoke-SaveBenchArms([string] $DirectMemory, [string] $OverlayUpper) {
    $states = @{
        'native-ntfs' = @{ Mount = $native; Upper = $native }
        'native-memfs' = @{ Mount = $DirectMemory; Upper = $DirectMemory }
    }
    try {
        $states['overlay-ntfs'] = New-PortableMount 'default' 'save-bench-ntfs'
        $states['overlay-memfs'] = New-PortableMount 'default' 'save-bench-memory' $OverlayUpper
        foreach ($size in $saveBenchPayloads.Keys) {
            foreach ($round in 0..5) {
                for ($slot = 0; $slot -lt $arms.Count; ++$slot) {
                    $arm = $arms[($round + $slot) % $arms.Count]
                    $sample = Get-SaveSample $arm $size $saveBenchPayloads[$size] $round $states[$arm]
                    if ($round -gt 0) { $samples.Add($sample) }
                }
            }
        }
        & (Join-Path $PSScriptRoot 'portable-save-query.ps1') -States $states -Arms $arms `
            -ResultPath ($Path -replace '\.csv
    } finally {
        try { Remove-PortableMount $states['overlay-memfs'] }
        finally { Remove-PortableMount $states['overlay-ntfs'] }
    }
}

# Separate direct MemFS contents from the overlay upper; neither arm can
# see or accidentally overwrite the other's output.
Invoke-Memfs 'save-bench-direct-memory' -Body {
    param($directMemory)
    Copy-Item -LiteralPath (Join-Path $fixture 'portable') -Destination $directMemory -Recurse -Force
    Invoke-Memfs 'save-bench-memfs' -Body {
        param($overlayUpper)
        Invoke-SaveBenchArms $directMemory $overlayUpper
    }
}
if ($samples.Count -ne 40) { throw "Expected 40 portable save samples, got $($samples.Count)" }
$samples | Export-Csv -LiteralPath $Path -NoTypeInformation
foreach ($sample in $samples) {
    Write-Host ('PORTABLE-SAVE {0} {1} round={2} app_ms={3:F3} first_save_ms={4:F3} overwrite_ms={5:F3}' -f
        $sample.arm, $sample.size, $sample.round, $sample.app_ms, $sample.first_save_ms, $sample.overwrite_ms)
}
, '-query.csv')
    } finally {
        try { Remove-PortableMount $states['overlay-memfs'] }
        finally { Remove-PortableMount $states['overlay-ntfs'] }
    }
}

# Separate direct MemFS contents from the overlay upper; neither arm can
# see or accidentally overwrite the other's output.
Invoke-Memfs 'save-bench-direct-memory' -Body {
    param($directMemory)
    Copy-Item -LiteralPath (Join-Path $fixture 'portable') -Destination $directMemory -Recurse -Force
    Invoke-Memfs 'save-bench-memfs' -Body {
        param($overlayUpper)
        Invoke-SaveBenchArms $directMemory $overlayUpper
    }
}
if ($samples.Count -ne 40) { throw "Expected 40 portable save samples, got $($samples.Count)" }
$samples | Export-Csv -LiteralPath $Path -NoTypeInformation
foreach ($sample in $samples) {
    Write-Host ('PORTABLE-SAVE {0} {1} round={2} app_ms={3:F3} first_save_ms={4:F3} overwrite_ms={5:F3}' -f
        $sample.arm, $sample.size, $sample.round, $sample.app_ms, $sample.first_save_ms, $sample.overwrite_ms)
}
