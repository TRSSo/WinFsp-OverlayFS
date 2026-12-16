function Test-FirstCopyRangeLock($Mount, $Lower, $Upper, $Leaf, $Probe, $Label) {
    $path = Join-Path $Mount $Leaf
    $key = 'Local\OverlayByteLock-' + [guid]::NewGuid()
    $ready = [Threading.EventWaitHandle]::new($false, 'ManualReset', "$key-ready")
    $release = [Threading.EventWaitHandle]::new($false, 'ManualReset', "$key-release")
    $child = $null
    $factory = '0' * 64
    $insideLocked = ('0' * 32) + 'D' + ('0' * 31)
    $afterUnlock = 'W' + $insideLocked.Substring(1)
    try {
        $child = Start-Filesystem $Probe @('--hold-file-range', $path, "$key-ready", "$key-release", 'shared')
        if (!$ready.WaitOne(10000) -or $child.HasExited) { throw "The reader did not acquire its byte lock / $Label" }
        if ($Lower -and (Test-Path -LiteralPath (Join-Path $Upper $Leaf))) {
            throw "Taking a lock on a read-only handle unexpectedly copied up the file / $Label"
        }

        Invoke-PackagedWriteProbe $Probe @('--write-shared-range', $path, 'held')
        Assert-Content $Mount $Leaf $insideLocked
        if ($Lower) { Assert-Content $Upper $Leaf $insideLocked }
        if ($child.HasExited) { throw "The read handle did not stay open during copy-up / $Label" }

        $null = $release.Set()
        if (!$child.WaitForExit(10000) -or $child.ExitCode -ne 0) { throw "The reader did not release its range / $Label" }

        Invoke-PackagedWriteProbe $Probe @('--write-shared-range', $path, 'released')
        Assert-Content $Mount $Leaf $afterUnlock
        if ($Lower) {
            Assert-Content $Upper $Leaf $afterUnlock
            Assert-Content $Lower $Leaf $factory
        }
        Write-Host "PASS pre-existing byte-range lock survives first write and releases normally / $Label"
    } finally {
        if ($child) { Stop-Filesystem $child }
        $release.Dispose()
        $ready.Dispose()
    }

    Test-QueuedRangeLockAfterExit $path $Probe $Label
    $afterExit = 'K' + $afterUnlock.Substring(1)
    Assert-Content $Mount $Leaf $afterExit
    if ($Lower) {
        Assert-Content $Upper $Leaf $afterExit
        Assert-Content $Lower $Leaf $factory
    }
    Write-Host "PASS queued byte lock completes and writes after its holder is terminated / $Label"
}

function Test-QueuedRangeLockAfterExit($Path, $Probe, $Label) {
    $key = 'Local\OverlayQueuedRange-' + [guid]::NewGuid()
    $holding = [Threading.EventWaitHandle]::new($false, 'ManualReset', "$key-holding")
    $release = [Threading.EventWaitHandle]::new($false, 'ManualReset', "$key-release")
    $pending = [Threading.EventWaitHandle]::new($false, 'ManualReset', "$key-pending")
    $holder = $null
    $waiter = $null
    try {
        $holder = Start-Filesystem $Probe @('--hold-file-range', $Path, "$key-holding", "$key-release", 'exclusive')
        if (!$holding.WaitOne(10000) -or $holder.HasExited) { throw "Holder did not acquire exclusive range / $Label" }
        $waiter = Start-Filesystem $Probe @('--wait-file-range', $Path, "$key-pending")
        if (!$pending.WaitOne(10000) -or $holder.HasExited -or $waiter.HasExited) {
            throw "No live waiter queued behind the holder / $Label"
        }
        # Do not signal release: closing the process must release its locks.
        $holder.Kill()
        if (!$holder.WaitForExit(10000)) { throw "Could not terminate the holder / $Label" }
        if (!$waiter.WaitForExit(10000) -or $waiter.ExitCode -ne 0) {
            throw "Queued lock did not complete after terminating its holder / $Label"
        }
    } finally {
        if ($waiter) { Stop-Filesystem $waiter }
        if ($holder) { Stop-Filesystem $holder }
        $pending.Dispose()
        $release.Dispose()
        $holding.Dispose()
    }
}
