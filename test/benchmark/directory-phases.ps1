# Reuse the seeded NTFS workload, but never mix profiler timings into the A/B rows.
function Measure-DirectoryPhases([string] $Sdk, [string] $WorkDir, [string] $Probe,
                                 [string] $Workload, [string] $Scan,
                                 [string] $Lower, [string] $Upper) {
    $profile = Join-Path $WorkDir 'directory-phases.exe'
    if (![IO.File]::Exists($profile)) {
        $sourceDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../src')).Path
        & cl.exe /nologo /utf-8 /O2 /W3 /DOVL_PROFILE_DIRECTORY_PHASES /I (Join-Path $Sdk 'inc') /I $sourceDir `
            (Join-Path $PSScriptRoot 'native/profile-open.c') "/Fo:$(Join-Path $WorkDir 'directory-phases.obj')" `
            /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$profile" | Out-Host
        if ($LASTEXITCODE -ne 0) { throw 'Could not build directory phase profiler' }
    }

    foreach ($round in 1..3) {
        $tag = "directory-phases-$Workload-$round"
        $path = Join-Path $root $tag
        $ready = Join-Path $path 'ready.txt'
        $token = [guid]::NewGuid().ToString('N')
        $commandName = "directory-phases-command-$token"
        $ackName = "directory-phases-ack-$token"
        $raw = Join-Path $WorkDir "$tag.csv"
        $command = [Threading.EventWaitHandle]::new($false, 'AutoReset', $commandName)
        $ack = [Threading.EventWaitHandle]::new($false, 'AutoReset', $ackName)
        $server = $null
        try {
            $server = Start-Filesystem $profile @('-l', $Lower, '-u', $Upper, '-m', $tag, $commandName, $ackName, $raw)
            Wait-Path $ready $server
            $null = $command.Set()
            if (!$ack.WaitOne(5000)) { throw "Phase tracing did not start: $tag" }
            $sample = & $Probe $Scan (Join-Path $path 'entries')
            if ($LASTEXITCODE -ne 0) { throw "Phase tracing did not enumerate every name: $tag" }
            $scanResult = $sample | ConvertFrom-Csv
            $null = $command.Set()
            if (!$ack.WaitOne(5000)) { throw "Phase tracing did not finish: $tag" }
            $stats = @{}
            foreach ($row in Import-Csv -LiteralPath $raw) { $stats[$row.category] = $row }
            $backing = $stats['DirectoryPhase.backing']
            $fill = $stats['DirectoryPhase.fill']
            $finalize = $stats['DirectoryPhase.finalize']
            $emit = $stats['DirectoryPhase.emit']
            $snapshot = $stats['DirectoryPhase.snapshot']
            $callback = $stats['Callback.directory_inclusive']
            if ([long]$backing.calls -lt 2 -or [long]$fill.calls -notin (100000..100002) -or
                [long]$finalize.calls -ne 1 -or [long]$snapshot.calls -ne 1 -or
                [long]$emit.calls -lt 2 -or [long]$emit.calls -ne [long]$callback.calls -or
                [long]$scanResult.entries -ne 100000) {
                throw "Unexpected phase coverage: $tag backing=$($backing.calls) fill=$($fill.calls) finalize=$($finalize.calls) emit=$($emit.calls) callback=$($callback.calls)"
            }
            $ms = 1000.0 / [long]$snapshot.frequency
            $remaining = [long]$snapshot.ticks - [long]$backing.ticks - [long]$fill.ticks - [long]$finalize.ticks
            if ($remaining -lt 0) { throw "Overlapping snapshot phase totals: $tag" }
            $result = [pscustomobject]@{
                workload = $Workload; round = $round; entries = [long]$scanResult.entries
                snapshot_ms = [long]$snapshot.ticks * $ms
                backing_ms = [long]$backing.ticks * $ms
                fill_ms = [long]$fill.ticks * $ms
                finalize_ms = [long]$finalize.ticks * $ms
                other_snapshot_ms = $remaining * $ms
                emit_ms = [long]$emit.ticks * $ms
                callback_ms = [long]$callback.ticks * $ms
                client_first_ms = $scanResult.first_ms; client_full_ms = $scanResult.full_ms
                backing_calls = [long]$backing.calls; fill_calls = [long]$fill.calls
            }
            Write-Host ('DIR-PHASE {0} round={1} snapshot_ms={2:F3} backing_ms={3:F3} fill_ms={4:F3} finalize_ms={5:F3} other_snapshot_ms={6:F3} emit_ms={7:F3} callback_ms={8:F3} client_first_ms={9} client_full_ms={10} backing_calls={11} fill_calls={12}' -f `
                $Workload, $round, $result.snapshot_ms, $result.backing_ms, $result.fill_ms, $result.finalize_ms,
                $result.other_snapshot_ms, $result.emit_ms, $result.callback_ms, $result.client_first_ms,
                $result.client_full_ms, $result.backing_calls, $result.fill_calls)
            $result
        } finally {
            try {
                if ($server) {
                    Stop-Filesystem $server
                    Wait-Path $ready $null -Unmounted
                }
            } finally {
                $command.Dispose()
                $ack.Dispose()
            }
        }
    }
}
