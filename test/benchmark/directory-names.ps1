# Compare only the name set, not streaming, buffer size, or backing I/O.
param([string] $Sdk, [string] $WorkDir, [string] $ResultPath)
$ErrorActionPreference = 'Stop'
$null = [IO.Directory]::CreateDirectory($WorkDir)
$sourceDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../src')).Path
$probe = Join-Path $WorkDir 'large-directory.exe'
& cl.exe /nologo /utf-8 /O2 /W3 (Join-Path $PSScriptRoot 'native/large-directory.c') "/Fo:$(Join-Path $WorkDir 'large-directory.obj')" "/Fe:$probe"
if ($LASTEXITCODE -ne 0) { throw 'Could not build directory names probe' }

$implementation = [IO.File]::ReadAllText((Join-Path $sourceDir 'directory-query.inc')).Replace([string][char]13, '')
function Replace-VariantAnchor([string] $Source, [string] $Anchor, [string] $Replacement) {
    if ([regex]::Matches($Source, [regex]::Escape($Anchor)).Count -ne 1) {
        throw "Update the directory names variant for its production baseline: $Anchor"
    }
    $Source.Replace($Anchor, $Replacement)
}
$variant = Replace-VariantAnchor $implementation 'char Seen = NameSetInsert(Set, Name);' 'char Seen = Set ? NameSetInsert(Set, Name) : 0;'
$variant = Replace-VariantAnchor $variant '  if (NT_SUCCESS(R) && HasMarkers) {' @'
  if (NT_SUCCESS(R) && HasMarkers && !Set)
    return STATUS_NOT_SUPPORTED;
  if (NT_SUCCESS(R) && HasMarkers) {
'@
$variant = Replace-VariantAnchor $variant '    if (!NameSetInit(&Set, 256)) {' @'
    /* Synthetic benchmark only: never ship this variant. */
    if (Desc->RelName[0] && Desc->RelName[1]) {
      if (wcscmp(Desc->RelName, L"\\entries") || !Desc->UpperExists || HasLowerDirectory(Desc))
        R = STATUS_NOT_SUPPORTED;
      else
        R = OvlEnumLayer(Desc->UpperPath, TRUE, NULL, &Desc->DirBuffer, &R);
    } else if (!NameSetInit(&Set, 256)) {
'@

$arms = @('stock', 'no-nameset')
$servers = @{}
foreach ($arm in $arms) {
    $dir = [IO.Directory]::CreateDirectory((Join-Path $WorkDir "src-$arm")).FullName
    Copy-Item -LiteralPath (Join-Path $sourceDir 'ovlfs.c') -Destination $dir
    $query = if ($arm -eq 'stock') { $implementation } else { $variant }
    [IO.File]::WriteAllText((Join-Path $dir 'directory-query.inc'), $query)
    $exe = Join-Path $WorkDir "directory-$arm.exe"
    & cl.exe /nologo /utf-8 /O2 /W3 /I (Join-Path $Sdk 'inc') /I $sourceDir (Join-Path $dir 'ovlfs.c') "/Fo:$(Join-Path $dir 'ovlfs.obj')" /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$exe"
    if ($LASTEXITCODE -ne 0) { throw "Could not build directory server: $arm" }
    $servers[$arm] = $exe
}

$lower = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'empty-lower')).FullName
$upper = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'ntfs-upper')).FullName
# Compare the per-directory flag and actual collisions on the same NTFS volume.
$caseProbe = Join-Path $WorkDir 'directory-case.exe'
& cl.exe /nologo /utf-8 /O2 /W3 (Join-Path $PSScriptRoot 'native/directory-case.c') "/Fo:$(Join-Path $WorkDir 'directory-case.obj')" "/Fe:$caseProbe"
if ($LASTEXITCODE -ne 0) { throw 'Could not build directory case probe' }
$ordinary = [IO.Directory]::CreateDirectory((Join-Path $upper 'ordinary')).FullName
$sensitive = [IO.Directory]::CreateDirectory((Join-Path $upper 'sensitive')).FullName
$transition = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'case-transition')).FullName
& fsutil.exe file setCaseSensitiveInfo $sensitive enable
if ($LASTEXITCODE -ne 0) { throw 'Could not enable case sensitivity on the empty NTFS fixture' }
foreach ($case in @(@{ Mode = 'ordinary'; Path = $ordinary }, @{ Mode = 'sensitive'; Path = $sensitive },
                    @{ Mode = 'transition'; Path = $transition })) {
    & $caseProbe $case.Mode $case.Path
    if ($LASTEXITCODE -ne 0) { throw "Directory case probe failed for $($case.Mode): $LASTEXITCODE" }
}
$tag = 'directory-case-stock'
$caseMount = Join-Path $root $tag
[IO.File]::WriteAllText((Join-Path $upper 'ready.txt'), 'ready')
$ready = Join-Path $caseMount 'ready.txt'
$server = Start-Filesystem $servers.stock @('-l', $lower, '-u', $upper, '-m', $tag)
try {
    Wait-Path $ready $server
    foreach ($mode in @('ordinary', 'sensitive')) {
        $files = @([IO.Directory]::GetFiles((Join-Path $caseMount $mode)) | ForEach-Object { [IO.Path]::GetFileName($_) })
        $accent = ([string][char]0xE9) + 'tage.txt'
        if ($files.Count -ne 2 -or @($files | Where-Object { $_ -ieq 'name.txt' }).Count -ne 1 -or
            @($files | Where-Object { $_ -ieq $accent }).Count -ne 1) {
            throw ('Unexpected stock OverlayFS deduplication for {0}: {1}' -f $mode, ($files -join ', '))
        }
        Write-Host "CASE-OVERLAY $mode names=$($files.Count)"
    }
} finally {
    Stop-Filesystem $server
    Wait-Path $ready $null -Unmounted
}

$entries = [IO.Directory]::CreateDirectory((Join-Path $upper 'entries')).FullName
& $probe seed $entries
if ($LASTEXITCODE -ne 0) { throw 'Could not seed 100,000 unique upper NTFS names' }
# Warm the backing directory once. Every OverlayFS sample starts with a fresh mount and process.
$null = & $probe single $entries
if ($LASTEXITCODE -ne 0) { throw 'The direct NTFS fixture did not enumerate all names' }

$rows = [Collections.Generic.List[object]]::new()
foreach ($round in 1..6) {
    for ($slot = 0; $slot -lt $arms.Count; ++$slot) {
        $arm = $arms[($round - 1 + $slot) % $arms.Count]
        $tag = "directory-names-$arm-$round"
        $path = Join-Path $root $tag
        $ready = Join-Path $path 'ready.txt'
        $server = Start-Filesystem $servers[$arm] @('-l', $lower, '-u', $upper, '-m', $tag)
        try {
            Wait-Path $ready $server
            $server.Refresh()
            $before = $server.PeakWorkingSet64
            $line = & $probe single (Join-Path $path 'entries')
            if ($LASTEXITCODE -ne 0) { throw "Directory names probe failed for $tag" }
            $sample = $line | ConvertFrom-Csv
            if ([long]$sample.entries -ne 100000) { throw "Incorrect enumeration count for $tag" }
            $server.Refresh()
            $peak = ($server.PeakWorkingSet64 - $before) / 1MB
            $rows.Add([pscustomobject]@{
                arm = $arm; round = $round; order = 1 + $slot; entries = [long]$sample.entries
                first_ms = $sample.first_ms; full_ms = $sample.full_ms; peak_ws_growth_mib = $peak
            })
            Write-Host "DIR-NAMESET $arm round=$round entries=$($sample.entries) first_ms=$($sample.first_ms) full_ms=$($sample.full_ms) peak_ws_growth_mib=$peak"
        } finally {
            Stop-Filesystem $server
            Wait-Path $ready $null -Unmounted
        }
    }
}
if ($rows.Count -ne 12) { throw 'Incomplete directory names comparisons' }
$rows | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
