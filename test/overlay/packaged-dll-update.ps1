function Test-PackagedSidecarUpdate($Mount, $Lower, $Backing, $Label) {
    $relativeDll = 'packaged-app\ovl-fixture-sidecar.dll'
    $updateDll = Join-Path $Mount 'packaged-app\assets\updated-sidecar.dll'
    $current = Join-Path $Mount $relativeDll
    $old = "$current.old"
    $temp = "$current.new"
    $originalHash = (Get-FileHash -LiteralPath $current).Hash
    $updatedHash = (Get-FileHash -LiteralPath $updateDll).Hash
    if ($originalHash -eq $updatedHash) { throw 'DLL update fixture did not build two different versions' }
    if ($Lower -and (Test-Path -LiteralPath (Join-Path $Backing $relativeDll))) {
        throw "Expected the loaded DLL to start in the image / $Label"
    }
    [IO.File]::Copy($updateDll, $temp)

    $key = 'Local\OverlaySidecar-' + [guid]::NewGuid()
    $ready = [Threading.EventWaitHandle]::new($false, 'ManualReset', "$key-ready")
    $release = [Threading.EventWaitHandle]::new($false, 'ManualReset', "$key-release")
    $holder = $null
    try {
        $holder = Start-PackagedApp $Mount @('factory', 'hold-dll', $key)
        if (!$ready.WaitOne(10000) -or $holder.HasExited) { throw "Original DLL was not loaded / $Label" }

        # Rename away the active DLL, put the new one in its place, and retain
        # the original image for the process that already loaded it.
        [IO.File]::Move($current, $old)
        [IO.File]::Move($temp, $current)
        if ((Get-FileHash -LiteralPath $old).Hash -ne $originalHash -or
            (Get-FileHash -LiteralPath $current).Hash -ne $updatedHash) {
            throw "Published sidecar or retained old DLL has the wrong bytes / $Label"
        }
        Invoke-PackagedApp $Mount @('factory', 'check-updated-dll') "$Label / updated DLL"
        if ($holder.HasExited) { throw "Old process exited before the new process loaded the updated DLL / $Label" }

        $null = $release.Set()
        if (!$holder.WaitForExit(10000) -or $holder.ExitCode -ne 0) {
            throw "Old process could not continue using its original DLL / $Label"
        }
        [IO.File]::Delete($old)
        if (Test-Path -LiteralPath $old) { throw "Old DLL remained after exit / $Label" }
        if ((Get-FileHash -LiteralPath (Join-Path $Backing $relativeDll)).Hash -ne $updatedHash -or
            ($Lower -and (Get-FileHash -LiteralPath (Join-Path $Lower $relativeDll)).Hash -ne $originalHash)) {
            throw "DLL update selected the wrong backing version / $Label"
        }
        Write-Host "PASS live sidecar update keeps old DLL loaded and gives a new process the new DLL / $Label"
    } finally {
        if ($holder) { Stop-Filesystem $holder }
        $release.Dispose()
        $ready.Dispose()
    }
}
