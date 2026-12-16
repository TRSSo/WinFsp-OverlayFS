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

function Test-PurgeMappedUnlink($Root, $Lower, $OverlayExe, $CopyProbe) {
    $nativeDir = [IO.Directory]::CreateDirectory((Join-Path $Root 'mapped-unlink-native')).FullName
    $nativeHeld = Join-Path $nativeDir 'held-native.bin'
    & $CopyProbe '--dwarfs-large-seed' $nativeHeld
    if ($LASTEXITCODE -ne 0) { throw 'Could not seed the native held-mapping control' }
    & $CopyProbe '--held-mapping-single-file' $nativeHeld $nativeHeld 'native-ntfs'
    if ($LASTEXITCODE -ne 0) { throw 'Native NTFS held-mapping control failed' }
    foreach ($mapping in @('clean', 'dirty')) {
        & $CopyProbe '--mapped-unlink-control' (Join-Path $nativeDir "$mapping.bin") 'native' $mapping
        if ($LASTEXITCODE -ne 0) { throw "Native mapped unlink control failed / $mapping" }
    }
    # Stock WinFsp passthrough does not advertise POSIX unlink. Use the
    # upstream MemFS server, which does, for a second driver-level control.
    Invoke-Memfs 'mapped-unlink-upstream-memfs' -Body {
        param($Mounted)
        foreach ($mapping in @('clean', 'dirty')) {
            & $CopyProbe '--mapped-unlink-control' (Join-Path $Mounted "$mapping.bin") 'upstream-memfs' $mapping
            if ($LASTEXITCODE -ne 0) { throw "Upstream MemFS mapped unlink control failed / $mapping" }
        }
    }

    $heldLeaf = 'held-map.bin'
    $heldLower = Join-Path $Lower $heldLeaf
    & $CopyProbe '--dwarfs-large-seed' $heldLower
    if ($LASTEXITCODE -ne 0) { throw 'Could not seed the held mapping control' }
    foreach ($label in @('default', 'purge', 'trace')) {
        $upper = [IO.Directory]::CreateDirectory((Join-Path $Root "mapped-unlink-$label-upper")).FullName
        $alreadyUpper = Join-Path $upper 'held-already-upper.bin'
        & $CopyProbe '--dwarfs-large-seed' $alreadyUpper
        if ($LASTEXITCODE -ne 0) { throw "Could not seed an already-upper file / $label" }
        $mount = Join-Path $Root "mapped-unlink-$label-view"
        $exe = if ($label -eq 'default') { $OverlayExe } else { $CopyProbe }
        $mountArgs = @('-l', $Lower, '-u', $upper, '-m', $mount, '--posix')
        if ($label -eq 'purge') { $mountArgs = @('--mount-purge-diagnostic') + $mountArgs }
        if ($label -eq 'trace') { $mountArgs = @('--mount-trace-delete') + $mountArgs }
        $child = Start-Filesystem $exe $mountArgs
        $ready = Join-Path $mount 'huge.bin'
        try {
            Wait-Path $ready $child
            foreach ($mapping in @('clean', 'dirty')) {
                & $CopyProbe '--mapped-unlink-control' (Join-Path $mount "$mapping.bin") $label $mapping
                if ($LASTEXITCODE -ne 0) { throw "Mounted unlink control failed / $label / $mapping" }
            }
            if ($label -ne 'trace') {
                & $CopyProbe '--held-mapping-control' (Join-Path $mount $heldLeaf) $heldLower (Join-Path $upper $heldLeaf) $label
                if ($LASTEXITCODE -ne 0) { throw "Copy-up with held mapping failed / $label" }
                & $CopyProbe '--held-mapping-single-file' (Join-Path $mount 'held-already-upper.bin') $alreadyUpper "$label-already-upper"
                if ($LASTEXITCODE -ne 0) { throw "Already-upper held mapping control failed / $label" }
            }
        } finally {
            Stop-Filesystem $child
        }
        Wait-Path $ready $null -Unmounted
    }
}

function Test-NoMetadataCacheMapping($Root, $Lower, $OverlayExe, $CopyProbe) {
    $upper = [IO.Directory]::CreateDirectory((Join-Path $Root 'mapped-no-metadata-cache-upper')).FullName
    $mount = Join-Path $Root 'mapped-no-metadata-cache-view'
    $mounted = Join-Path $mount 'held-map.bin'
    $child = Start-Filesystem $OverlayExe @('-l', $Lower, '-u', $upper, '-m', $mount, '-i', '0')
    try {
        Wait-Path $mounted $child
        & $CopyProbe '--held-mapping-control' $mounted (Join-Path $Lower 'held-map.bin') (Join-Path $upper 'held-map.bin') 'metadata-cache-off'
        if ($LASTEXITCODE -ne 0) { throw 'Copy-up with metadata cache disabled failed' }
    } finally {
        Stop-Filesystem $child
    }
    Wait-Path $mounted $null -Unmounted
}

function Test-LargePurgeDiagnostic($Root, $Lower, $CopyProbe, [switch] $Dwarfs) {
    $label = if ($Dwarfs) { 'dwarfs' } else { 'ntfs' }
    $leaf = 'huge.bin'
    $upper = [IO.Directory]::CreateDirectory((Join-Path $Root "purge-diagnostic-$label-upper")).FullName
    & $CopyProbe '--compressed-upper-setup' $upper
    if ($LASTEXITCODE -ne 0) { throw "Could not compress diagnostic upper / $label" }
    $mount = Join-Path $Root "purge-diagnostic-$label-view"
    $file = Join-Path $mount $leaf
    $lowerFile = Join-Path $Lower $leaf
    $upperFile = Join-Path $upper $leaf
    $child = Start-Filesystem $CopyProbe @('--mount-purge-diagnostic', '-l', $Lower, '-u', $upper, '-m', $mount)
    try {
        Wait-Path $file $child
        if ($Dwarfs) {
            & $CopyProbe '--dwarfs-large-write' $file $lowerFile $upperFile 'purge'
        } else {
            & $CopyProbe '--ntfs-copy-up-map-control' $file $lowerFile $upperFile 'purge'
        }
        if ($LASTEXITCODE -ne 0) { throw "Purge diagnosis failed / $label / $LASTEXITCODE" }
    } finally {
        Stop-Filesystem $child
    }
    Wait-Path $file $null -Unmounted
}

function Test-PrimeCopyUpBeforeMap($Root, $Lower, $OverlayExe, $CopyProbe, [switch] $Dwarfs) {
    $backend = if ($Dwarfs) { 'dwarfs' } else { 'ntfs' }
    $upper = [IO.Directory]::CreateDirectory((Join-Path $Root "prime-copy-map-$backend-upper")).FullName
    if ($Dwarfs) {
        & $CopyProbe '--compressed-upper-setup' $upper
        if ($LASTEXITCODE -ne 0) { throw 'Could not compress the DwarFS prime-copy upper' }
    }
    $mount = if ($Dwarfs) { 'O:' } else { Join-Path $Root 'prime-copy-map-ntfs-view' }
    $file = if ($Dwarfs) { 'O:\huge.bin' } else { Join-Path $mount 'huge.bin' }
    $child = Start-Filesystem $OverlayExe @('-l', $Lower, '-u', $upper, '-m', $mount)
    try {
        Wait-Path $file $child
        & $CopyProbe '--prime-copy-up-before-map' $file (Join-Path $Lower 'huge.bin') (Join-Path $upper 'huge.bin') "prime-before-map-$backend"
        if ($LASTEXITCODE -ne 0) { throw "Primed copy-up mapping failed / $backend / $LASTEXITCODE" }
        Write-Host "PASS write-open before mapping keeps held views coherent / $backend"
    } finally {
        Stop-Filesystem $child
    }
    Wait-Path $file $null -Unmounted
}

function Test-DwarfsLargeFile($Root, $OverlayExe, $Dwarfs, $MkDwarfs, $CopyProbe, $Owner, $Group) {
    $largeFileLeaf = 'huge.bin'
    $seed = [IO.Directory]::CreateDirectory((Join-Path $Root 'dwarfs-large-seed')).FullName
    & $CopyProbe '--dwarfs-large-seed' (Join-Path $seed $largeFileLeaf)
    if ($LASTEXITCODE -ne 0) { throw "Could not seed sparse DwarFS file: $LASTEXITCODE" }

    $image = Join-Path $Root 'dwarfs-large.dwarfs'
    & $MkDwarfs -i $seed -o $image "--set-owner=$Owner" "--set-group=$Group" '--chmod=u+w'
    if ($LASTEXITCODE -ne 0) { throw "Could not create large-file DwarFS image: $LASTEXITCODE" }
    if ((Get-Item -LiteralPath $image).Length -gt 16MB) { throw 'Large-file DwarFS fixture is unexpectedly large' }
    $hash = (Get-FileHash -LiteralPath $image).Hash

    $nativeUpper = [IO.Directory]::CreateDirectory((Join-Path $Root 'large-map-ntfs-control-upper')).FullName
    & $CopyProbe '--compressed-upper-setup' $nativeUpper
    if ($LASTEXITCODE -ne 0) { throw 'Could not enable compression for native mapping control' }
    & $CopyProbe '--native-large-map-control' (Join-Path $nativeUpper 'native-control.bin')
    if ($LASTEXITCODE -ne 0) { throw 'Native NTFS warm mapping control failed' }
    Write-Host 'PASS native NTFS warmed mapping returns the newly written byte'
    $control = Join-Path $Root 'large-map-ntfs-control-view'
    $controlFile = Join-Path $control $largeFileLeaf
    $controlProcess = Start-Filesystem $OverlayExe @('-l', $seed, '-u', $nativeUpper, '-m', $control)
    try {
        Wait-Path $controlFile $controlProcess
        & $CopyProbe '--ntfs-copy-up-map-control' $controlFile (Join-Path $seed $largeFileLeaf) (Join-Path $nativeUpper $largeFileLeaf)
        if ($LASTEXITCODE -ne 0) { throw 'NTFS-to-NTFS copy-up mapping control failed' }
    } finally {
        Stop-Filesystem $controlProcess
    }
    Wait-Path $controlFile $null -Unmounted
    Test-LargePurgeDiagnostic $Root $seed $CopyProbe
    Test-PurgeMappedUnlink $Root $seed $OverlayExe $CopyProbe
    Test-NoMetadataCacheMapping $Root $seed $OverlayExe $CopyProbe
    Test-PrimeCopyUpBeforeMap $Root $seed $OverlayExe $CopyProbe
    $lower = Join-Path $Root 'dwarfs-large-lower'
    $lowerFile = Join-Path $lower $largeFileLeaf
    $dwarfsProcess = Start-Filesystem $Dwarfs @($image, 'dwarfs-large-lower', '-o', 'case_insensitive')
    try {
        Wait-Path $lowerFile $dwarfsProcess
        & $CopyProbe '--dwarfs-large-read' $lowerFile
        if ($LASTEXITCODE -ne 0) { throw 'Direct DwarFS high-offset read or mapping failed' }
        Write-Host 'PASS >4 GiB read and mapped offset on the real DwarFS mount'

        $ntfs = [IO.Directory]::CreateDirectory((Join-Path $Root 'dwarfs-large-ntfs')).FullName
        $checkRead = {
            param($Backing, $Label)
            $mount = Join-Path $Root "dwarfs-large-$Label-view"
            $file = Join-Path $mount $largeFileLeaf
            $overlay = Start-Filesystem $OverlayExe @('-l', $lower, '-u', $Backing, '-m', $mount)
            try {
                Wait-Path $file $overlay
                & $CopyProbe '--dwarfs-large-read' $file
                if ($LASTEXITCODE -ne 0 -or (Test-Path -LiteralPath (Join-Path $Backing $largeFileLeaf))) {
                    throw "High-offset read or mapping failed or copied up the read-only file / $Label"
                }
                Write-Host "PASS >4 GiB DwarFS reads and mapping without copy-up / $Label"
            } finally {
                Stop-Filesystem $overlay
            }
            Wait-Path $file $null -Unmounted
        }
        & $CopyProbe '--compressed-upper-setup' $ntfs
        if ($LASTEXITCODE -ne 0) { throw 'Could not enable NTFS compression for the large-file upper' }
        & $checkRead $ntfs 'ntfs'
        Invoke-Memfs 'dwarfs-large-memfs-upper' -Body {
            param($Upper)
            & $checkRead $Upper 'memfs'
        }

        $coldUpper = [IO.Directory]::CreateDirectory((Join-Path $Root 'dwarfs-large-cold-upper')).FullName
        & $CopyProbe '--compressed-upper-setup' $coldUpper
        if ($LASTEXITCODE -ne 0) { throw 'Could not enable compression for the cold DwarFS control' }
        $coldMount = Join-Path $Root 'dwarfs-large-cold-view'
        $coldFile = Join-Path $coldMount $largeFileLeaf
        $coldProcess = Start-Filesystem $OverlayExe @('-l', $lower, '-u', $coldUpper, '-m', $coldMount)
        try {
            Wait-Path $coldFile $coldProcess
            & $CopyProbe '--dwarfs-large-write' $coldFile $lowerFile (Join-Path $coldUpper $largeFileLeaf) 'cold'
            if ($LASTEXITCODE -ne 0) { throw "Cold DwarFS copy-up mapping control failed: $LASTEXITCODE" }
            Write-Host 'PASS DwarFS copy-up without a prior mapped page returns the newly written byte'
        } finally {
            Stop-Filesystem $coldProcess
        }
        Wait-Path $coldFile $null -Unmounted
        Test-LargePurgeDiagnostic $Root $lower $CopyProbe -Dwarfs
        Test-PrimeCopyUpBeforeMap $Root $lower $OverlayExe $CopyProbe -Dwarfs

        foreach ($phase in @('write', 'remount')) {
            $mount = if ($phase -eq 'write') { Join-Path $Root 'dwarfs-large-write-view' } else { 'O:' }
            $file = if ($phase -eq 'write') { Join-Path $mount $largeFileLeaf } else { "O:\$largeFileLeaf" }
            $overlay = Start-Filesystem $OverlayExe @('-l', $lower, '-u', $ntfs, '-m', $mount)
            try {
                Wait-Path $file $overlay
                & $CopyProbe '--dwarfs-large-write' $file $lowerFile (Join-Path $ntfs $largeFileLeaf) $phase
                if ($LASTEXITCODE -ne 0) { throw "DwarFS >4 GiB NTFS write/remount failed ($phase): $LASTEXITCODE" }
                Write-Host "PASS >4 GiB DwarFS-to-NTFS copy-up and upper data / $phase"
            } finally {
                Stop-Filesystem $overlay
            }
            Wait-Path $file $null -Unmounted
        }
    } finally {
        Stop-Filesystem $dwarfsProcess
    }
    Wait-Path $lowerFile $null -Unmounted
    if ((Get-FileHash -LiteralPath $image).Hash -ne $hash) { throw 'Large-file DwarFS image changed' }
}
