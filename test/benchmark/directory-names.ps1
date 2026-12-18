# Isolate name storage or entry initialization; don't change backing I/O or snapshots.
param([string] $Sdk, [string] $WorkDir, [string] $ResultPath,
      [switch] $EntryInit)
$ErrorActionPreference = 'Stop'
$null = [IO.Directory]::CreateDirectory($WorkDir)
$sourceDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../src')).Path
$probe = Join-Path $WorkDir 'large-directory.exe'
& cl.exe /nologo /utf-8 /O2 /W3 (Join-Path $PSScriptRoot 'native/large-directory.c') "/Fo:$(Join-Path $WorkDir 'large-directory.obj')" "/Fe:$probe"
if ($LASTEXITCODE -ne 0) { throw 'Could not build directory names probe' }

$implementation = [IO.File]::ReadAllText((Join-Path $sourceDir 'directory-query.inc')).Replace([string][char]13, '')
function Replace-VariantAnchor([string] $Source, [string] $Anchor, [string] $Replacement) {
    $Anchor = $Anchor.Replace([string][char]13, '')
    $Replacement = $Replacement.Replace([string][char]13, '')
    if ([regex]::Matches($Source, [regex]::Escape($Anchor)).Count -ne 1) {
        throw "Update the directory variant for its production baseline: $Anchor"
    }
    $Source.Replace($Anchor, $Replacement)
}
# Reconstruct the former key format in scratch builds for like-for-like measurements.
function Get-UncachedDirectoryNameSource([string] $Source) {
    $output = $Source
    $withHash = @'
enum { NameHashChars = sizeof(ULONG) / sizeof(WCHAR) };
C_ASSERT(sizeof(ULONG) % sizeof(WCHAR) == 0);

/* Arena keys carry their cached FNV hash in front of the UTF-16 name.
   The arena is WCHAR-aligned, so read/write the hash with memcpy. */
static ULONG StoredDirectoryHash(PCWSTR Name) {
  ULONG Hash;
  memcpy(&Hash, Name - NameHashChars, sizeof Hash);
  return Hash;
}

static PWSTR NameSetStore(NAMESET *Set, PCWSTR Name, ULONG Hash) {
'@
    $withoutHash = 'static PWSTR NameSetStore(NAMESET *Set, PCWSTR Name) {'
    $output = Replace-VariantAnchor $output $withHash $withoutHash
    $output = Replace-VariantAnchor $output '  SIZE_T Chars = wcslen(Name) + 1 + NameHashChars;' '  SIZE_T Chars = wcslen(Name) + 1;'
    $withHash = @'
  memcpy(Stored, &Hash, sizeof Hash);
  Stored += NameHashChars;
  memcpy(Stored, Name, (Chars - NameHashChars) * sizeof(WCHAR));
  return Stored;
'@
    $withoutHash = @'
  memcpy(Stored, Name, Chars * sizeof(WCHAR));
  return Stored;
'@
    $output = Replace-VariantAnchor $output $withHash $withoutHash
    $output = Replace-VariantAnchor $output 'ULONG j = StoredDirectoryHash(e)' 'ULONG j = NameHash(e)'
    $withHash = @'
  ULONG Hash = NameHash(Name);
  ULONG i = Hash & (Set->Capacity - 1);
'@
    $withoutHash = '  ULONG i = NameHash(Name) & (Set->Capacity - 1);'
    $output = Replace-VariantAnchor $output $withHash $withoutHash
    $output = Replace-VariantAnchor $output 'NameSetStore(Set, Name, Hash);' 'NameSetStore(Set, Name);'
    $output = Replace-VariantAnchor $output 'if (StoredDirectoryHash(e) == Hash && SameDirectoryName(e, Name))' 'if (SameDirectoryName(e, Name))'
    $output
}

$variants = @{ uncached = $implementation }
$directoryNames = [IO.File]::ReadAllText((Join-Path $sourceDir 'directory-names.inc')).Replace([string][char]13, '')
$uncached = Get-UncachedDirectoryNameSource $directoryNames
if ($EntryInit) {
    # WinFsp v2.2 AddDirInfo copies exactly Size bytes, then advances by
    # the aligned length. The output header is initialized and the name
    # bytes contributing to Size are written separately by memcpy.
    $variants['header-only'] = Replace-VariantAnchor $implementation 'memset(Di, 0, sizeof DiBuf);' `
        'memset(Di, 0, FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf));'
    $variants['hash-cache'] = $implementation
    $arms = @('uncached', 'header-only', 'hash-cache')
} else {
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

    # The compact candidate is built from a scratch copy and never shipped.
    $names = $uncached
    $helpers = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'directory-names-compact.inc') -Raw
    $compact = Replace-VariantAnchor $names 'static PWSTR NameSetStore' ($helpers + [Environment]::NewLine + 'static PWSTR NameSetStore')
    $compact = Replace-VariantAnchor $compact '  SIZE_T Chars = wcslen(Name) + 1;' @'
      SIZE_T Length = 0;
      USHORT CharacterBits = 0;
      for (; Name[Length]; ++Length)
        CharacterBits |= (USHORT)Name[Length];
      BOOLEAN Ascii = CharacterBits < 0x80;
      SIZE_T Chars = Ascii ? 1 + (Length + 2) / 2 : Length + 1;
'@
    $compact = Replace-VariantAnchor $compact '  memcpy(Stored, Name, Chars * sizeof(WCHAR));' @'
      if (Ascii) {
        *Stored = 0;
        BYTE *Key = (BYTE *)(Stored + 1);
        for (SIZE_T Index = 0; Index < Length; ++Index)
          Key[Index] = (BYTE)FoldDirectoryChar(Name[Index]);
        Key[Length] = 0;
      } else {
        memcpy(Stored, Name, Chars * sizeof(WCHAR));
      }
'@
    $compact = Replace-VariantAnchor $compact 'ULONG j = NameHash(e)' 'ULONG j = StoredNameHash(e)'
    $compact = Replace-VariantAnchor $compact 'if (SameDirectoryName(e, Name))' 'if (SameStoredName(e, Name))'

    $variants['no-nameset'] = $variant
    $variants['compact'] = $implementation
    $arms = @('uncached', 'no-nameset', 'compact')
}
$servers = @{}
foreach ($arm in $arms) {
    $dir = [IO.Directory]::CreateDirectory((Join-Path $WorkDir "src-$arm")).FullName
    Copy-Item -LiteralPath (Join-Path $sourceDir 'ovlfs.c') -Destination $dir
    [IO.File]::WriteAllText((Join-Path $dir 'directory-query.inc'), $variants[$arm])
    $exe = Join-Path $WorkDir "directory-$arm.exe"
    $names = switch ($arm) {
        'compact' { $compact }
        'hash-cache' { $directoryNames }
        default { $uncached }
    }
    [IO.File]::WriteAllText((Join-Path $dir 'directory-names.inc'), $names)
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
$upperMerged = [IO.Directory]::CreateDirectory((Join-Path $upper 'merged')).FullName
$lowerMerged = [IO.Directory]::CreateDirectory((Join-Path $lower 'merged')).FullName
$upperAccent = ([string][char]0xC9) + 'tage.txt'
$lowerAccent = ([string][char]0xE9) + 'tage.txt'
$decomposed = 'e' + ([string][char]0x301) + 'tage.txt'
# These distinct ASCII keys share the current 32-bit folded FNV hash.
$collidingNames = @('collision-o2zotx.txt', 'collision-lge63m.txt')
foreach ($name in (@('SHADOW.txt', $upperAccent) + $collidingNames)) {
    [IO.File]::WriteAllText((Join-Path $upperMerged $name), 'upper')
}
foreach ($name in @('shadow.txt', $lowerAccent, $decomposed, 'hidden.txt')) {
    [IO.File]::WriteAllText((Join-Path $lowerMerged $name), 'lower')
}

$caseArms = if ($EntryInit) { @('uncached', 'header-only', 'hash-cache') } else { @('uncached', 'compact') }
$longName = ('x' * 249) + [char]0x03C9 + '.txt'
$longFile = Join-Path $upper $longName
[IO.File]::WriteAllText($longFile, 'long name with visible metadata')
$longTime = [datetime]::new(2020, 3, 4, 12, 0, 0, [DateTimeKind]::Utc)
[IO.File]::SetLastWriteTimeUtc($longFile, $longTime)
[IO.File]::SetAttributes($longFile, 'Hidden, Archive')
foreach ($caseArm in $caseArms) {
    $tag = "directory-case-$caseArm"
    $caseMount = Join-Path $root $tag
    [IO.File]::WriteAllText((Join-Path $upper 'ready.txt'), 'ready')
    $ready = Join-Path $caseMount 'ready.txt'
    $server = Start-Filesystem $servers[$caseArm] @('-l', $lower, '-u', $upper, '-m', $tag)
    try {
        Wait-Path $ready $server
        $longEntry = @([IO.DirectoryInfo]::new($caseMount).GetFiles() | Where-Object Name -ceq $longName)
        if ($longEntry.Count -ne 1 -or $longEntry[0].Length -ne [IO.FileInfo]::new($longFile).Length -or
            $longEntry[0].LastWriteTimeUtc -ne $longTime -or
            !($longEntry[0].Attributes -band [IO.FileAttributes]::Hidden)) {
            throw "Long directory entry metadata changed in $caseArm"
        }
        Write-Host "DIR-ENTRY-METADATA $caseArm verified 254-character UTF-16 name, size, hidden bit and time"
        foreach ($mode in @('ordinary', 'sensitive')) {
            $files = @([IO.Directory]::GetFiles((Join-Path $caseMount $mode)) | ForEach-Object { [IO.Path]::GetFileName($_) })
            $accent = ([string][char]0xE9) + 'tage.txt'
            if ($files.Count -ne 2 -or @($files | Where-Object { $_ -ieq 'name.txt' }).Count -ne 1 -or
                @($files | Where-Object { $_ -ieq $accent }).Count -ne 1) {
                throw ('Unexpected deduplication in {0}/{1}: {2}' -f $caseArm, $mode, ($files -join ', '))
            }
            Write-Host "CASE-OVERLAY $caseArm $mode names=$($files.Count)"
        }
        $view = Join-Path $caseMount 'merged'
        $hidden = Join-Path $view 'hidden.txt'
        if ($caseArm -eq 'uncached') { [IO.File]::Delete($hidden) }
        $actual = @([IO.Directory]::GetFiles($view) | ForEach-Object { [IO.Path]::GetFileName($_) })
        if ($actual.Count -ne 5 -or @($collidingNames | Where-Object { $_ -cnotin $actual }).Count -or 'SHADOW.txt' -cnotin $actual -or $upperAccent -cnotin $actual -or
            $decomposed -cnotin $actual -or [IO.File]::Exists($hidden) -or
            [IO.File]::ReadAllText((Join-Path $lowerMerged 'hidden.txt')) -ne 'lower') {
            throw "Merged names or persisted whiteout changed for $caseArm"
        }
        Write-Host "CASE-MERGE $caseArm preserved upper spelling, distinct decomposed and colliding names, and whiteout"
    } finally {
        Stop-Filesystem $server
        Wait-Path $ready $null -Unmounted
    }
}

$rows = [Collections.Generic.List[object]]::new()
$phaseRows = [Collections.Generic.List[object]]::new()
if ($EntryInit) { . (Join-Path $PSScriptRoot 'directory-phases.ps1') }
foreach ($workload in @('ascii', 'mixed')) {
    # Use the same name and backing directory for all arms of this workload.
    $entries = [IO.Directory]::CreateDirectory((Join-Path $upper 'entries')).FullName
    $seed = if ($workload -eq 'mixed') { 'seed-mixed' } else { 'seed' }
    $scan = if ($workload -eq 'mixed') { 'single-mixed' } else { 'single' }
    & $probe $seed $entries
    if ($LASTEXITCODE -ne 0) { throw "Could not seed 100,000 $workload NTFS names" }
    $null = & $probe $scan $entries
    if ($LASTEXITCODE -ne 0) { throw "The direct NTFS fixture did not enumerate all $workload names" }
    foreach ($round in 1..6) {
        for ($slot = 0; $slot -lt $arms.Count; ++$slot) {
            $arm = $arms[($round - 1 + $slot) % $arms.Count]
            $tag = "directory-names-$workload-$arm-$round"
            $path = Join-Path $root $tag
            $ready = Join-Path $path 'ready.txt'
            $server = Start-Filesystem $servers[$arm] @('-l', $lower, '-u', $upper, '-m', $tag)
            try {
                Wait-Path $ready $server
                $server.Refresh()
                $before = $server.PeakWorkingSet64
                $line = & $probe $scan (Join-Path $path 'entries')
                if ($LASTEXITCODE -ne 0) { throw "Directory names probe failed for $tag" }
                $sample = $line | ConvertFrom-Csv
                if ([long]$sample.entries -ne 100000) { throw "Incorrect enumeration count for $tag" }
                $server.Refresh()
                $peak = ($server.PeakWorkingSet64 - $before) / 1MB
                $rows.Add([pscustomobject]@{
                    workload = $workload; arm = $arm; round = $round; order = 1 + $slot; entries = [long]$sample.entries
                    first_ms = $sample.first_ms; full_ms = $sample.full_ms; peak_ws_growth_mib = $peak
                })
                Write-Host "DIR-NAMESET $workload $arm round=$round entries=$($sample.entries) first_ms=$($sample.first_ms) full_ms=$($sample.full_ms) peak_ws_growth_mib=$peak"
            } finally {
                Stop-Filesystem $server
                Wait-Path $ready $null -Unmounted
            }
        }
    }
    if ($EntryInit) {
        $phaseSamples = @(Measure-DirectoryPhases $Sdk $WorkDir $probe $workload $scan $lower $upper)
        foreach ($sample in $phaseSamples) { $phaseRows.Add($sample) }
    }
    [IO.Directory]::Delete($entries, $true)
}
if ($rows.Count -ne (12 * $arms.Count)) { throw 'Incomplete directory names comparisons' }
$rows | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
if ($EntryInit) {
    if ($phaseRows.Count -ne 18) { throw 'Incomplete directory phase traces' }
    foreach ($mode in @('phases', 'detail')) {
        $report = Join-Path (Split-Path -Parent $ResultPath) "windows-mount-bench.profile-directory-$mode.csv"
        $samples = if ($mode -eq 'phases') { $phaseRows | Where-Object mode -eq 'phases' }
                   else { $phaseRows | Where-Object mode -ne 'phases' }
        $samples | Export-Csv -LiteralPath $report -NoTypeInformation
    }
}
