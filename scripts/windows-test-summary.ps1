function ConvertTo-SummaryCell([string] $Value) {
    # Error messages can contain paths, angle brackets, pipe characters or multiple lines.
    return ([Net.WebUtility]::HtmlEncode($Value).Replace('|', '&#124;') -replace '\r?\n', '<br>')
}

function Write-WindowsTestSummary([string] $Path, [hashtable] $Report, [string] $Stage, [string] $Failure) {
    $lines = [Collections.Generic.List[string]]::new()
    $lines.Add('## Windows build and tests')
    $lines.Add('')
    if ($Failure) {
        $lines.Add("- **Failed during $(ConvertTo-SummaryCell $Stage):** $(ConvertTo-SummaryCell $Failure)")
    } else {
        $lines.Add('- **Passed:** build, CLI checks and filesystem matrix.')
    }
    $lines.Add('')

    $lines.Add(('- Run time before summary: {0:F1}s. WinFsp {1}; DwarFS {2}.' -f $Report.ElapsedSeconds, $env:WINFSP_VER, $env:DWARFS_VER))
    if ($Report.Matrix.Count -or $Report.WinFsp.Count -or $Report.Portable.Count) {
        # GFM requires the table to start a new block after the run-time list item.
        $lines.Add('')
        $lines.Add('| Coverage | Result |')
        $lines.Add('| --- | --- |')
        if ($Report.Matrix.Count) {
            $count = @($Report.Matrix | Where-Object Status -eq 'Passed').Count
            $lines.Add("| Filesystem matrix and standard-user cases | $count/$($Report.Matrix.Count) phases passed |")
        }
        if ($Report.WinFsp.Count) {
            $known = @($Report.WinFsp | ForEach-Object { $_.Warnings }).Count
            $cases = ($Report.WinFsp | Measure-Object Cases -Sum).Sum
            $ok = ($Report.WinFsp | Measure-Object Passed -Sum).Sum
            $lines.Add("| WinFsp external mount suites | $ok/$cases passed; $known matched known warnings |")
        }
        if ($Report.Portable.Count) {
            $count = @($Report.Portable | Where-Object Status -eq 'Passed').Count
            $lines.Add("| Portable Notepad++ | $count/$($Report.Portable.Count) recorded stages passed |")
        }
        $lines.Add('')
    }

    if ($Report.Matrix.Count) {
        $lines.Add('### Filesystem matrix')
        $lines.Add('')
        $lines.Add('| Backing pair | Phase | Result | Failure detail |')
        $lines.Add('| --- | --- | --- | --- |')
        foreach ($row in $Report.Matrix) {
            $detail = if ($row.Errors.Count) { ConvertTo-SummaryCell ($row.Errors -join [Environment]::NewLine) } else { '—' }
            $lines.Add("| $($row.Backend) | $($row.Phase) | $($row.Status) | $detail |")
        }
        $lines.Add('')
    }

    if ($Report.Portable.Count) {
        $lines.Add('### Portable Notepad++ (DwarFS lower)')
        $lines.Add('')
        $lines.Add('| Upper | Parent lookup | Check | Result | Failure detail |')
        $lines.Add('| --- | --- | --- | --- | --- |')
        foreach ($row in $Report.Portable) {
            $detail = if ($row.Detail) { ConvertTo-SummaryCell $row.Detail } else { '—' }
            $lines.Add("| $($row.Upper) | $($row.Mode) | $($row.Phase) | $($row.Status) | $detail |")
        }
        $lines.Add('')
        $portablePassed = @($Report.Portable | Where-Object Status -eq 'Passed').Count
        Write-Host "Portable Notepad++ summary written: $portablePassed/$($Report.Portable.Count) executed checks passed"
    }

    if ($Report.WinFsp.Count) {
        $lines.Add('### WinFsp external mount suites')
        $lines.Add('')
        $lines.Add('These counts exclude separate POSIX runs and direct native controls.')
        if ($Report.Inventory) {
            $info = $Report.Inventory
            $lines.Add('')
            $lines.Add("$($info.Registered) tests registered; $($info.Default) in the default mount suites.")
            foreach ($reason in $info.Exclusions.Keys) {
                $lines.Add("- $(ConvertTo-SummaryCell $reason): $($info.Exclusions[$reason] -join ', ')")
            }
        }
        $lines.Add('')
        $lines.Add('| Backing pair | Mount | Cases | Passed | Known warnings | Unexpected failure or missing results |')
        $lines.Add('| --- | --- | ---: | ---: | ---: | --- |')
        foreach ($row in $Report.WinFsp) {
            $errors = if ($row.Errors.Count) { ConvertTo-SummaryCell ($row.Errors -join [Environment]::NewLine) } else { '—' }
            $lines.Add("| $($row.Backend) | $($row.Mode) | $($row.Cases) | $($row.Passed) | $($row.Warnings.Count) | $errors |")
        }
        $lines.Add('')

        $warnings = @($Report.WinFsp | ForEach-Object { $_.Warnings })
        if ($warnings.Count) {
            $lines.Add('#### Matched known warnings')
            $lines.Add('')
            $lines.Add('| Test | Attribution | Matched assertion | Occurrences |')
            $lines.Add('| --- | --- | --- | ---: |')
            $groups = $warnings | Group-Object { "$($_.Name)/$($_.Control)/$($_.Assertion)" } | Sort-Object Name
            foreach ($group in $groups) {
                $item = $group.Group[0]
                $lines.Add("| $($item.Name) | $(ConvertTo-SummaryCell $item.Control) | $($item.Assertion) | $($group.Count) |")
            }
            $lines.Add('')
        }

        $passed = ($Report.WinFsp | Measure-Object Passed -Sum).Sum
        $overview = "Windows CI summary written: $($Report.Matrix.Count) matrix phases, $($Report.WinFsp.Count) external mount suites, $passed passes and $($warnings.Count) matched warnings (excludes POSIX and native controls)"
    }

    try {
        Add-WindowsBenchmarkSummary $lines (Split-Path -Parent $Path) $Report.Benchmark
    } catch {
        $problem = $_.Exception.GetBaseException().Message
        $lines.Add("Could not render the benchmark tables: $(ConvertTo-SummaryCell $problem). Check the raw CSV artifact.")
        Write-Warning "Windows benchmark summary failed: $problem"
    }
    Set-Content -LiteralPath $Path -Value ($lines -join [Environment]::NewLine) -Encoding utf8NoBOM
    if ($overview) { Write-Host $overview }
}
