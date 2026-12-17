# Assert parent lookup behavior on the real build and its baseline, then measure.
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Lower,
    [Parameter(Mandatory)] [string] $NtfsLower,
    [Parameter(Mandatory)] [string] $OverlayPath,
    [Parameter(Mandatory)] [string] $BaselinePath,
    [switch] $BaselineSupportsBatch,
    [Parameter(Mandatory)] [string] $CurrentMount,
    [Parameter(Mandatory)] [string] $CurrentUpper,
    [Parameter(Mandatory)] [string] $BaselineMount,
    [Parameter(Mandatory)] [string] $BaselineUpper,
    [Parameter(Mandatory)] [string] $Sdk,
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $ResultPath
)
$ErrorActionPreference = 'Stop'
$arms = @('baseline', 'current')
$mounts = @{ baseline = $BaselineMount; current = $CurrentMount }
$uppers = @{ baseline = $BaselineUpper; current = $CurrentUpper }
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
    # Recreate the upper directory; its whiteout must still hide lower descendants.
    $null = [IO.Directory]::CreateDirectory((Join-Path $uppers[$arm] 'parent-query\hidden'))
    $inside = Join-Path $mounts[$arm] 'parent-query\hidden\a\b\c\child.txt'
    if (![IO.File]::Exists((Join-Path $Lower 'parent-query\hidden\a\b\c\child.txt'))) {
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

& (Join-Path $PSScriptRoot 'parent-depth.ps1') -DwarfsLower $Lower -NtfsLower $NtfsLower `
    -ControlPath $BaselinePath -BatchedPath $OverlayPath -BaselineSupportsBatch:$BaselineSupportsBatch -Sdk $Sdk -WorkDir $WorkDir `
    -ResultPath $ResultPath
