# Compare a root-relative NT attribute query in a disposable benchmark build.
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Lower,
    [Parameter(Mandatory)] [string] $NtfsLower,
    [Parameter(Mandatory)] [string] $OverlayPath,
    [Parameter(Mandatory)] [string] $ControlMount,
    [Parameter(Mandatory)] [string] $ControlUpper,
    [Parameter(Mandatory)] [string] $Sdk,
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $ResultPath
)
$ErrorActionPreference = 'Stop'
$sourceDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../src')).Path
$variant = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'src')).FullName
Copy-Item -LiteralPath (Join-Path $sourceDir 'ovlfs.c') -Destination $variant
$implementation = Get-Content -LiteralPath (Join-Path $sourceDir 'reparse-read.inc') -Raw
$needle = '    Attr = GetFileAttributesW(Path);'
$walkEntry = '  PWSTR Part = Copy + (*Copy == L''\\'');'
$walkExit = [regex]'(?m)^  free\(Copy\);(?=\r?$)'
if ([regex]::Matches($implementation, [regex]::Escape($needle)).Count -ne 1 -or
    $walkExit.Matches($implementation).Count -ne 1 -or
    [regex]::Matches($implementation, [regex]::Escape($walkEntry)).Count -ne 1) {
    throw 'Update parent-query benchmark to match its production lookup site'
}
$helper = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'native/parent-query.inc') -Raw
$attributeHook = @'
#ifndef BENCH_PARENT_BATCHED
    Attr = Checked ? BenchParentAttributes(Name, Path) : GetFileAttributesW(Path);
#else
    Attr = GetFileAttributesW(Path);
#endif
'@
$implementation = $implementation.Replace($needle, $attributeHook)
$walkHook = @'
#ifdef BENCH_PARENT_BATCHED
  BOOL FirstUpperDirectory;
  if (BenchTryParentPrefix(Copy, First - Name, Checked, &FirstUpperDirectory)) {
    free(Copy);
    return STATUS_SUCCESS;
  }
  if (FirstUpperDirectory) {
    Part = Copy + (First - Name) + 1;
    First = wcschr(First + 1, L'\\');
  }
#endif
'@
$implementation = $implementation.Replace($walkEntry, $walkEntry + [Environment]::NewLine + $walkHook)
$implementation = $walkExit.Replace($implementation, "  BenchEndParentWalk();`n  free(Copy);")
Set-Content -LiteralPath (Join-Path $variant 'reparse-read.inc') -Encoding utf8NoBOM -NoNewline -Value (
    $helper + [Environment]::NewLine + $implementation)
$entry = Join-Path $variant 'ovlfs.c'
$arms = @('control', 'scoped', 'batched')
$mounts = @{ control = $ControlMount }
$uppers = @{ control = $ControlUpper }
$servers = @{}
try {
    foreach ($arm in $arms | Where-Object { $_ -ne 'control' }) {
        $exe = Join-Path $WorkDir "parent-$arm.exe"
        $object = Join-Path $WorkDir "parent-$arm.obj"
        $defines = @('/DBENCH_PARENT_SCOPED')
        if ($arm -eq 'batched') { $defines += '/DBENCH_PARENT_BATCHED' }
        & cl.exe /nologo /utf-8 /O2 /W3 @defines /I (Join-Path $Sdk 'inc') /I $sourceDir $entry "/Fo:$object" /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$exe"
        if ($LASTEXITCODE -ne 0) { throw "Parent query benchmark build failed: $arm" }
        $uppers[$arm] = [IO.Directory]::CreateDirectory((Join-Path $WorkDir "$arm-upper")).FullName
        $mounts[$arm] = Join-Path $WorkDir "$arm-mount"
        $process = Start-BenchProcess $exe @('-l', $Lower, '-u', $uppers[$arm], '-m', $mounts[$arm]) $WorkDir -Capture
        $servers[$arm] = $process
        Wait-BenchMount $process $mounts[$arm]
    }
    foreach ($arm in $arms) {
        $target = [IO.Directory]::CreateDirectory((Join-Path $uppers[$arm] 'attribute-probe\target')).FullName
        [IO.File]::WriteAllText((Join-Path $target 'parent-query.txt'), 'overlay upper target')
        $reached = Join-Path $mounts[$arm] 'attribute-probe\links\a00\parent-query.txt'
        if ([IO.File]::ReadAllText($reached) -cne 'overlay upper target') {
            throw "Parent link did not resolve via the merged view: $arm"
        }
        $nested = [IO.Directory]::CreateDirectory((Join-Path $target 'nested')).FullName
        [IO.File]::WriteAllText((Join-Path $nested 'parent-query.txt'), 'overlay nested target')
        $nestedLink = Join-Path $mounts[$arm] 'attribute-probe\links\a00\nested\parent-query.txt'
        if ([IO.File]::ReadAllText($nestedLink) -cne 'overlay nested target') {
            throw "Intermediate parent link did not resolve via the merged view: $arm"
        }
        $whiteout = ([string][char]0xF03A) + 'whiteout' + [char]0xF02E
        $markers = [IO.Directory]::CreateDirectory((Join-Path $uppers[$arm] "parent-query\$whiteout")).FullName
        [IO.File]::WriteAllBytes((Join-Path $markers 'hidden'), [byte[]]::new(0))
        $inside = Join-Path $mounts[$arm] 'parent-query\hidden\child.txt'
        if (![IO.File]::Exists((Join-Path $Lower 'parent-query\hidden\child.txt'))) {
            throw 'Missing backing whiteout test fixture'
        }
        try {
            $reader = [IO.File]::OpenRead($inside)
            $reader.Dispose()
            throw "Ancestor whiteout leaked a backing child: $arm"
        } catch [IO.DirectoryNotFoundException], [IO.FileNotFoundException] {}
        $covered = Join-Path $mounts[$arm] 'shadow-parent\a\b\entry.txt'
        if ([IO.File]::ReadAllText((Join-Path $Lower 'shadow-parent\a\b\entry.txt')) -cne 'lower child') {
            throw "Missing backing upper-file shadow fixture: $arm"
        }
        [IO.File]::WriteAllText((Join-Path $uppers[$arm] 'shadow-parent'), 'upper file, not a directory')
        try {
            $reader = [IO.File]::OpenRead($covered)
            $reader.Dispose()
            throw "An upper file unexpectedly acted as a directory: $arm"
        } catch [IO.DirectoryNotFoundException], [IO.FileNotFoundException] {}
    }
    Write-Host 'PASS parent lookup preserves merged links, ancestor whiteouts, and upper-file shadowing'

    $results = [Collections.Generic.List[object]]::new()
    foreach ($workload in @('batch', 'deep', 'missing')) {
        foreach ($arm in $arms) { $null = Get-Sample $workload $mounts[$arm] }
        foreach ($round in 0..5) {
            for ($slot = 0; $slot -lt $arms.Count; $slot++) {
                $arm = $arms[($round + $slot) % $arms.Count]
                $elapsed = Get-Sample $workload $mounts[$arm]
                $results.Add([pscustomobject]@{ workload = $workload; round = $round; arm = $arm; milliseconds = $elapsed })
            }
        }
        foreach ($arm in $arms) {
            $values = @($results | Where-Object { $_.workload -eq $workload -and $_.arm -eq $arm } | ForEach-Object milliseconds)
            Write-Host ('PARENT {0} {1} n={2} median_ms={3:F3} min_ms={4:F3} max_ms={5:F3}' -f $workload, $arm, $values.Count,
                (Get-Median $values), ($values | Measure-Object -Minimum).Minimum, ($values | Measure-Object -Maximum).Maximum)
        }
    }
    $results | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
    & (Join-Path $PSScriptRoot 'parent-depth.ps1') -DwarfsLower $Lower -NtfsLower $NtfsLower `
        -ControlPath $OverlayPath -BatchedPath (Join-Path $WorkDir 'parent-batched.exe') -Sdk $Sdk `
        -WorkDir (Join-Path $WorkDir 'parent-depth') `
        -ResultPath ([IO.Path]::ChangeExtension($ResultPath, '.profile-parent-depth.csv'))
} finally {
    foreach ($arm in $servers.Keys) {
        $process = $servers[$arm]
        try {
            if (!$process.HasExited) {
                $process.Kill($true)
                if (!$process.WaitForExit(5000)) { throw "Parent benchmark process did not stop: $arm" }
            }
            $log = $process.StandardOutput.ReadToEnd()
            if ($log -match 'PARENT native relative directory query exercised') {
                Write-Host "PASS native root-relative parent query exercised: $arm"
            } else {
                Write-Warning "Native root-relative parent query was not exercised; timings only measure fallback: $arm"
            }
        } finally { $process.Dispose() }
    }
}
