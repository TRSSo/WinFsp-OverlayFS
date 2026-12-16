function Get-LinkDacl([string] $Probe, [string] $Path) {
    $sddl = & $Probe '--get-dacl' $Path
    if ($LASTEXITCODE -ne 0 -or !$sddl) { throw "Could not read link object's DACL: $Path" }
    $sddl
}

function Test-MountedLinkSecurity([string] $Mount, [string] $Upper, [string] $Probe,
                                  [string] $Label, [string] $Phase, [hashtable] $Snapshots) {
    foreach ($kind in @('file', 'dir')) {
        $targetName = "acl-link-target-$kind"
        $target = Join-Path $Upper $targetName
        $linkName = "acl-link-$kind"
        $link = Join-Path $Mount $linkName
        $upperLink = Join-Path $Upper $linkName
        $nativeName = "acl-link-control-$kind"
        $native = Join-Path $Upper $nativeName
        if ($Phase -eq 'write') {
            if ($kind -eq 'dir') {
                $null = [IO.Directory]::CreateDirectory($target)
                [IO.File]::WriteAllText((Join-Path $target 'value.txt'), 'link target')
                $acl = [Security.AccessControl.DirectorySecurity]::new()
            } else {
                [IO.File]::WriteAllText($target, 'link target')
                $acl = [Security.AccessControl.FileSecurity]::new()
            }
            foreach ($name in @($linkName, $nativeName)) {
                & $Probe '--link-control' 'create' (Join-Path $Mount $name) $targetName $kind
                if ($LASTEXITCODE -ne 0) { throw "$Label could not create $kind link fixture" }
            }
            $Snapshots[$kind] = @{
                Target = Get-LinkDacl $Probe $target
                Original = Get-LinkDacl $Probe $upperLink
            }
            $access = [Security.AccessControl.AccessControlSections]::Access
            $acl.SetSecurityDescriptorSddlForm($Snapshots[$kind].Original, $access)
            $acl.SetAccessRuleProtection($true, $true)
            $guests = [Security.Principal.SecurityIdentifier]::new('S-1-5-32-546')
            $acl.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new($guests, 'WriteData', 'Deny'))
            $sddl = $acl.GetSecurityDescriptorSddlForm($access)
            & $Probe '--set-dacl' $native $sddl
            if ($LASTEXITCODE -ne 0) { throw "$Label native upper $kind link rejected the DACL edit" }
            $Snapshots[$kind].Expected = Get-LinkDacl $Probe $native
            & $Probe '--set-dacl' $link $sddl
            if ($LASTEXITCODE -ne 0) { throw "$Label mounted $kind link rejected the DACL edit" }
        }
        $entry = $Snapshots[$kind]
        if ($entry.Expected -eq $entry.Original -or
            (Get-LinkDacl $Probe $upperLink) -ne $entry.Expected -or
            (Get-LinkDacl $Probe $link) -ne $entry.Expected -or
            (Get-LinkDacl $Probe $target) -ne $entry.Target) {
            throw "$Label $kind link ACL did not match the native control or its target changed"
        }
        $relative = if ($kind -eq 'dir') { "$linkName\value.txt" } else { $linkName }
        Assert-Content $Mount $relative 'link target'
    }
    Write-Host "PASS upper link ACL edits do not follow symlinks / $Label / $Phase"
}

function New-LowerLinkSecurityFixture([string] $Root, [string] $Probe) {
    [IO.File]::WriteAllText((Join-Path $Root 'acl-lower-target.txt'), 'lower file target')
    $directory = Join-Path $Root 'acl-lower-target-dir'
    $null = [IO.Directory]::CreateDirectory($directory)
    [IO.File]::WriteAllText((Join-Path $directory 'value.txt'), 'lower directory target')

    $null = [IO.File]::CreateSymbolicLink((Join-Path $Root 'acl-lower-link-file'), 'acl-lower-target.txt')
    $null = [IO.Directory]::CreateSymbolicLink((Join-Path $Root 'acl-lower-link-dir'), 'acl-lower-target-dir')
    $null = [IO.File]::CreateSymbolicLink((Join-Path $Root 'acl-lower-retry-file'), 'acl-lower-target.txt')
    $null = [IO.Directory]::CreateSymbolicLink((Join-Path $Root 'acl-lower-retry-dir'), 'acl-lower-target-dir')
    if ($Probe) {
        foreach ($kind in @('file', 'dir')) {
            $link = Join-Path $Root "acl-lower-link-$kind"
            $target = if ($kind -eq 'dir') { $directory } else { Join-Path $Root 'acl-lower-target.txt' }
            & $Probe '--ntfs-link-ea' $link
            if ($LASTEXITCODE -ne 0) { throw "Could not seed link EA on $link" }
            Invoke-LinkStreamProbe $Probe $target 'seed' 'target stream'
            Invoke-LinkStreamProbe $Probe $link 'seed' 'link stream'
        }
    }
}

function Test-LowerLinkSecurity([string] $Mount, [string] $Upper, [string] $Lower,
                                [string] $Probe, [string] $Label, [string] $Phase, [hashtable] $Snapshots) {
    foreach ($kind in @('file', 'dir')) {
        $name = "acl-lower-link-$kind"
        $targetName = if ($kind -eq 'dir') { 'acl-lower-target-dir' } else { 'acl-lower-target.txt' }
        $target = Join-Path $Lower $targetName
        $link = Join-Path $Mount $name
        $source = Join-Path $Lower $name
        $upperLink = Join-Path $Upper $name
        if ($Phase -eq 'write') {
            $acl = [Security.AccessControl.DirectorySecurity]::new()
            $access = [Security.AccessControl.AccessControlSections]::Access
            $mountedDacl = Get-LinkDacl $Probe $link
            $entry = @{
                Source = Get-LinkDacl $Probe $source
                Target = Get-LinkDacl $Probe $target
                Original = Get-LinkAccessRules $Probe $link
            }
            $acl.SetSecurityDescriptorSddlForm($mountedDacl, $access)
            $acl.SetAccessRuleProtection($true, $true)
            $guests = [Security.Principal.SecurityIdentifier]::new('S-1-5-32-546')
            $acl.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new($guests, 'WriteData', 'Deny'))
            $entry.Expected = (ConvertTo-CopySecuritySnapshot $acl).Rules
            $Snapshots[$kind] = $entry
            if (@(Get-ChildItem -LiteralPath $Upper -Name -Force -Filter $name).Count) {
                throw "$Label reading the link DACL triggered copy-up"
            }
            & $Probe '--set-dacl' $link ($acl.GetSecurityDescriptorSddlForm($access))
            if ($LASTEXITCODE -ne 0) { throw "$Label lower link object $name rejected a protected DACL edit" }
        }
        $entry = $Snapshots[$kind]
        if ($entry.Expected -eq $entry.Original -or
            (Get-LinkAccessRules $Probe $upperLink) -ne $entry.Expected -or
            (Get-LinkAccessRules $Probe $link) -ne $entry.Expected -or
            (Get-LinkDacl $Probe $source) -ne $entry.Source -or
            (Get-LinkDacl $Probe $target) -ne $entry.Target -or
            @(Get-ChildItem -LiteralPath $Upper -Name -Force -Filter $targetName).Count) {
            throw "$Label lower link DACL edit changed the wrong object"
        }
        if ($Label -eq 'ntfs-ntfs') {
            & $Probe '--match-link-eas' $source $upperLink
            if ($LASTEXITCODE -ne 0) { throw "$Label lower link DACL edit lost its EAs" }
            Invoke-LinkStreamProbe $Probe $upperLink 'check' 'link stream'
            Invoke-LinkStreamProbe $Probe $source 'check' 'link stream'
            Invoke-LinkStreamProbe $Probe $target 'check' 'target stream'
        }
    }
    Assert-Content $Mount 'acl-lower-link-file' 'lower file target'
    Assert-Content $Mount 'acl-lower-link-dir\value.txt' 'lower directory target'
    Write-Host "PASS lower relative link DACL edit copies only the link / $Label / $Phase"
}

function Get-LinkAccessRules([string] $Probe, [string] $Path) {
    $acl = [Security.AccessControl.DirectorySecurity]::new()
    $acl.SetSecurityDescriptorSddlForm((Get-LinkDacl $Probe $Path),
        [Security.AccessControl.AccessControlSections]::Access)
    (ConvertTo-CopySecuritySnapshot $acl).Rules
}


function Get-MovedLinkTarget([string] $Name) {
    if ($Name -eq 'lower-move-dir') { 'link-target' } else { 'link-target\value.txt' }
}

function Invoke-LinkStreamProbe([string] $Probe, [string] $Path, [string] $Mode, [string] $Expected) {
    & $Probe '--link-stream' $Path $Mode $Expected
    if ($LASTEXITCODE -ne 0) { throw "Native link stream $Mode failed on ${Path}: $LASTEXITCODE" }
}

function New-NtfsLinkMetadataFixture([string] $Lower, [string] $Probe) {
    foreach ($name in @('lower-move-file', 'lower-move-dir')) {
        $path = Join-Path $Lower $name
        & $Probe '--ntfs-link-ea' $path
        if ($LASTEXITCODE -ne 0) { throw "Unexpected native NTFS EA result for $name" }
        $acl = [Security.AccessControl.DirectorySecurity]::new()
        $access = [Security.AccessControl.AccessControlSections]::Access
        $acl.SetSecurityDescriptorSddlForm((Get-LinkDacl $Probe $path), $access)
        $acl.SetAccessRuleProtection($true, $true)
        $guests = [Security.Principal.SecurityIdentifier]::new('S-1-5-32-546')
        $acl.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new($guests, 'WriteData', 'Deny'))
        & $Probe '--set-dacl' $path ($acl.GetSecurityDescriptorSddlForm($access))
        if ($LASTEXITCODE -ne 0) { throw "Could not seed a distinct ACL on $name itself" }
        $target = Join-Path $Lower (Get-MovedLinkTarget $name)
        Invoke-LinkStreamProbe $Probe $target 'seed' 'target stream'
        Invoke-LinkStreamProbe $Probe $path 'seed' 'link stream'
        Invoke-LinkStreamProbe $Probe $target 'check' 'target stream'
        Invoke-LinkStreamProbe $Probe $path 'check' 'link stream'
    }
}

function Test-MovedLinkMetadata([string] $Mount, [string] $Upper, [string] $Lower, [string] $Probe,
                            [string] $Label, [string] $Phase) {
    foreach ($name in @('lower-move-file', 'lower-move-dir')) {
        $source = Join-Path $Lower $name
        $dest = "$name-dest"
        $expected = Get-LinkAccessRules $Probe $source
        if ((Get-LinkAccessRules $Probe (Join-Path $Upper $dest)) -ne $expected -or
            (Get-LinkAccessRules $Probe (Join-Path $Mount $dest)) -ne $expected) {
            throw "$Label moved link $name did not keep its own DACL"
        }
        & $Probe '--match-link-eas' $source (Join-Path $Upper $dest)
        if ($LASTEXITCODE -ne 0) { throw "$Label moved link $name did not keep its own EAs" }
        Invoke-LinkStreamProbe $Probe (Join-Path $Upper $dest) 'check' 'link stream'
        Invoke-LinkStreamProbe $Probe $source 'check' 'link stream'
        Invoke-LinkStreamProbe $Probe (Join-Path $Lower (Get-MovedLinkTarget $name)) 'check' 'target stream'
    }
    Write-Host "PASS moved lower links retain their own DACL, EAs and ADS / $Label / $Phase"
}

function Test-LowerLinkDaclRetry([string] $Mount, [string] $Upper, [string] $Lower,
                                 [string] $Probe, [string] $Label) {
    foreach ($kind in @('file', 'dir')) {
        $name = "acl-lower-retry-$kind"
        $link = Join-Path $Mount $name
        $source = Join-Path $Lower $name
        $sourceDacl = Get-LinkDacl $Probe $source
        $acl = [Security.AccessControl.DirectorySecurity]::new()
        $access = [Security.AccessControl.AccessControlSections]::Access
        $acl.SetSecurityDescriptorSddlForm((Get-LinkDacl $Probe $link), $access)
        $acl.SetAccessRuleProtection($true, $true)
        $guests = [Security.Principal.SecurityIdentifier]::new('S-1-5-32-546')
        $acl.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new($guests, 'WriteData', 'Deny'))
        $expected = (ConvertTo-CopySecuritySnapshot $acl).Rules
        & $Probe $Lower $Upper 'lower-link-dacl-retry' $kind ($acl.GetSecurityDescriptorSddlForm($access))
        if ($LASTEXITCODE -ne 0 -or
            (Get-LinkDacl $Probe $source) -ne $sourceDacl -or
            (Get-LinkAccessRules $Probe $link) -ne $expected) {
            throw "$Label lower $kind link DACL rollback/retry failed: $LASTEXITCODE"
        }
    }
    Assert-Content $Mount 'acl-lower-retry-file' 'lower file target'
    Assert-Content $Mount 'acl-lower-retry-dir\value.txt' 'lower directory target'
    Write-Host "PASS lower link DACL rollback handles write failure and publication collision / $Label"
}
