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
