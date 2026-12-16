function Invoke-PackagedWriteProbe([string] $Probe, [string[]] $Arguments) {
    & $Probe @Arguments
    if ($LASTEXITCODE -ne 0) { throw "Packaged write probe failed: $Arguments ($LASTEXITCODE)" }
}

function Test-PackagedAppWriteLimit($Root, $Lower, $OverlayExe, $Probe) {
    $mount = Join-Path $Root 'application-limit-view'
    $source = 'packaged-app\capacity-source.bin'
    $config = 'packaged-app\capacity.ini'
    $temp = 'packaged-app\capacity.tmp'
    $originalHash = (Get-FileHash -LiteralPath (Join-Path $Lower $source)).Hash
    Invoke-Memfs 'application-limit-upper' -MaxFileBytes 65536 -Body {
        param($Upper)
        $direct = Join-Path $Upper 'direct-limit.tmp'
        Invoke-PackagedWriteProbe $Probe @('--bounded-write', $direct)
        [IO.File]::Delete($direct)
        Write-Host 'PASS direct MemFS reports disk full after a successful partial config write'

        $ready = Join-Path $mount $config
        $overlay = Start-Filesystem $OverlayExe @('-l', $Lower, '-u', $Upper, '-m', $mount)
        try {
            Wait-Path $ready $overlay
            Invoke-PackagedWriteProbe $Probe @('--bounded-copy-up', (Join-Path $mount $source))
            if (Test-Path -LiteralPath (Join-Path $Upper $source)) { throw 'Failed copy-up published a file' }
            $stage = Join-Path $Upper (Get-CopyStageName)
            if ((Test-Path -LiteralPath $stage) -and @(Get-ChildItem -LiteralPath $stage -Force).Count) {
                throw 'Failed copy-up left an internal stage'
            }
            foreach ($view in @($mount, $Lower)) {
                if ((Get-FileHash -LiteralPath (Join-Path $view $source)).Hash -ne $originalHash) {
                    throw 'Failed copy-up changed the source data'
                }
            }
            Write-Host 'PASS bounded MemFS rejects oversized copy-up without publishing or modifying the original'

            $scratch = Join-Path $mount $temp
            Invoke-PackagedWriteProbe $Probe @('--bounded-write', $scratch)
            Assert-Content $mount $config 'factory'
            if (Test-Path -LiteralPath (Join-Path $Upper $config)) { throw 'Failed save published an upper config' }

            Invoke-PackagedWriteProbe $Probe @('--retry-small-save', $scratch, $ready)
            Assert-Content $mount $config 'saved-after-limit'
            Assert-Content $Upper $config 'saved-after-limit'
            Assert-Content $Lower $config 'factory'
            if (Test-Path -LiteralPath (Join-Path $Upper $temp)) { throw 'Small retry left a temporary file' }
            Write-Host 'PASS config save writes part of temp, fails at MemFS limit, preserves old data and retries'
        } finally {
            Stop-Filesystem $overlay
        }
        Wait-Path $ready $null -Unmounted
    }
}

function Test-PackagedFirstWriters($Mount, $Upper, $Lower, $Probe, $Label) {
    $leaf = 'packaged-app\first-writers.bin'
    $file = Join-Path $Mount $leaf
    $upperFile = Join-Path $Upper $leaf
    if (Test-Path -LiteralPath $upperFile) { throw "First writers must start with only the lower file / $Label" }
    $key = 'Local\OverlayFirstWriters-' + [guid]::NewGuid()
    $events = @{}
    $children = @()
    try {
        foreach ($suffix in @('open', 'write', 'first-ready', 'last-ready', 'first-open', 'last-open')) {
            $events[$suffix] = [Threading.EventWaitHandle]::new($false, 'ManualReset', "$key-$suffix")
        }
        foreach ($side in @('first', 'last')) {
            $children += Start-Filesystem $Probe @('--first-writer', $file, "$key-open",
                                                  "$key-$side-ready", "$key-$side-open", "$key-write", $side)
        }
        foreach ($side in @('first', 'last')) {
            if (!$events["$side-ready"].WaitOne(10000)) { throw "First writer never reached open gate / $Label / $side" }
        }
        $null = $events['open'].Set()
        foreach ($side in @('first', 'last')) {
            if (!$events["$side-open"].WaitOne(10000)) { throw "First writer never opened the file / $Label / $side" }
        }
        $null = $events['write'].Set()
        foreach ($child in $children) {
            if (!$child.WaitForExit(10000) -or $child.ExitCode -ne 0) { throw "First writer did not finish / $Label" }
        }
    } finally {
        foreach ($child in $children) { Stop-Filesystem $child }
        foreach ($event in $events.Values) { $event.Dispose() }
    }
    $stage = Join-Path $Upper (Get-CopyStageName)
    if ([IO.Directory]::Exists($stage) -and @([IO.Directory]::GetFileSystemEntries($stage)).Count) {
        throw "Concurrent copy-up left staging entries / $Label"
    }
    Assert-PackagedFirstWriters $Mount $Upper $Lower $Label
    Write-Host "PASS two processes first-write one lower file through a single mount / $Label"
}

function Assert-PackagedFirstWriters($Mount, $Upper, $Lower, $Label) {
    $leaf = 'packaged-app\first-writers.bin'
    # Check all bytes, not only the two modified offsets.
    $expected = [byte[]]::new(1048576)
    $originalHash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($expected))
    $expected[0] = [byte][char]'L'
    $expected[-1] = [byte][char]'R'
    $writtenHash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($expected))
    if ((Get-FileHash -LiteralPath (Join-Path $Mount $leaf)).Hash -ne $writtenHash -or
        (Get-FileHash -LiteralPath (Join-Path $Upper $leaf)).Hash -ne $writtenHash -or
        (Get-FileHash -LiteralPath (Join-Path $Lower $leaf)).Hash -ne $originalHash) {
        throw "First writers lost data, changed untouched bytes, or modified lower / $Label"
    }
}
