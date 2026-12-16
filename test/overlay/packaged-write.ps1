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
