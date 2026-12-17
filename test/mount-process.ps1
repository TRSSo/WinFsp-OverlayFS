function Start-Filesystem([string] $Exe, [string[]] $Arguments, [switch] $CaptureError) {
    $info = [Diagnostics.ProcessStartInfo]::new($Exe)
    $info.UseShellExecute = $false
    $info.RedirectStandardError = $CaptureError.IsPresent
    $info.WorkingDirectory = $root
    foreach ($argument in $Arguments) { $info.ArgumentList.Add($argument) }
    [Diagnostics.Process]::Start($info)
}

function Wait-Path([string] $Path, $Process, [switch] $Unmounted, [switch] $Directory) {
    $watch = [Diagnostics.Stopwatch]::StartNew()
    while ($true) {
        $exists = if ($Directory) { [IO.Directory]::Exists($Path) } else { [IO.File]::Exists($Path) }
        if ($exists -ne $Unmounted.IsPresent) { return }
        if (!$Unmounted -and $Process.HasExited) { throw "Mount process exited $($Process.ExitCode): $Path" }
        if ($watch.ElapsedMilliseconds -ge 15000) { throw "Mount state did not change: $Path (unmount=$Unmounted)" }
        Start-Sleep -Milliseconds 25
    }
}

function Stop-Filesystem($Process) {
    if (!$Process) { return }
    try {
        if (!$Process.HasExited) {
            $Process.Kill($true)
            if (!$Process.WaitForExit(5000)) { throw 'Filesystem process did not exit' }
        }
    } finally {
        $Process.Dispose()
    }
}

