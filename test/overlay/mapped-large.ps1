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

function Test-MappingPagingBoundary($Root, $Lower, $OverlayExe, $Probe, $Backend) {
    $leaf = 'map-paging.bin'
    $source = Join-Path $Lower $leaf
    foreach ($mode in @('held', 'prime')) {
        $label = "$Backend-$mode"
        $upper = [IO.Directory]::CreateDirectory((Join-Path $Root "map-$label-upper")).FullName
        $mount = Join-Path $Root "map-$label-view"
        $file = Join-Path $mount $leaf
        $backing = Join-Path $upper $leaf
        $argsForMount = @('-l', $Lower, '-u', $upper, '-m', $mount)
        $process = Start-Filesystem $Probe (@('--mount-trace-map') + $argsForMount) -CaptureError
        $trace = $process.StandardError.ReadToEndAsync()
        try {
            Wait-Path $file $process
            & $Probe '--map-paging' $file $source $backing $label $mode
            if ($LASTEXITCODE -ne 0) { throw "Mapping paging probe failed / $label" }
        } finally {
            Stop-Filesystem $process
            if (!$trace.Wait(5000)) { throw "Mapping trace stream did not close / $label" }
            $output = $trace.GetAwaiter().GetResult()
            Write-Host "Map callback trace / $label"
            Write-Host $output
        }
        if ($output -notmatch 'Map trace write upper' -or
            ($mode -eq 'held' -and $output -notmatch 'Map trace read lower') -or
            ($mode -eq 'prime' -and $output -match 'Map trace read lower')) {
            throw "Unexpected mapping backing trace / $label"
        }
        Wait-Path $file $null -Unmounted

        $process = Start-Filesystem $OverlayExe $argsForMount
        try {
            Wait-Path $file $process
            & $Probe '--check-map-paging' $file
            if ($LASTEXITCODE -ne 0) { throw "New map after remount did not read all written bytes / $label" }
        } finally {
            Stop-Filesystem $process
        }
        Wait-Path $file $null -Unmounted
        Write-Host "PASS remount exposes all updated mapped bytes / $label"
    }
}

function Test-MappedPublishWhileHeld($Root, $Lower, $Upper, $OverlayExe, $Probe, $Label) {
    $leaf = 'map-paging.bin'
    foreach ($mode in @('pristine', 'already-copied')) {
        $workingUpper = [IO.Directory]::CreateDirectory((Join-Path $Upper "mapped-$mode")).FullName
        $mount = Join-Path $Root "publish-mapped-$Label-view"
        $file = Join-Path $mount $leaf
        $process = Start-Filesystem $OverlayExe @('-l', $Lower, '-u', $workingUpper, '-m', $mount)
        try {
            Wait-Path $file $process
            & $Probe '--publish-with-live-map' $file (Join-Path $Lower $leaf) (Join-Path $workingUpper $leaf) "$Label-$mode" $mode
            if ($LASTEXITCODE -ne 0) { throw "Publishing a distinct mapped file failed / $Label / $mode ($LASTEXITCODE)" }
            Write-Host "PASS file publication isolates old and new mappings without remount / $Label / $mode"
        } finally {
            Stop-Filesystem $process
        }
        Wait-Path $file $null -Unmounted
    }
}

function Test-WritableMappingBoundary($Root, $Lower, $Upper, $OverlayExe, $Probe, $Backend) {
    $leaf = 'map-paging.bin'
    foreach ($mode in @('held', 'prime', 'write-first')) {
        $label = "$Backend-$mode"
        $workingUpper = [IO.Directory]::CreateDirectory((Join-Path $Upper "map-write-$mode")).FullName
        $mount = Join-Path $Root "map-write-$Backend-view"
        $file = Join-Path $mount $leaf
        $argsForMount = @('-l', $Lower, '-u', $workingUpper, '-m', $mount)
        $overlay = Start-Filesystem $Probe (@('--mount-trace-map') + $argsForMount) -CaptureError
        $trace = $overlay.StandardError.ReadToEndAsync()
        try {
            Wait-Path $file $overlay
            $result = & $Probe '--probe-writable-map' $file (Join-Path $Lower $leaf) (Join-Path $workingUpper $leaf) $label $mode
            Write-Host ($result -join [Environment]::NewLine)
            $match = [regex]::Match(($result -join ' '), 'backing=([0-9A-F]{4}) mounted=')
            if ($LASTEXITCODE -ne 0 -or !$match.Success) { throw "Writable mapping probe failed / $label" }
            $pair = $match.Groups[1].Value
        } finally {
            Stop-Filesystem $overlay
            if (!$trace.Wait(5000)) { throw "Writable mapping trace did not close / $label" }
            Write-Host "Writable map callback trace / $label"
            Write-Host ($trace.GetAwaiter().GetResult())
        }
        Wait-Path $file $null -Unmounted

        $overlay = Start-Filesystem $OverlayExe $argsForMount
        try {
            Wait-Path $file $overlay
            & $Probe '--check-writable-map' $file $pair
            if ($LASTEXITCODE -ne 0) { throw "Writable mapping backing bytes changed on remount / $label" }
        } finally {
            Stop-Filesystem $overlay
        }
        Wait-Path $file $null -Unmounted
        if ($mode -eq 'write-first') {
            Write-Host "PASS first writable mapping persists both writes after remount / $label"
        } else {
            Write-Host "PASS reproduced first-read-only mapping writeback denial; regular writes preserved / $label"
        }
    }
}

function Test-DwarfsLargeFile($Root, $OverlayExe, $Dwarfs, $MkDwarfs, $CopyProbe, $Owner, $Group) {
    $largeFileLeaf = 'huge.bin'
    $seed = [IO.Directory]::CreateDirectory((Join-Path $Root 'dwarfs-large-seed')).FullName
    & $CopyProbe '--dwarfs-large-seed' (Join-Path $seed $largeFileLeaf)
    if ($LASTEXITCODE -ne 0) { throw "Could not seed sparse DwarFS file: $LASTEXITCODE" }
    $pagingSeed = Join-Path $seed 'map-paging.bin'
    & $CopyProbe '--seed-map-paging' $pagingSeed
    if ($LASTEXITCODE -ne 0) { throw 'Could not seed the mapped paging fixture' }
    $pagingControl = Join-Path $Root 'native-map-paging.bin'
    [IO.File]::Copy($pagingSeed, $pagingControl)
    & $CopyProbe '--map-paging' $pagingControl '-' $pagingControl 'native-ntfs' 'strict'
    if ($LASTEXITCODE -ne 0) { throw 'Native NTFS did not expose the mapped writes' }
    Test-MappingPagingBoundary $Root $seed $OverlayExe $CopyProbe 'ntfs'
    foreach ($mode in @('pristine', 'already-copied')) {
        $nativePublish = Join-Path $Root "native-mapped-publish-$mode.bin"
        [IO.File]::Copy($pagingSeed, $nativePublish)
        & $CopyProbe '--publish-with-live-map' $nativePublish '-' $nativePublish "native-ntfs-$mode" $mode
        if ($LASTEXITCODE -ne 0) { throw "Native NTFS mapped publication control failed / $mode" }
    }
    $publishUpper = [IO.Directory]::CreateDirectory((Join-Path $Root 'publish-mapped-ntfs-upper')).FullName
    Test-MappedPublishWhileHeld $Root $seed $publishUpper $OverlayExe $CopyProbe 'ntfs-ntfs'
    $nativeWritable = Join-Path $Root 'native-writable-map.bin'
    [IO.File]::Copy($pagingSeed, $nativeWritable)
    & $CopyProbe '--probe-writable-map' $nativeWritable '-' $nativeWritable 'native-ntfs' 'strict'
    if ($LASTEXITCODE -ne 0) { throw 'Native writable-map control failed' }
    Test-WritableMappingBoundary $Root $seed $publishUpper $OverlayExe $CopyProbe 'ntfs-ntfs'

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
            Test-MappedPublishWhileHeld $Root $lower $Upper $OverlayExe $CopyProbe 'dwarfs-memfs'
            Test-WritableMappingBoundary $Root $lower $Upper $OverlayExe $CopyProbe 'dwarfs-memfs'
        }
        $publishUpper = [IO.Directory]::CreateDirectory((Join-Path $Root 'publish-mapped-dwarfs-upper')).FullName
        Test-MappedPublishWhileHeld $Root $lower $publishUpper $OverlayExe $CopyProbe 'dwarfs-ntfs'
        Test-WritableMappingBoundary $Root $lower $publishUpper $OverlayExe $CopyProbe 'dwarfs-ntfs'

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
        Test-MappingPagingBoundary $Root $lower $OverlayExe $CopyProbe 'dwarfs'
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
