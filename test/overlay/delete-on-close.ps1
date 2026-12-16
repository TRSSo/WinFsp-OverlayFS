function Invoke-DeleteOnCloseOwner($Probe, $Path, $Kind, [scriptblock] $WhileOpen) {
    $eventName = 'Local\OverlayDeleteOnClose-' + [guid]::NewGuid()
    $ready = [Threading.EventWaitHandle]::new($false, 'ManualReset', $eventName)
    $owner = $null
    try {
        $owner = Start-Filesystem $Probe @('--hold-delete-on-close', $Path, $eventName, $Kind)
        if (!$ready.WaitOne(10000) -or $owner.HasExited) {
            throw "Delete-on-close handle did not open / $Path"
        }
        if ($WhileOpen) { & $WhileOpen }
        if ($owner.HasExited) { throw "Delete-on-close owner left before termination / $Path" }
        $owner.Kill()
        if (!$owner.WaitForExit(10000)) { throw "Could not terminate delete-on-close owner / $Path" }
    } finally {
        if ($owner) { Stop-Filesystem $owner }
        $ready.Dispose()
    }
}

function Assert-RetainedReadDuringDelete($Probe, $path, $Expected, $Label) {
    $share = [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete
    $reader = [IO.File]::Open($path, 'Open', 'Read', $share)
    try {
        Invoke-DeleteOnCloseOwner $Probe $path 'existing' $null
        $text = [IO.StreamReader]::new($reader, [Text.Encoding]::UTF8, $false, 1024, $true)
        try {
            if ($text.ReadToEnd() -cne $Expected) { throw "A retained read handle lost its data / $Label" }
        } finally {
            $text.Dispose()
        }
    } finally {
        $reader.Dispose()
    }
    Wait-Path $path $null -Unmounted
    Invoke-PackagedWriteProbe $Probe @('--check-close-deleted', $path)
}

function Test-MountedDeleteOnClose($Mount, $Lower, $Upper, $Probe, $Phase, $Label) {
    $leaf = "delete-on-close-$Phase.txt"
    $path = Join-Path $Mount $leaf
    $claim = Join-Path $Mount "single-instance-$Phase.lock"
    if ($Phase -eq 'remount') {
        Invoke-PackagedWriteProbe $Probe @('--check-close-deleted', (Join-Path $Mount 'delete-on-close-write.txt'))
        Assert-Content $Lower 'delete-on-close-write.txt' 'factory'
    }

    Invoke-DeleteOnCloseOwner $Probe $claim 'marker' {
        Invoke-PackagedWriteProbe $Probe @('--claim-delete-on-close-marker', $claim, 'busy')
    }
    Wait-Path $claim $null -Unmounted
    Invoke-PackagedWriteProbe $Probe @('--claim-delete-on-close-marker', $claim, 'free')
    Wait-Path $claim $null -Unmounted
    if ($Upper -and (Test-Path -LiteralPath (Join-Path $Upper "single-instance-$Phase.lock"))) {
        throw "The closed marker left an upper file / $Label"
    }
    Write-Host "PASS delete-on-close instance marker blocks contenders and can be reacquired after termination / $Label / $Phase"

    Assert-RetainedReadDuringDelete $Probe $path 'factory' $Label
    if ($Lower) { Assert-Content $Lower $leaf 'factory' }
    Write-Host "PASS delete-on-close preserves an existing reader and hides the name after the final close / $Label / $Phase"

    if ($Upper) {
        $upperLeaf = 'delete-on-close-upper-reader.txt'
        $upperPath = Join-Path $Upper $upperLeaf
        $mounted = Join-Path $Mount $upperLeaf
        if ($Phase -eq 'write') {
            [IO.File]::WriteAllText($upperPath, 'retained upper')
            # The last reader did not request DELETE or resolve the lower entry.
            Assert-RetainedReadDuringDelete $Probe $mounted 'retained upper' $Label
        } else {
            Invoke-PackagedWriteProbe $Probe @('--check-close-deleted', $mounted)
        }
        if ([IO.File]::Exists($upperPath)) { throw "Final read-handle cleanup left the upper name / $Label" }
        Assert-Content $Lower $upperLeaf 'masked factory'
        Write-Host "PASS final upper reader cleanup still hides the lower file / $Label / $Phase"
    }
}
