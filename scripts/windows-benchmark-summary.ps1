function Get-ReportStats($Rows, [string] $Column) {
    $values = @(foreach ($row in $Rows) {
        $value = 0.0
        if ([double]::TryParse($row.$Column, [Globalization.NumberStyles]::Float,
                              [Globalization.CultureInfo]::InvariantCulture, [ref]$value) -and
            [double]::IsFinite($value)) { $value }
    })
    if (!$values.Count) { return }
    [Array]::Sort($values)
    $middle = [int][Math]::Floor($values.Count / 2)
    $median = if ($values.Count % 2) { $values[$middle] }
              else { ($values[$middle - 1] + $values[$middle]) / 2 }
    @{ Median = $median; Min = $values[0]; Max = $values[-1]; Count = $values.Count }
}

function Format-BenchmarkNumber([double] $Value) {
    $Value.ToString('0.000', [Globalization.CultureInfo]::InvariantCulture)
}

function Format-BenchmarkRange($Stats) {
    if (!$Stats) { return '—' }
    '{0} [{1}–{2}]' -f (Format-BenchmarkNumber $Stats.Median), (Format-BenchmarkNumber $Stats.Min), (Format-BenchmarkNumber $Stats.Max)
}

function Add-BenchmarkMetricTable($Lines, $Samples, [string[]] $Keys, $Metrics) {
    $headers = $Keys + @('n') + @($Metrics.Keys)
    $Lines.Add('| ' + ($headers -join ' | ') + ' |')
    $Lines.Add('| ' + ((@('---') * $headers.Count) -join ' | ') + ' |')
    foreach ($group in ($Samples | Group-Object -Property $Keys)) {
        $first = $group.Group[0]
        $cells = @(foreach ($key in $Keys) { ConvertTo-SummaryCell $first.$key }) + @($group.Count)
        $cells += @(foreach ($column in $Metrics.Values) {
            Format-BenchmarkRange (Get-ReportStats $group.Group $column)
        })
        $Lines.Add('| ' + ($cells -join ' | ') + ' |')
    }
}

function Add-WindowsBenchmarkSummary($Lines, [string] $Directory, [hashtable] $Info) {
    $Lines.Add('## Windows benchmarks')
    $Lines.Add('')
    if (!$Info.Enabled) {
        $Lines.Add('Not requested. Normal CI still runs the full test matrix.')
        return
    }
    $prefix = 'windows-mount-bench'
    $files = @(Get-ChildItem -LiteralPath $Directory -File -Filter "$prefix*.csv")
    if (!$files.Count) {
        $Lines.Add('No benchmark CSV was produced. See the failed or interrupted stage above.')
        return
    }
    $Lines.Add("- Scope: **$($Info.Scope)**. The filesystem regression matrix is unchanged.")
    if ($Info.ContainsKey('PortableAndBenchmarkSeconds')) {
        $Lines.Add(('- Portable checks and benchmark phase: {0:F1}s.' -f $Info.PortableAndBenchmarkSeconds))
    }
    if ($Info.Baseline) {
        $configuration = if ($Info.BaselineBatch) { 'both OverlayFS builds use batched parent lookup' }
                         else { 'the historical baseline has no batching flag; the current build uses it' }
        $Lines.Add("- Baseline: $($Info.Baseline); current: $env:GITHUB_SHA. Main comparisons: $configuration.")
    }
    $Lines.Add("- Samples: **windows-mount-benchmark** artifact ($($files.Count) CSV files). Figures below are medians [min–max] unless noted.")
    $Lines.Add('- Timings are from this runner; small or overlapping ranges are not evidence of a speedup. Fresh mounts reuse a warmed image; this is not cold-disk timing.')
    $Lines.Add('')

    $main = @()
    $mainPath = Join-Path $Directory "$prefix.csv"
    if (Test-Path -LiteralPath $mainPath) {
        $main = Import-Csv -LiteralPath $mainPath
        $Lines.Add('### Main mounted workloads')
        $Lines.Add('')
        $Lines.Add('| Workload | Work per sample | n/arm | Direct DwarFS (ms) | Baseline (ms) | Current (ms) | Current vs baseline |')
        $Lines.Add('| --- | --- | ---: | ---: | ---: | ---: | ---: |')
        foreach ($workload in ($main | Where-Object arm -ne 'copy64' | Group-Object workload)) {
            $arms = @{}
            foreach ($arm in ($workload.Group | Group-Object arm)) {
                $arms[$arm.Name] = Get-ReportStats $arm.Group 'milliseconds'
            }
            $relative = if ($arms.baseline.Median -gt 0 -and $null -ne $arms.current) {
                $delta = 100 * ($arms.current.Median / $arms.baseline.Median - 1)
                $delta.ToString('+0.0;-0.0;0.0', [Globalization.CultureInfo]::InvariantCulture) + '%'
            } else { '—' }
            $counts = @($arms.Values | Where-Object { $_ } | ForEach-Object Count | Sort-Object -Unique) -join '/'
            $first = $workload.Group[0]
            $Lines.Add("| $($workload.Name) | $($first.units) $($first.unit) | $counts | $(Format-BenchmarkRange $arms.direct) | $(Format-BenchmarkRange $arms.baseline) | $(Format-BenchmarkRange $arms.current) | $relative |")
        }
        $Lines.Add('')
    }

    if ($main | Where-Object arm -eq 'copy64') {
        $Lines.Add('### Current build: adaptive vs fixed copy buffer')
        $Lines.Add('')
        $Lines.Add('Both arms use the current sources and batched parent lookup. Only the adaptive build can grow from 64 KiB to 1 MiB.')
        $Lines.Add('')
        $bufferSamples = @(foreach ($row in $main) {
            if ($row.workload -in @('copy-up', 'copy-boundary') -and $row.arm -in @('current', 'copy64')) {
                [pscustomobject]@{
                    workload = $row.workload
                    buffer = if ($row.arm -eq 'current') { 'Adaptive 64 KiB–1 MiB' } else { 'Fixed 64 KiB' }
                    milliseconds = $row.milliseconds
                }
            }
        })
        Add-BenchmarkMetricTable $Lines $bufferSamples @('workload', 'buffer') ([ordered]@{ 'Batch ms' = 'milliseconds' })
        $Lines.Add('')
    }

    $specs = [ordered]@{
        'directory-detail' = @{ Title = 'Instrumented first snapshot: name-set growth, normal lookup/insert and record preparation'; Keys = @('workload', 'mode'); Metrics = [ordered]@{
            'First callback ms' = 'snapshot_ms'; 'Name set ms' = 'dedup_ms'; 'Growth/rehash ms' = 'growth_ms'; 'Lookup/insert outside growth ms' = 'normal_dedup_ms';
            'Growths' = 'growth_count'; 'File-info conversion ms' = 'convert_ms';
            'Record packing ms' = 'pack_ms'; 'Unattributed first callback ms' = 'unattributed_ms' } }
        'directory-phases' = @{ Title = 'Instrumented upper NTFS directory phases (cumulative callback ms, not wall-clock)'; Keys = @('workload'); Metrics = [ordered]@{
            'First callback ms' = 'snapshot_ms'; 'Backing queries ms' = 'backing_ms'; 'Buffer fills ms' = 'fill_ms';
            'Finalize/index/sort ms' = 'finalize_ms'; 'Other first callback ms' = 'other_snapshot_ms';
            'Output reads across callbacks ms' = 'emit_ms'; 'All callbacks ms' = 'callback_ms'; 'Backing queries' = 'backing_calls' } }
        'directory-entry-init' = @{ Title = '100,000 upper NTFS names: uncached baseline vs header-only clearing and cached name hashes'; Keys = @('workload', 'arm'); Metrics = [ordered]@{
            'Validated names' = 'entries'; 'First ms' = 'first_ms'; 'Full ms' = 'full_ms'; 'Overlay peak working set growth MiB' = 'peak_ws_growth_mib' } }
        'directory-names' = @{ Title = '100,000 upper NTFS names: uncached baseline, compact keys, and bypass control'; Keys = @('workload', 'arm'); Metrics = [ordered]@{
            'Validated names' = 'entries'; 'First ms' = 'first_ms'; 'Full ms' = 'full_ms'; 'Overlay peak working set growth MiB' = 'peak_ws_growth_mib' } }
        'dwarfs-readdir-trace' = @{ Title = 'Pinned DwarFS debug trace on an isolated directory'; Keys = @('arm'); Metrics = [ordered]@{
            'Validated names' = 'entries'; 'Readdir calls' = 'readdir'; 'Child getattr calls' = 'getattr'; 'Distinct children queried' = 'unique' } }
        'fuse-readdir-plus' = @{ Title = 'Controlled WinFsp FUSE3 fixture: readdir-plus capability, not a patched DwarFS'; Keys = @('arm'); Metrics = [ordered]@{
            'Validated names and sizes' = 'entries'; 'Child getattr calls' = 'getattr'; 'First ms' = 'first_ms'; 'Full ms' = 'full_ms' } }
        'dwarfs-directory-hash' = @{ Title = 'DwarFS large directories: direct control and paired hash-cache comparison'; Keys = @('pair', 'arm'); Metrics = [ordered]@{
            'Validated names' = 'entries'; 'First ms' = 'first_ms'; 'Full ms' = 'full_ms'; 'Overlay peak working-set growth MiB' = 'peak_ws_growth_mib' } }
        'large-directory' = @{ Title = '100,000-entry directory: time to first visible entry and full scan'; Keys = @('arm'); Metrics = [ordered]@{
            'Visible names' = 'entries'; 'First ms' = 'first_ms'; 'Full ms' = 'full_ms'; 'Overlay peak working set growth MiB' = 'peak_ws_growth_mib' } }
        'small-io' = @{ Title = '4 KiB mounted I/O (one request at a time; per-request µs)'; Keys = @('pair', 'operation', 'handle'); Metrics = [ordered]@{
            'Requests' = 'operations'; 'Client P50 µs' = 'p50_us'; 'Client P95 µs' = 'p95_us';
            'Mean callback µs' = 'callback_avg_us'; 'Event count' = 'event_count'; 'Mean event µs' = 'event_avg_us';
            'Mean wait µs' = 'await_avg_us'; 'Mean write metadata µs' = 'info_avg_us'; 'Legacy calls' = 'legacy_calls' } }
        'copy-up-open' = @{ Title = 'Opening existing files: captured copy-up traffic (means per operation across each group)'; Keys = @('pair', 'operation'); Metrics = [ordered]@{
            'Operation ms' = 'milliseconds'; 'Copied MiB/op' = 'mean_copy_mib'; 'Backing writes/op' = 'mean_copy_writes' } }
        'portable-app' = @{ Title = 'Real Notepad++ startup'; Keys = @('phase', 'arm'); Metrics = [ordered]@{
            'Total ms' = 'total_ms'; 'Mount ms' = 'mount_ms'; 'Editor ms' = 'app_ms' } }
        'portable-lazy-save' = @{ Title = 'Notepad++ first Save: copy-up with default settings'; Keys = @('arm'); Metrics = [ordered]@{
            'Save ms' = 'save_ms'; 'Document write opens' = 'write_opens'; 'Read/write opens' = 'read_write_opens'; 'Document lazy opens' = 'lazy_opens'; 'Document copy bytes' = 'copied_bytes' } }
        'portable-save' = @{ Title = 'Real Notepad++ saves (warm mounts, exact content checked)'; Keys = @('size', 'arm'); Metrics = [ordered]@{
            'Launch and open ms' = 'app_ms'; 'First save ms' = 'first_save_ms'; 'Overwrite ms' = 'overwrite_ms' } }
        'portable-save-query' = @{ Title = 'Standalone save preflight APIs (warm µs/call; not editor timings)'; Keys = @('arm'); Metrics = [ordered]@{
            'Free space µs' = 'free_space_us'; 'Untouched-file attributes µs' = 'untouched_attrs_us'; 'Saved-file attributes µs' = 'saved_attrs_us' } }
        'portable-save-trace' = @{ Title = 'Notepad++ save callback trace (inclusive ms; may overlap)'; Keys = @('phase', 'arm', 'callback'); Metrics = [ordered]@{
            'Calls' = 'calls'; 'Callback ms' = 'callback_ms' } }
        'portable-save-trace-roles' = @{ Title = 'Notepad++ save opens and security lookups by path (inclusive ms)'; Keys = @('phase', 'arm', 'role', 'callback'); Metrics = [ordered]@{
            'Calls' = 'calls'; 'Callback ms' = 'callback_ms' } }
        'portable-save-trace-upper-chain' = @{ Title = 'Notepad++ document: opt-in upper-chain hits and old walk (cumulative ms; excludes root close)'; Keys = @('phase', 'arm', 'callback'); Metrics = [ordered]@{
            'Root opens' = 'root_opens'; 'Hits' = 'hits'; 'Query fallbacks' = 'query_fallbacks'; 'Old walk checks' = 'ancestor_checks';
            'Root open ms' = 'root_ms'; 'Chain query ms' = 'query_ms'; 'Old walk ms' = 'walk_ms' } }
        'portable-save-trace-apis' = @{ Title = 'Notepad++ overwrite: backing APIs inside open and security callbacks'; Keys = @('arm', 'role', 'callback', 'api'); Metrics = [ordered]@{
            'Calls' = 'calls'; 'API ms' = 'api_ms' } }
        'app-launch' = @{ Title = 'Packaged fixture: DLL and loose/packed resources'; Keys = @('mode', 'arm'); Metrics = [ordered]@{
            'Wall ms' = 'wall_ms'; 'DLL ms' = 'dll_ms'; 'Resources ms' = 'resources_ms'; 'Open sum ms' = 'open_sum_ms'; 'Read sum ms' = 'read_sum_ms'; 'Close sum ms' = 'close_sum_ms' } }
        'app-mount-startup' = @{ Title = 'Packaged fixture: fresh mounts'; Keys = @('arm'); Metrics = [ordered]@{
            'Total ms' = 'total_ms'; 'DwarFS mount ms' = 'dwarfs_mount_ms'; 'Overlay mount ms' = 'overlay_mount_ms'; 'App ms' = 'app_ms'; 'Resources ms' = 'resources_ms' } }
        'buffer-sweep' = @{ Title = 'Large copy-up buffer sweep'; Keys = @('workload', 'buffer_kib'); Metrics = [ordered]@{
            'MiB/s' = 'mib_per_second'; 'Copy ms' = 'milliseconds'; 'Commit growth MiB' = 'commit_growth_mib'; 'Peak working set bytes' = 'peak_working_set_bytes' } }
        'directory-batch' = @{ Title = 'Directory enumeration buffers'; Keys = @('workload', 'buffer_kib'); Metrics = [ordered]@{ 'ms' = 'milliseconds' } }
        'upper-parent-query' = @{ Title = 'Upper parent-chain validation (held-root is diagnostic only)'; Keys = @('backend', 'scenario', 'method'); Metrics = [ordered]@{ 'µs per chain' = 'mean_us' } }
        'parent-depth' = @{ Title = 'Parent lookup by depth and backend pair'; Keys = @('pair', 'scenario', 'arm'); Metrics = [ordered]@{ 'ms' = 'milliseconds' } }
        'attributes' = @{ Title = 'Backing path attributes'; Keys = @('backend', 'workload', 'api', 'status'); Metrics = [ordered]@{ 'Mean µs per sample' = 'mean_us' } }
        'backing-open' = @{ Title = 'Backing open, relative query and close'; Keys = @('backend', 'workload', 'api', 'status'); Metrics = [ordered]@{
            'Open µs' = 'open_us'; 'Query µs' = 'query_us'; 'Close µs' = 'close_us'; 'Total µs' = 'total_us' } }
        'handle-metadata' = @{ Title = 'Backing held-handle metadata'; Keys = @('backend', 'workload', 'api', 'status'); Metrics = [ordered]@{ 'Mean µs per sample' = 'mean_us' } }
    }
    foreach ($key in $specs.Keys) {
        $spec = $specs[$key]
        $path = Join-Path $Directory "$prefix.profile-$key.csv"
        if (!(Test-Path -LiteralPath $path)) { continue }
        $Lines.Add("<details><summary>$($spec.Title)</summary>")
        $Lines.Add('')
        Add-BenchmarkMetricTable $Lines (Import-Csv -LiteralPath $path) $spec.Keys $spec.Metrics
        $Lines.Add('')
        $Lines.Add('</details>')
        $Lines.Add('')
    }

    $profiles = @(foreach ($file in $files) {
        $id = $file.BaseName -replace ('^' + [regex]::Escape("$prefix.profile-")), ''
        if ($file.FullName -eq $mainPath -or $specs.Contains($id)) { continue }
        $rows = @(Import-Csv -LiteralPath $file.FullName)
        if (!$rows.Count -or 'frequency' -notin $rows[0].PSObject.Properties.Name) { continue }
        foreach ($row in $rows) {
            if ([long]$row.calls -eq 0 -or [long]$row.frequency -le 0) { continue }
            [pscustomobject]@{ Profile = $id; Category = $row.category; Calls = [long]$row.calls
                             Ms = 1000.0 * [long]$row.ticks / [long]$row.frequency }
        }
    })
    if ($profiles.Count) {
        $Lines.Add('<details><summary>Instrumented callback totals by profile</summary>')
        $Lines.Add('')
        $Lines.Add('Cumulative callback times can overlap and are not application wall time.')
        $Lines.Add('')
        $Lines.Add('| Profile | Callback or operation | Calls | Cumulative ms | Mean µs |')
        $Lines.Add('| --- | --- | ---: | ---: | ---: |')
        foreach ($row in ($profiles | Sort-Object -Property Profile, @{ Expression = 'Ms'; Descending = $true })) {
            $Lines.Add("| $($row.Profile) | $(ConvertTo-SummaryCell $row.Category) | $($row.Calls) | $(Format-BenchmarkNumber $row.Ms) | $(Format-BenchmarkNumber (1000 * $row.Ms / $row.Calls)) |")
        }
        $Lines.Add('')
        $Lines.Add('</details>')
        $Lines.Add('')
    }

    $Lines.Add('<details><summary>Complete CSV inventory</summary>')
    $Lines.Add('')
    $Lines.Add('| CSV | Bytes |')
    $Lines.Add('| --- | ---: |')
    foreach ($file in ($files | Sort-Object Name)) { $Lines.Add("| $($file.Name) | $($file.Length) |") }
    $Lines.Add('')
    $Lines.Add('</details>')
    $Lines.Add('')
    Write-Host "Windows benchmark summary written: $($files.Count) CSV files and $($profiles.Count) active profile rows"
}
