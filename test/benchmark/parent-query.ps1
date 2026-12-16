# Compare a root-relative NT attribute query in a disposable benchmark build.
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Lower,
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
if ([regex]::Matches($implementation, [regex]::Escape($needle)).Count -ne 1) {
    throw 'Update parent-query benchmark to match its production lookup site'
}
$helper = Get-Content -LiteralPath (Join-Path $PSScriptRoot 'native/parent-query.inc') -Raw
Set-Content -LiteralPath (Join-Path $variant 'reparse-read.inc') -Encoding utf8NoBOM -NoNewline -Value (
    $helper + [Environment]::NewLine + $implementation.Replace(
        $needle, '    Attr = Checked ? BenchParentAttributes(Name, Path) : GetFileAttributesW(Path);'))
$exe = Join-Path $WorkDir 'parent-query.exe'
$entry = Join-Path $variant 'ovlfs.c'
$object = Join-Path $WorkDir 'parent-query.obj'
& cl.exe /nologo /utf-8 /O2 /W3 /I (Join-Path $Sdk 'inc') /I $sourceDir $entry "/Fo:$object" /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$exe"
if ($LASTEXITCODE -ne 0) { throw 'Parent query benchmark build failed' }

$upper = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'relative-upper')).FullName
$mount = Join-Path $WorkDir 'relative-mount'
$process = Start-BenchProcess $exe @('-l', $Lower, '-u', $upper, '-m', $mount) $WorkDir -Capture
try {
    Wait-BenchMount $process $mount
    $mounts = @{ control = $ControlMount; relative = $mount }
    $uppers = @{ control = $ControlUpper; relative = $upper }
    foreach ($arm in @('control', 'relative')) {
        $target = [IO.Directory]::CreateDirectory((Join-Path $uppers[$arm] 'attribute-probe\target')).FullName
        [IO.File]::WriteAllText((Join-Path $target 'parent-query.txt'), 'overlay upper target')
        $reached = Join-Path $mounts[$arm] 'attribute-probe\links\a00\parent-query.txt'
        if ([IO.File]::ReadAllText($reached) -cne 'overlay upper target') {
            throw "Parent link did not resolve via the merged view: $arm"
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
    }
    Write-Host 'PASS parent lookup preserves merged directory links and ancestor whiteouts'

    $results = [Collections.Generic.List[object]]::new()
    foreach ($workload in @('batch', 'deep', 'missing')) {
        foreach ($arm in @('control', 'relative')) { $null = Get-Sample $workload $mounts[$arm] }
        foreach ($round in 0..4) {
            $order = if ($round % 2) { @('relative', 'control') } else { @('control', 'relative') }
            foreach ($arm in $order) {
                $elapsed = Get-Sample $workload $mounts[$arm]
                $results.Add([pscustomobject]@{ workload = $workload; round = $round; arm = $arm; milliseconds = $elapsed })
            }
        }
        foreach ($arm in @('control', 'relative')) {
            $values = @($results | Where-Object { $_.workload -eq $workload -and $_.arm -eq $arm } | ForEach-Object milliseconds)
            Write-Host ('PARENT {0} {1} n={2} median_ms={3:F3} min_ms={4:F3} max_ms={5:F3}' -f $workload, $arm, $values.Count,
                (Get-Median $values), ($values | Measure-Object -Minimum).Minimum, ($values | Measure-Object -Maximum).Maximum)
        }
    }
    $results | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
} finally {
    if (!$process.HasExited) {
        $process.Kill($true)
        $null = $process.WaitForExit(5000)
    }
    $log = $process.StandardOutput.ReadToEnd()
    $process.Dispose()
    if ($log -match 'PARENT native relative directory query exercised') {
        Write-Host 'PASS native root-relative parent query exercised'
    } else {
        Write-Warning 'Native root-relative parent query was not exercised; timings only measure fallback'
    }
}
