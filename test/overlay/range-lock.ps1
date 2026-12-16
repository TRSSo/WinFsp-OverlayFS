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
        $child = Start-Filesystem $Probe @('--hold-shared-range', $path, "$key-ready", "$key-release")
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
}
