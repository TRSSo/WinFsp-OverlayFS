function Test-MountedSparseCopy($Mount, $Lower, $Upper, $CopyProbe, $Label, $Phase) {
    if ($Label -eq 'ntfs-ntfs') {
        & $copyProbe '--sparse-copy-up' $mount $Lower $Upper $phase
        if ($LASTEXITCODE -ne 0) { throw "NTFS sparse copy-up regression: $LASTEXITCODE" }
        Write-Host "PASS sparse copy-up retains holes / $Label / $phase"
        & $copyProbe '--large-sparse-offset' $mount $Lower $Upper $phase
        if ($LASTEXITCODE -ne 0) { throw "NTFS >4 GiB sparse file regression: $LASTEXITCODE" }
        Write-Host "PASS >4 GiB sparse file copy-up and high-offset writes / $Label / $phase"
        & $copyProbe '--large-sparse-offset' $mount $Lower $Upper "ads-$phase"
        if ($LASTEXITCODE -ne 0) { throw "NTFS >4 GiB sparse ADS regression: $LASTEXITCODE" }
        Write-Host "PASS >4 GiB sparse ADS copy-up and high-offset writes / $Label / $phase"
        Write-Host "PASS high-offset read-only mapped file and ADS / $phase"
        if ($phase -eq 'remount') {
            Write-Host 'PASS append-only handles use the 64-bit EOF of the file and ADS'
            Write-Host 'PASS file and ADS shrink and regrow across 4 GiB without reviving discarded data'
            Write-Host 'PASS high-offset writable mapped file and ADS update only the upper'
        }
        & $copyProbe '--sparse-copy-up' $mount $Lower $Upper "ads-$phase"
        if ($LASTEXITCODE -ne 0) { throw "NTFS sparse named-stream copy-up regression: $LASTEXITCODE" }
        Write-Host "PASS sparse named stream retains holes without changing the main stream / $Label / $phase"
        if ($phase -eq 'write') {
            $null = [IO.Directory]::CreateDirectory((Join-Path $Lower 'sparse-copy-dir'))
            [IO.File]::WriteAllText((Join-Path $Lower 'sparse-copy-dir\child.txt'), 'sparse directory child')
            & $copyProbe '--sparse-copy-up' $mount $Lower $Upper 'dir-write'
            if ($LASTEXITCODE -ne 0) { throw "NTFS directory sparse stream copy-up failed: $LASTEXITCODE" }
            [IO.Directory]::Move((Join-Path $mount 'sparse-copy-dir'), (Join-Path $mount 'sparse-copy-dir-moved'))
        }
        & $copyProbe '--sparse-copy-up' $mount $Lower $Upper 'dir-remount'
        if ($LASTEXITCODE -ne 0) { throw "Renamed directory sparse stream mismatch: $LASTEXITCODE" }
        if ([IO.Directory]::Exists((Join-Path $mount 'sparse-copy-dir'))) {
            throw 'The renamed sparse directory exposed its old lower path'
        }
        Assert-Content $mount 'sparse-copy-dir-moved\child.txt' 'sparse directory child'
        Assert-Content $Lower 'sparse-copy-dir\child.txt' 'sparse directory child'
        Write-Host "PASS directory sparse stream retains holes after rename / $Label / $phase"
        if ($phase -eq 'write') {
            & $copyProbe $Lower $Upper 'copy-sparse-failure-retry'
            if ($LASTEXITCODE -ne 0) { throw "Sparse copy-up fallback/retry regression: $LASTEXITCODE" }
            Write-Host 'PASS sparse range-query faults leave no staged file; unsupported query falls back; retry preserves holes'
        } else {
            & $copyProbe '--sparse-resize' $mount $Lower $Upper
            if ($LASTEXITCODE -ne 0) { throw "NTFS sparse resize regression: $LASTEXITCODE" }
            Write-Host 'PASS sparse main and named streams do not restore data after shrink and regrow'
        }
    }
    if ($Label -in @('ntfs-ntfs', 'dwarfs-ntfs')) {
        & $copyProbe '--sparse-allocation' $mount $Upper $phase
        if ($LASTEXITCODE -ne 0) { throw "NTFS sparse file directory metadata mismatch: $LASTEXITCODE" }
        Write-Host "PASS native NTFS sparse file directory metadata / $Label / $phase"
    }
}

function Test-MemfsSparseFallback($Root, $OverlayExe, $NtfsLower, $Upper, $CopyProbe) {
    $sparseMount = Join-Path $root 'ntfs-memfs-sparse'
    $sparseOverlay = Start-Filesystem $overlayExe @('-l', $ntfsLower, '-u', $Upper, '-m', $sparseMount)
    try {
        Wait-Path (Join-Path $sparseMount 'sparse-copy-ranges.bin') $sparseOverlay
        foreach ($probePhase in @('dense-write', 'dense-ads-write', 'dense-dir-write')) {
            & $copyProbe '--sparse-copy-up' $sparseMount $ntfsLower $Upper $probePhase
            if ($LASTEXITCODE -ne 0) { throw "NTFS to MemFS sparse copy-up fallback failed ($probePhase): $LASTEXITCODE" }
        }
        Assert-Content $sparseMount 'sparse-copy-dir\child.txt' 'sparse directory child'
        Assert-Content $ntfsLower 'sparse-copy-dir\child.txt' 'sparse directory child'
        Write-Host 'PASS NTFS sparse main and named streams fall back to dense copy-up on MemFS'
    } finally {
        Stop-Filesystem $sparseOverlay
    }
    Wait-Path (Join-Path $sparseMount 'sparse-copy-ranges.bin') $null -Unmounted
}

function Test-CompressedSparseUpper($Root, $OverlayExe, $NtfsLower, $CopyProbe) {
    $compressedUpper = Join-Path $root 'ntfs-compressed-upper'
    $compressedMount = Join-Path $root 'ntfs-compressed-overlay'
    $null = [IO.Directory]::CreateDirectory($compressedUpper)
    & $copyProbe '--compressed-upper-setup' $compressedUpper
    if ($LASTEXITCODE -ne 0) { throw "NTFS compressed inheritance fixture failed: $LASTEXITCODE" }
    $compressedOverlay = Start-Filesystem $overlayExe @('-l', $ntfsLower, '-u', $compressedUpper, '-m', $compressedMount)
    try {
        Wait-Path (Join-Path $compressedMount 'sparse-copy-ranges.bin') $compressedOverlay
        foreach ($probePhase in @('compressed-write', 'compressed-ads-write')) {
            & $copyProbe '--sparse-copy-up' $compressedMount $ntfsLower $compressedUpper $probePhase
            if ($LASTEXITCODE -ne 0) { throw "Compressed NTFS upper sparse copy-up failed ($probePhase): $LASTEXITCODE" }
        }
        Write-Host 'PASS compressed NTFS upper preserves sparse main and named streams'
    } finally {
        Stop-Filesystem $compressedOverlay
    }
    Wait-Path (Join-Path $compressedMount 'sparse-copy-ranges.bin') $null -Unmounted
}
