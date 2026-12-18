# Reuse the seeded NTFS workload, but never mix profiler timings into the A/B rows.
function Measure-DirectoryPhases([string] $Sdk, [string] $WorkDir, [string] $Probe,
                                 [string] $Workload, [string] $Scan,
                                 [string] $Lower, [string] $Upper) {
    $sourceDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../src')).Path
    $modes = @('phases', 'detail', 'cache-detail')
    $profiles = @{}
    foreach ($mode in $modes) {
        $profile = Join-Path $WorkDir "directory-$mode.exe"
        if (![IO.File]::Exists($profile)) {
            $includes = @('/I', (Join-Path $Sdk 'inc'))
            if ($mode -ne 'phases') {
                $scratch = [IO.Directory]::CreateDirectory((Join-Path $WorkDir "$mode-src")).FullName
                Copy-Item -LiteralPath (Join-Path $sourceDir 'ovlfs.c') -Destination $scratch
                $query = [IO.File]::ReadAllText((Join-Path $sourceDir 'directory-query.inc')).Replace([string][char]13, '')
                $query = Replace-VariantAnchor $query '  char Seen = NameSetInsert(Set, Name);' @'
  LONGLONG DedupStart = DirectoryDetailBegin();
  char Seen = NameSetInsert(Set, Name);
  DirectoryDetailEnd(EnumPhaseDedup, DedupStart);
'@
                $query = Replace-VariantAnchor $query '  UINT8 DiBuf[FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf) +' @'
  LONGLONG PackStart = DirectoryDetailBegin();
  UINT8 DiBuf[FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf) +
'@
                $query = Replace-VariantAnchor $query '  return FspFileSystemFillDirectoryBuffer(PDirBuf, Di, PResult) ? STATUS_SUCCESS : *PResult;' @'
  DirectoryDetailEnd(EnumPhasePack, PackStart);
  return FspFileSystemFillDirectoryBuffer(PDirBuf, Di, PResult) ? STATUS_SUCCESS : *PResult;
'@
                $convertAnchor = @'
      GetFileInfoFromFullDir(Entry, WithId, &Info);
      R = FillLayerEntry
'@
                $convertProbe = @'
      LONGLONG ConvertStart = DirectoryDetailBegin();
      GetFileInfoFromFullDir(Entry, WithId, &Info);
      DirectoryDetailEnd(EnumPhaseConvert, ConvertStart);
      R = FillLayerEntry
'@
                $query = Replace-VariantAnchor $query ($convertAnchor.Replace([string][char]13, '')) ($convertProbe.Replace([string][char]13, ''))
                [IO.File]::WriteAllText((Join-Path $scratch 'directory-query.inc'), $query)
                $names = [IO.File]::ReadAllText((Join-Path $sourceDir 'directory-names.inc')).Replace([string][char]13, '')
                if ($mode -eq 'cache-detail') { $names = Get-DirectoryHashCacheSource $names }
                $names = Replace-VariantAnchor $names '    ULONG NewCap = Set->Capacity * 2;' @'
    LONGLONG GrowthStart = DirectoryDetailBegin();
    ULONG NewCap = Set->Capacity * 2;
'@
                $names = Replace-VariantAnchor $names '    Set->Capacity = NewCap;' @'
    Set->Capacity = NewCap;
    DirectoryDetailEnd(EnumPhaseGrowth, GrowthStart);
'@
                [IO.File]::WriteAllText((Join-Path $scratch 'directory-names.inc'), $names)
                $includes += @('/DOVL_PROFILE_DIRECTORY_DETAIL', '/I', $scratch)
            }
            $includes += @('/I', $sourceDir)
            & cl.exe /nologo /utf-8 /O2 /W3 /DOVL_PROFILE_DIRECTORY_PHASES @includes `
                (Join-Path $PSScriptRoot 'native/profile-open.c') "/Fo:$(Join-Path $WorkDir "directory-$mode.obj")" `
                /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$profile" | Out-Host
            if ($LASTEXITCODE -ne 0) { throw "Could not build directory profiler: $mode" }
        }
        $profiles[$mode] = $profile
    }

    foreach ($round in 1..3) {
        for ($slot = 0; $slot -lt $modes.Count; ++$slot) {
            $mode = $modes[($round - 1 + $slot) % $modes.Count]
            $profile = $profiles[$mode]
            $tag = "directory-$mode-$Workload-$round"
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
                $dedup = $stats['DirectoryPhase.dedup']
                $convert = $stats['DirectoryPhase.convert']
                $pack = $stats['DirectoryPhase.pack']
                $growth = $stats['DirectoryPhase.growth']
                $unattributed = $remaining
                if ($mode -ne 'phases') {
                    if ([long]$dedup.calls -ne [long]$fill.calls -or [long]$convert.calls -ne [long]$fill.calls -or
                        [long]$pack.calls -ne [long]$fill.calls -or [long]$growth.calls -lt 1 -or
                        [long]$growth.ticks -gt [long]$dedup.ticks) {
                        throw "Detail rows not captured once per record: $tag"
                    }
                    $unattributed -= [long]$dedup.ticks + [long]$convert.ticks + [long]$pack.ticks
                    if ($unattributed -lt 0) { throw "Overlapping directory record phases: $tag" }
                } elseif ([long]$dedup.calls -or [long]$convert.calls -or [long]$pack.calls -or [long]$growth.calls) {
                    throw "Detailed timers unexpectedly active for $tag"
                }
                $result = [pscustomobject]@{
                    workload = $Workload; mode = $mode; round = $round; entries = [long]$scanResult.entries
                    snapshot_ms = [long]$snapshot.ticks * $ms
                    backing_ms = [long]$backing.ticks * $ms
                    fill_ms = [long]$fill.ticks * $ms
                    finalize_ms = [long]$finalize.ticks * $ms
                    other_snapshot_ms = $remaining * $ms
                    dedup_ms = [long]$dedup.ticks * $ms
                    growth_ms = [long]$growth.ticks * $ms
                    normal_dedup_ms = ([long]$dedup.ticks - [long]$growth.ticks) * $ms
                    growth_count = [long]$growth.calls
                    convert_ms = [long]$convert.ticks * $ms
                    pack_ms = [long]$pack.ticks * $ms
                    unattributed_ms = $unattributed * $ms
                    emit_ms = [long]$emit.ticks * $ms
                    callback_ms = [long]$callback.ticks * $ms
                    client_first_ms = $scanResult.first_ms; client_full_ms = $scanResult.full_ms
                    backing_calls = [long]$backing.calls; fill_calls = [long]$fill.calls
                }
                Write-Host ('DIR-PHASE {0} mode={13} round={1} snapshot_ms={2:F3} backing_ms={3:F3} fill_ms={4:F3} finalize_ms={5:F3} other_snapshot_ms={6:F3} emit_ms={7:F3} callback_ms={8:F3} client_first_ms={9} client_full_ms={10} backing_calls={11} fill_calls={12}' -f `
                    $Workload, $round, $result.snapshot_ms, $result.backing_ms, $result.fill_ms, $result.finalize_ms,
                    $result.other_snapshot_ms, $result.emit_ms, $result.callback_ms, $result.client_first_ms,
                    $result.client_full_ms, $result.backing_calls, $result.fill_calls, $mode)
                if ($mode -ne 'phases') {
                    Write-Host ('DIR-DETAIL {0} mode={6} round={1} dedup_ms={2:F3} convert_ms={3:F3} pack_ms={4:F3} unattributed_ms={5:F3} growth_ms={7:F3} normal_dedup_ms={8:F3} growth_count={9}' -f
                        $Workload, $round, $result.dedup_ms, $result.convert_ms, $result.pack_ms, $result.unattributed_ms,
                        $mode, $result.growth_ms, $result.normal_dedup_ms, $result.growth_count)
                }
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
}
