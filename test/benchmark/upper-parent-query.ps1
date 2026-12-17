# Optional diagnostic only; the production parent walker is unchanged.
param([string] $WorkDir, [string] $Probe, [string] $ResultPath)

$null = [IO.Directory]::CreateDirectory($WorkDir)
$exe = Join-Path $WorkDir 'upper-parent-query.exe'
& cl.exe /nologo /std:c17 /O2 /W3 (Join-Path $PSScriptRoot 'native/upper-parent-query.c') "/Fo:$(Join-Path $WorkDir 'upper-parent-query.obj')" "/Fe:$exe" /link advapi32.lib
if ($LASTEXITCODE -ne 0) { throw 'Upper-parent comparison build failed' }

$samples = [Collections.Generic.List[object]]::new()
function Measure-UpperParentApis([string] $Backend, [string] $Backing) {
    $fixtureRoot = [IO.Directory]::CreateDirectory((Join-Path $Backing 'parent-query-fixture')).FullName
    $null = [IO.Directory]::CreateDirectory((Join-Path $fixtureRoot 'a\b\c\d\e'))
    [IO.File]::WriteAllText((Join-Path $fixtureRoot 'a\file'), 'not a directory')
    $target = [IO.Directory]::CreateDirectory((Join-Path $fixtureRoot 'target')).FullName
    $null = [IO.Directory]::CreateDirectory((Join-Path $target 'child\deep'))
    $junction = [IO.Directory]::CreateDirectory((Join-Path $fixtureRoot 'junction')).FullName
    & $Probe '--link-control' 'raw-set' $junction $target 'dir'
    if ($LASTEXITCODE -ne 0) { throw "Could not create the $Backend junction control" }
    $null = [IO.Directory]::CreateSymbolicLink((Join-Path $fixtureRoot 'link'), 'target')
    $null = [IO.Directory]::CreateSymbolicLink((Join-Path $fixtureRoot 'dangling'), 'absent')

    $identity = [Security.Principal.WindowsIdentity]::GetCurrent().User
    $savedAcl = @{}
    $access = [Security.AccessControl.AccessControlSections]::Access
    try {
        foreach ($mode in @('ReadAttributes', 'Traverse')) {
            $restricted = Join-Path $fixtureRoot $(if ($mode -eq 'ReadAttributes') { 'restricted' } else { 'restricted-traverse' })
            $null = [IO.Directory]::CreateDirectory((Join-Path $restricted 'child'))
            $deniedAcl = Get-Acl -LiteralPath $restricted
            $savedAcl[$restricted] = $deniedAcl.GetSecurityDescriptorSddlForm($access)
            $deny = [Security.AccessControl.FileSystemAccessRule]::new(
                $identity, [Security.AccessControl.FileSystemRights]$mode,
                [Security.AccessControl.InheritanceFlags]::None,
                [Security.AccessControl.PropagationFlags]::None,
                [Security.AccessControl.AccessControlType]::Deny)
            $deniedAcl.AddAccessRule($deny)
            & $Probe '--set-dacl' $restricted ($deniedAcl.GetSecurityDescriptorSddlForm($access))
            if ($LASTEXITCODE -ne 0) { throw "Could not set the $mode DACL on $Backend" }
            $rules = (Get-Acl -LiteralPath $restricted).GetAccessRules($true, $false, [Security.Principal.SecurityIdentifier])
            if (!($rules | Where-Object {
                $_.IdentityReference -eq $identity -and $_.AccessControlType -eq 'Deny' -and
                ($_.FileSystemRights -band [Security.AccessControl.FileSystemRights]$mode)
            })) { throw "The $mode deny ACE was not applied on $Backend" }
        }
        $output = & $exe $fixtureRoot
        if ($LASTEXITCODE -ne 0) { throw "Upper-parent probe failed on $Backend ($LASTEXITCODE)" }
    } finally {
        foreach ($restricted in $savedAcl.Keys) {
            & $Probe '--set-dacl' $restricted ($savedAcl[$restricted])
            if ($LASTEXITCODE -ne 0) { throw "Could not restore the fixture DACL on $Backend" }
        }
    }
    $lower = [IO.Directory]::CreateDirectory((Join-Path $WorkDir "$Backend-lower")).FullName
    $null = [IO.Directory]::CreateDirectory((Join-Path $lower 'a\lower-only\deep'))
    foreach ($case in @(
        @('\a\b\c\leaf', 'fast'), @('\a\b\leaf', 'fallback'),
        @('\a\lower-only\deep\leaf', 'fallback'), @('\a\file\child\leaf', 'fallback'),
        @('\junction\child\deep\leaf', 'fallback'), @('\link\child\deep\leaf', 'fallback'),
        @('\dangling\child\deep\leaf', 'fallback')
    )) {
        & $Probe '--upper-parent-batch' $lower $fixtureRoot $case[0] $case[1]
        if ($LASTEXITCODE -ne 0) { throw "Upper batch changed path semantics: $Backend $($case[0])" }
    }
    Write-Host "PASS upper parent batch and fallback preserve lookup results and whiteout check depth on $Backend"
    foreach ($row in ($output | ConvertFrom-Csv)) {
        $row | Add-Member -NotePropertyName backend -NotePropertyValue $Backend
        $samples.Add($row)
        if ($row.kind -eq 'guard') {
            Write-Host ('UPPER-PARENT-GUARD {0} {1} {2} accepted={3} status={4} attr={5}' -f
                $Backend, $row.scenario, $row.method, $row.accepted, $row.status, $row.attributes)
        } else {
            Write-Host ('UPPER-PARENT {0} {1} {2} round={3} mean_us={4}' -f
                $Backend, $row.scenario, $row.method, $row.round, $row.mean_us)
        }
    }
}

Measure-UpperParentApis 'NTFS' $WorkDir
Invoke-Memfs 'upper-parent-query-memory' -Body {
    param($Upper)
    Measure-UpperParentApis 'MemFS' $Upper
}
$dir = Split-Path -Parent $ResultPath
$stem = [IO.Path]::GetFileNameWithoutExtension($ResultPath)
$samples | Where-Object kind -eq 'guard' |
    Export-Csv -LiteralPath (Join-Path $dir "$stem-guards.csv") -NoTypeInformation
$samples | Where-Object kind -eq 'timing' |
    Export-Csv -LiteralPath $ResultPath -NoTypeInformation
