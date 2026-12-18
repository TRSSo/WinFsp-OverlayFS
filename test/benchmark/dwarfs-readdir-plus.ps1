# Trace the pinned DwarFS binary, then independently isolate the capability
# on a transparent WinFsp FUSE3 fixture. Do not patch the vendor binary.
param([string] $Dwarfs, [string] $MkDwarfs, [string] $Sdk, [uint16] $FixtureOwner,
      [uint16] $FixtureGroup, [string] $WorkDir, [string] $Probe, [string] $ResultPath)
$ErrorActionPreference = 'Stop'
$null = [IO.Directory]::CreateDirectory($WorkDir)
$seed = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'trace-seed')).FullName
$entries = [IO.Directory]::CreateDirectory((Join-Path $seed 'entries')).FullName
[IO.File]::WriteAllText((Join-Path $seed 'ready.txt'), 'ready')
$expected = @(0..255 | ForEach-Object { 'trace-{0:D4}.txt' -f $_ })
foreach ($name in $expected) { [IO.File]::WriteAllText((Join-Path $entries $name), $name) }
$image = Join-Path $WorkDir 'trace.dwarfs'
& $MkDwarfs -i $seed -o $image "--set-owner=$FixtureOwner" "--set-group=$FixtureGroup" '--chmod=u+w'
if ($LASTEXITCODE -ne 0) { throw 'Could not pack the DwarFS readdir trace fixture' }
$original = (Get-FileHash -LiteralPath $image).Hash
$tag = 'readdir-trace-dwarfs'
$path = Join-Path $root $tag
$ready = Join-Path $path 'ready.txt'
$dwarfsServer = Start-Filesystem $Dwarfs @($image, $tag, '-o', 'case_insensitive,debuglevel=debug', '-f') -CaptureError
$readLog = $dwarfsServer.StandardError.ReadToEndAsync()
try {
    Wait-Path $ready $dwarfsServer
    $names = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    foreach ($file in [IO.Directory]::GetFiles((Join-Path $path 'entries'))) {
        $null = $names.Add([IO.Path]::GetFileName($file))
    }
    if (!$names.SetEquals([string[]]$expected)) { throw 'DwarFS trace did not enumerate every entry' }
    # Let debug output written by the completed request drain before stopping.
    Start-Sleep -Milliseconds 150
} finally {
    try {
        if (!$dwarfsServer.HasExited) {
            $dwarfsServer.Kill($true)
            if (!$dwarfsServer.WaitForExit(5000)) { throw 'DwarFS trace mount did not stop' }
        }
        $log = $readLog.GetAwaiter().GetResult()
    } finally {
        $dwarfsServer.Dispose()
    }
}
Wait-Path $ready $null -Unmounted
if ((Get-FileHash -LiteralPath $image).Hash -ne $original) { throw 'DwarFS trace image changed' }
$readdir = [regex]::Matches($log, '\bop_readdir\(/entries,\s*0\)').Count
$matches = [regex]::Matches($log, '\bop_getattr\(/entries/(trace-\d{4}\.txt)\)')
$seen = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
foreach ($entry in $matches) { $null = $seen.Add($entry.Groups[1].Value) }
Write-Host "DWARFS-READDIR-TRACE entries=$($expected.Count) listing_calls=$readdir child_getattrs=$($matches.Count) unique_child_getattrs=$($seen.Count)"
if ($readdir -ne 1 -or $matches.Count -ne $expected.Count -or !$seen.SetEquals([string[]]$expected)) {
    Write-Host ($log -split '\r?\n' | Select-Object -Last 12 | Out-String)
    throw 'DwarFS trace did not observe one metadata fallback per enumerated file'
}

$traceReport = Join-Path (Split-Path -Parent $ResultPath) 'windows-mount-bench.profile-dwarfs-readdir-trace.csv'
[pscustomobject]@{
    arm = 'pinned-dwarfs'; entries = $expected.Count; readdir = $readdir; getattr = $matches.Count; unique = $seen.Count
} | Export-Csv -LiteralPath $traceReport -NoTypeInformation

$fuseExe = Join-Path $WorkDir 'readdir-plus.exe'
& cl.exe /nologo /utf-8 /O2 /W3 /I (Join-Path $Sdk 'inc/fuse3') /I (Join-Path $Sdk 'inc') `
    (Join-Path $PSScriptRoot 'native/readdir-plus.c') "/Fo:$(Join-Path $WorkDir 'readdir-plus.obj')" `
    /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib "/OUT:$fuseExe"
if ($LASTEXITCODE -ne 0) { throw 'Could not build WinFsp FUSE3 readdir-plus fixture' }
$rows = [Collections.Generic.List[object]]::new()
foreach ($round in 1..6) {
    $arms = if ($round % 2) { @('baseline', 'plus') } else { @('plus', 'baseline') }
    foreach ($arm in $arms) {
        $tag = "readdir-$arm-$round"
        $mount = Join-Path $root $tag
        $ready = Join-Path $mount 'entries'
        $server = Start-Filesystem $fuseExe @($arm, $tag)
        try {
            Wait-Path $ready $server -Directory
            $values = & $Probe fuse-fixture (Join-Path $mount 'entries')
            if ($LASTEXITCODE -ne 0) { throw "FUSE3 directory names or file sizes changed in $tag" }
            $sample = $values | ConvertFrom-Csv
            $counters = [IO.File]::ReadAllText((Join-Path $mount 'metrics.txt')).Trim() -split ','
            $expectedGetattr = if ($arm -eq 'plus') { 0 } else { 100000 }
            if ($counters.Count -ne 3 -or [int]$counters[0] -ne 1 -or
                [int]$counters[1] -ne [int]($arm -eq 'plus') -or [int]$counters[2] -ne $expectedGetattr) {
                throw "Unexpected WinFsp FUSE3 call counts in $tag ($counters)"
            }
            $rows.Add([pscustomobject]@{
                arm = $arm; round = $round; entries = [long]$sample.entries
                readdir = [int]$counters[0]; plus_requests = [int]$counters[1]; getattr = [int]$counters[2]
                first_ms = $sample.first_ms; full_ms = $sample.full_ms
            })
            Write-Host "FUSE-READDIR-PLUS $arm round=$round entries=$($sample.entries) readdir=$($counters[0]) plus_requests=$($counters[1]) getattr=$($counters[2]) first_ms=$($sample.first_ms) full_ms=$($sample.full_ms)"
        } finally {
            Stop-Filesystem $server
            Wait-Path $ready $null -Unmounted -Directory
        }
    }
}
if ($rows.Count -ne 12) { throw 'Incomplete WinFsp readdir-plus A/B' }
$rows | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
