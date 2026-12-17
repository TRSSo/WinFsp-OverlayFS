function Test-MountedChangeTime([string] $Mount, [string] $Upper, [string] $Probe,
                                [string] $Label, [string] $Phase) {
    $name = 'change-time-upper-only.txt'
    $visible = Join-Path $Mount $name
    $backing = Join-Path $Upper $name
    if ($Phase -eq 'write') {
        $native = Join-Path $Upper 'change-time-native-control.txt'
        [IO.File]::WriteAllText($backing, 'unchanged data')
        [IO.File]::WriteAllText($native, 'unchanged data')
        & $Probe '--test-change-time' $visible $backing $native
    } else {
        & $Probe '--check-change-time' $visible $backing
    }
    if ($LASTEXITCODE -ne 0) { throw "$Label mounted metadata ChangeTime differs from native ($LASTEXITCODE)" }
    & $Probe '--enum-change-time' $Mount $Upper
    if ($LASTEXITCODE -ne 0) { throw "$Label bulk directory ChangeTime differs from native ($LASTEXITCODE)" }
    & $Probe '--exact-change-time' $Mount $Upper
    if ($LASTEXITCODE -ne 0) { throw "$Label exact-name ChangeTime differs from native ($LASTEXITCODE)" }
    Assert-Content $Mount $name 'unchanged data'
    Write-Host "PASS handle, bulk and exact-name ChangeTime match native backing / $Label / $Phase"
}

function Test-MountedCacheExpiry($Mount, $Upper, $Probe, $Label, $Phase, $TimeoutMs) {
    # Each probe has its own directory or file. Keep the original timeout
    # and assertions, but let the independent cache-expiry waits overlap.
    $native = Join-Path $Upper "warm-ea-native-$Phase"
    $parent = if ($Label -like '*memfs*') { 'release' } else { 'hold' }
    $cases = @(
        @{ Name = 'mounted directory cache'; Args = @('--directory-cache', "dir-cache-$Phase") }
        @{ Name = 'native warm directory EA'; Args = @('--warm-directory-ea', $native, $native, $TimeoutMs, $parent) }
        @{ Name = 'mounted warm directory EA'; Args = @('--warm-directory-ea', "warm-ea-mounted-$Phase"); Extra = @($parent) }
        @{ Name = 'ADS cache (file)'; Args = @('--stream-cache', 'file', "ads-cache-$Phase-file") }
        @{ Name = 'ADS cache (directory)'; Args = @('--stream-cache', 'directory', "ads-cache-$Phase-directory") }
    )
    $runs = [Collections.Generic.List[object]]::new()
    try {
        foreach ($case in $cases) {
            $argsForProbe = $case.Args
            if ($case.Name -ne 'native warm directory EA') {
                $leaf = $argsForProbe[-1]
                $argsForProbe = $argsForProbe[0..($argsForProbe.Count - 2)] +
                    @((Join-Path $Mount $leaf), (Join-Path $Upper $leaf), $TimeoutMs) + $case.Extra
            }
            $info = [Diagnostics.ProcessStartInfo]::new($Probe)
            $info.UseShellExecute = $false
            $info.RedirectStandardOutput = $true
            $info.RedirectStandardError = $true
            foreach ($arg in $argsForProbe) { if ($null -ne $arg) { $info.ArgumentList.Add([string]$arg) } }
            $child = [Diagnostics.Process]::Start($info)
            $runs.Add(@{ Name = $case.Name; Process = $child
                         Output = $child.StandardOutput.ReadToEndAsync()
                         ErrorOutput = $child.StandardError.ReadToEndAsync() })
        }
        $failures = foreach ($run in $runs) {
            if (!$run.Process.WaitForExit(30000)) {
                "$($run.Name) timed out"
                continue
            }
            foreach ($log in @($run.Output, $run.ErrorOutput)) {
                $output = $log.GetAwaiter().GetResult().TrimEnd()
                if ($output) { Write-Host $output }
            }
            if ($run.Process.ExitCode -ne 0) { "$($run.Name) ($($run.Process.ExitCode))" }
            else { Write-Host "PASS $($run.Name) / $Label / $Phase" }
        }
        if ($failures) { throw "Cache-expiry probes failed: $($failures -join '; ')" }
    } finally {
        foreach ($run in $runs) { Stop-Filesystem $run.Process }
    }
}

function Test-MountedWriteMode($Mount, $Lower, $Upper, $CopyProbe, $Phase) {
    if ($phase -eq 'write') {
        & $copyProbe $Lower $Upper 'write-through-rebind'
        if ($LASTEXITCODE -ne 0) { throw "Write-through rename rebind failed: $LASTEXITCODE" }
        [IO.File]::WriteAllText((Join-Path $Upper 'write-mode-ads-base'), 'original main stream')
        & $copyProbe $Lower $Upper 'write-through-overwrite'
        if ($LASTEXITCODE -ne 0) { throw "Write-through create/overwrite failed: $LASTEXITCODE" }
    }
    foreach ($writeMode in 0,1) {
        Assert-Content $mount "write-mode-file-$writeMode-moved" 'lower mode file'
        Assert-Content $mount "write-mode-dir-$writeMode-moved\child.txt" 'lower mode child'
        foreach ($preallocated in 0,1) {
            Assert-Content $mount "write-mode-overwrite-p$preallocated-w$writeMode" 'w'
            $name = "p$preallocated-w$writeMode"
            $base = Join-Path $mount 'write-mode-ads-base'
            if ((Get-Content -LiteralPath $base -Stream $name -Raw) -cne 'w') {
                throw "Write-through ADS readback mismatch: $name"
            }
        }
    }
    Assert-Content $mount 'write-mode-ads-base' 'original main stream'
}
