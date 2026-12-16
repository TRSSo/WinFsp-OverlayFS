function Assert-Content([string] $RootDir, [string] $Name, [string] $Expected) {
    $file = Join-Path $RootDir $Name
    if ([IO.File]::ReadAllText($file) -cne $Expected) { throw "Unexpected contents: $file" }
}

function Assert-Pristine([string] $Path) {
    Assert-Content $Path 'config.txt' 'seed'
    Assert-Content $Path 'remove-me.txt' 'lower'
    if ([IO.File]::Exists((Join-Path $Path 'upper-only.txt'))) {
        throw "Upper file leaked into $Path"
    }
}

function Test-NtfsFixtures([string] $Mount, [string] $Upper, [string] $Lower) {
    # The merged parent may exist in only one layer.
    $upperParent = Join-Path $Upper 'lookup-upper-only'
    $lowerParent = Join-Path $Lower 'lookup-lower-only'
    $null = [IO.Directory]::CreateDirectory($upperParent)
    $null = [IO.Directory]::CreateDirectory($lowerParent)
    [IO.File]::WriteAllText((Join-Path $lowerParent 'existing.txt'), 'from lower')
    Assert-Content $Mount 'lookup-lower-only\existing.txt' 'from lower'
    foreach ($case in @(
        @{ Path = 'lookup-upper-only\missing.txt'; Expected = [IO.FileNotFoundException] }
        @{ Path = 'lookup-absent-parent\missing.txt'; Expected = [IO.DirectoryNotFoundException] }
    )) {
        try {
            $handle = [IO.File]::OpenRead((Join-Path $Mount $case.Path))
            $handle.Dispose()
        } catch {
            if ($case.Expected.IsInstanceOfType($_.Exception.GetBaseException())) { continue }
            throw
        }
        throw "Opening missing path unexpectedly succeeded: $($case.Path)"
    }
    Write-Host 'Lower-only lookup and merged missing-path status passed'

    # Test copy-up and SetSecurity separately; neither may change lower.
    $aclFile = 'acl-copy.txt'
    $lowerAclFile = Join-Path $lower $aclFile
    $upperAclFile = Join-Path $upper $aclFile
    $mountedAclFile = Join-Path $mount $aclFile
    Set-Content -LiteralPath $lowerAclFile -Value 'lower'
    $guests = [Security.Principal.SecurityIdentifier]::new('S-1-5-32-546')
    $rights = [Security.AccessControl.FileSystemRights]::Delete
    $deny = [Security.AccessControl.FileSystemAccessRule]::new($guests, $rights, 'Deny')
    $sd = Get-Acl -LiteralPath $lowerAclFile
    $sd.SetAccessRule($deny)
    Set-Acl -LiteralPath $lowerAclFile -AclObject $sd
    $originalSddl = (Get-Acl -LiteralPath $lowerAclFile).Sddl
    [IO.File]::AppendAllText($mountedAclFile, 'upper')
    $upperSd = Get-Acl -LiteralPath $upperAclFile
    $rules = $upperSd.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier])
    if (-not ($rules | Where-Object {
      $_.IdentityReference.Value -eq $guests.Value -and
      $_.AccessControlType -eq 'Deny' -and ($_.FileSystemRights -band $rights)
    })) { throw 'Copy-up dropped the lower DACL deny rule' }

    $mounted = [IO.FileInfo]::new($mountedAclFile)
    $sd = [IO.FileSystemAclExtensions]::GetAccessControl($mounted, 'Access')
    $sd.RemoveAccessRuleSpecific($deny)
    [IO.FileSystemAclExtensions]::SetAccessControl($mounted, $sd)
    if ((Get-Acl -LiteralPath $lowerAclFile).Sddl -ne $originalSddl -or
        (Get-Acl -LiteralPath $upperAclFile).Sddl -eq $upperSd.Sddl) {
      throw 'SetSecurity did not update only the upper file'
    }
    Write-Host 'ACL copy-up and upper-only SetSecurity passed'

    # A restrictive DACL with READ_CONTROL still visible to the backing
    # process must allow DELETE without granting file-data reads.
    $restrictedName = 'acl-delete-only.txt'
    $restrictedUpper = Join-Path $upper $restrictedName
    $restrictedMount = Join-Path $mount $restrictedName
    Set-Content -LiteralPath $restrictedUpper -Value 'restricted'
    $sid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
    $restrictedSd = [Security.AccessControl.FileSecurity]::new()
    $restrictedSd.SetSecurityDescriptorSddlForm("D:P(A;;0x00130000;;;$sid)", 'Access')
    [IO.FileSystemAclExtensions]::SetAccessControl([IO.FileInfo]::new($restrictedUpper), $restrictedSd)
    $denied = $false
    try {
      $handle = [IO.File]::OpenRead($restrictedMount)
      $handle.Dispose()
    }
    catch {
      if ($_.Exception.GetBaseException() -isnot [UnauthorizedAccessException]) { throw }
      $denied = $true
    }
    if (-not $denied) { throw 'DACL unexpectedly allowed file-data reads' }
    [IO.File]::Delete($restrictedMount)
    if (Get-ChildItem -LiteralPath $upper -Name | Where-Object { $_ -eq $restrictedName }) {
      throw 'DACL allowed DELETE, but the upper file was not deleted'
    }
    Write-Host 'Restricted DACL denies data reads and permits deletion with READ_CONTROL'

    # A locked lower child must abort materializing the tree before moving its name.
    $blockedLower = Join-Path $Lower 'blocked-move'
    $blockedView = Join-Path $Mount 'blocked-move'
    $null = [IO.Directory]::CreateDirectory($blockedLower)
    $blockedChild = Join-Path $blockedLower 'locked.txt'
    [IO.File]::WriteAllText($blockedChild, 'locked lower child')
    $lock = [IO.File]::Open($blockedChild, 'Open', 'ReadWrite', 'None')
    try {
        $denied = $false
        try { [IO.Directory]::Move($blockedView, (Join-Path $Mount 'blocked-move-result')) }
        catch {
            $e = $_.Exception.GetBaseException()
            if ($e -isnot [IO.IOException] -or ($e.HResult -band 0xFFFF) -ne 32) { throw }
            $denied = $true
        }
        if (!$denied -or [IO.Directory]::Exists((Join-Path $Mount 'blocked-move-result'))) {
            throw 'Directory move published a destination after copy-up failed'
        }
    } finally {
        $lock.Dispose()
    }
    Assert-Content $blockedView 'locked.txt' 'locked lower child'
    Assert-Content $blockedLower 'locked.txt' 'locked lower child'
    Write-Host 'PASS blocked directory move keeps source visible'

    # Both short and maximum-length lower names must use one physical directory.
    $leaves = @('short.txt', ('x' * 255))
    $internal = ([string][char]0xF03A) + 'whiteout' + ([string][char]0xF02E)
    # Failed deletion must not leave a lower whiteout or change the backing file.
    $readonlyName = 'readonly-lower.txt'
    $readonlyLower = Join-Path $Lower $readonlyName
    $readonlyMount = Join-Path $Mount $readonlyName
    $readonlyMarker = Join-Path (Join-Path $Upper $internal) $readonlyName
    [IO.File]::WriteAllText($readonlyLower, 'unchanged')
    [IO.File]::SetAttributes($readonlyLower, [IO.FileAttributes]::ReadOnly)
    try {
        $denied = $false
        try { [IO.File]::Delete($readonlyMount) }
        catch {
            if ($_.Exception.GetBaseException() -isnot [UnauthorizedAccessException]) { throw }
            $denied = $true
        }
        if (!$denied -or [IO.File]::Exists($readonlyMarker) -or
            [IO.File]::Exists((Join-Path $Upper $readonlyName)) -or
            !([IO.File]::GetAttributes($readonlyLower) -band [IO.FileAttributes]::ReadOnly)) {
            throw 'Deleting a read-only lower file changed the overlay'
        }
        Assert-Content $Mount $readonlyName 'unchanged'
        Assert-Content $Lower $readonlyName 'unchanged'
    } finally {
        [IO.File]::SetAttributes($readonlyLower, [IO.FileAttributes]::Normal)
    }
    [IO.File]::Delete($readonlyMount)
    if (![IO.File]::Exists($readonlyMarker) -or [IO.File]::Exists($readonlyMount)) {
        throw 'Deleting the now-writable lower file did not create a whiteout'
    }
    Assert-Content $Lower $readonlyName 'unchanged'
    Write-Host 'PASS lower read-only deletion leaves no whiteout; normal deletion does'

    $lowerMarker = Join-Path $lower 'marker-test'
    $mergedMarker = Join-Path $mount 'marker-test'
    $upperMarker = Join-Path $upper 'marker-test'
    $physicalMarkers = Join-Path $upperMarker $internal
    New-Item -ItemType Directory -Path $lowerMarker | Out-Null
    foreach ($leaf in $leaves) {
      $lowerFile = [IO.Path]::Combine($lowerMarker, $leaf)
      $mergedFile = [IO.Path]::Combine($mergedMarker, $leaf)
      [IO.File]::WriteAllText($lowerFile, 'lower, unchanged')
      if ([IO.File]::ReadAllText($mergedFile) -ne 'lower, unchanged') { throw 'Lower file could not be read' }
      [IO.File]::Delete($mergedFile)
      $marker = [IO.FileInfo]::new([IO.Path]::Combine($physicalMarkers, $leaf))
      if (!$marker.Exists -or $marker.Length -ne 0 -or
          !($marker.Attributes -band [IO.FileAttributes]::Hidden) -or
          [IO.File]::Exists($mergedFile) -or [IO.File]::ReadAllText($lowerFile) -ne 'lower, unchanged') {
        throw "Wrong marker layout or overlay visibility (name length $($leaf.Length))"
      }
    }
    if ([IO.Directory]::GetFileSystemEntries($upperMarker).Length -ne 1 -or
        [IO.Directory]::GetFileSystemEntries($physicalMarkers).Length -ne 2 -or
        [IO.Directory]::GetFileSystemEntries($mergedMarker).Length -ne 0 -or
        [IO.Directory]::Exists([IO.Path]::Combine($mergedMarker, $internal))) {
      throw 'Whiteouts must share one private directory'
    }
    $recreated = [IO.Path]::Combine($mergedMarker, $leaves[0])
    [IO.File]::WriteAllText($recreated, 'recreated in upper')
    if ([IO.File]::Exists([IO.Path]::Combine($physicalMarkers, $leaves[0])) -or
        [IO.File]::ReadAllText($recreated) -ne 'recreated in upper') {
      throw 'Recreating a hidden lower name must remove its marker'
    }
    [IO.File]::Delete($recreated)
    [IO.Directory]::Delete($mergedMarker)
    if ([IO.Directory]::Exists($mergedMarker) -or [IO.Directory]::Exists($physicalMarkers) -or
        ![IO.Directory]::Exists($lowerMarker)) {
      throw 'Directory with only whiteout markers did not delete cleanly'
    }

    $lowerMixed = Join-Path $lower 'mixed-lower'
    $mergedMixed = Join-Path $mount 'mixed-lower'
    $renamedMixed = Join-Path $mount 'MIXED-LOWER'
    New-Item -ItemType Directory -Path $lowerMixed | Out-Null
    Set-Content -LiteralPath (Join-Path $lowerMixed 'seed.txt') -Value 'lower child'
    Add-Type -Name Native -Namespace OverlayRegression -MemberDefinition '[System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode, SetLastError = true)] public static extern bool MoveFileEx(string source, string destination, uint flags);'
    if (-not [OverlayRegression.Native]::MoveFileEx($mergedMixed, $mergedMixed, 0)) {
      throw "No-op rename of lower directory failed: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
    }
    if (-not [OverlayRegression.Native]::MoveFileEx($mergedMixed, $renamedMixed, 0)) {
      throw "Case-only rename of lower directory failed: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
    }
    if ((Get-Content -LiteralPath (Join-Path $renamedMixed 'seed.txt')) -ne 'lower child') {
      throw 'Case-only rename lost the lower-only child'
    }
    $lowerNames = [IO.Directory]::GetDirectories($lower) | Split-Path -Leaf
    $upperNames = [IO.Directory]::GetDirectories($upper) | Split-Path -Leaf
    if ($lowerNames -cnotcontains 'mixed-lower') { throw "Original lower spelling changed: $lowerNames" }
    if ($upperNames -cnotcontains 'MIXED-LOWER') { throw "Upper spelling was not updated: $upperNames" }
    $deadline = (Get-Date).AddSeconds(3)
    do {
      $mergedNames = [IO.Directory]::GetDirectories($mount) | Split-Path -Leaf
      if ($mergedNames -ccontains 'MIXED-LOWER') { break }
      Start-Sleep -Milliseconds 150
    } while ((Get-Date) -lt $deadline)
    if ($mergedNames -cnotcontains 'MIXED-LOWER') { throw "Merged spelling was not updated: $mergedNames" }
    Write-Host 'Unified whiteout layout and case-only merged-directory rename passed'
}

# Edit the default data stream without issuing CREATE_ALWAYS (native overwrite).
function Write-InPlaceText([string] $Path, [string] $Text) {
    $file = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Write)
    try {
        $bytes = [Text.Encoding]::UTF8.GetBytes($Text)
        $file.SetLength(0)
        $file.Write($bytes, 0, $bytes.Length)
    } finally { $file.Dispose() }
}

function Test-OverlayState([string] $Mount, [string] $Upper, [string] $Lower, [string] $Phase) {
    $visible = Join-Path $Mount 'config.txt'
    $deleted = Join-Path $Mount 'remove-me.txt'
    $added = Join-Path $Mount 'upper-only.txt'
    if ($phase -ne 'remount') { Assert-Pristine $mount }
    if ($phase -eq 'write') {
        Write-InPlaceText $visible 'changed'
        [IO.File]::Delete($deleted)
        [IO.File]::WriteAllText($added, 'new')
    }
    if ($phase -eq 'denied') {
        $denied = $false
        try { [IO.File]::WriteAllText($visible, 'unexpected') }
        catch {
            if ($_.Exception.GetBaseException() -isnot [UnauthorizedAccessException]) { throw }
            $denied = $true
        }
        if (!$denied -or [IO.File]::Exists((Join-Path $Upper 'config.txt'))) {
            throw 'Lower ACL did not prevent copy-up'
        }
        Assert-Pristine $mount
    }
    if ($phase -in @('write', 'remount')) {
        Assert-Content $mount 'config.txt' 'changed'
        Assert-Content $mount 'upper-only.txt' 'new'
        Assert-Content $Upper 'config.txt' 'changed'
        Assert-Content $Upper 'upper-only.txt' 'new'
        if ([IO.File]::Exists($deleted) -or
            @([IO.Directory]::GetFiles($mount, 'remove-me.txt')).Count) {
            throw 'Whiteout did not hide the lower file'
        }
    }
    Assert-Pristine $Lower
}

function Test-RecreatedDirectory([string] $Mount, [string] $Lower, [string] $Phase) {
    $name = 'reset-dir'
    $root = Join-Path $Mount $name
    $nested = Join-Path $root 'child'
    if ($Phase -eq 'write') {
        Assert-Content $root 'old.txt' 'old root data'
        Assert-Content $nested 'old.txt' 'old nested data'
        [IO.File]::Delete((Join-Path $nested 'old.txt'))
        [IO.Directory]::Delete($nested)
        [IO.File]::Delete((Join-Path $root 'old.txt'))
        [IO.Directory]::Delete($root)
        if ([IO.Directory]::Exists($root)) { throw 'Deleted lower directory is still visible' }
        $null = [IO.Directory]::CreateDirectory($root)
        if ([IO.Directory]::GetFileSystemEntries($root).Length) { throw 'Recreated directory is not empty' }
        $null = [IO.Directory]::CreateDirectory($nested)
        [IO.File]::WriteAllText((Join-Path $nested 'new.txt'), 'new data')

        # Moving away leaves the source whiteout; moving back must keep it.
        $moved = Join-Path $Mount 'reset-moved'
        [IO.Directory]::Move($root, $moved)
        if ([IO.Directory]::Exists($root)) { throw 'Moving upper directory revealed the lower directory' }
        [IO.Directory]::Move($moved, $root)
    }
    if ([IO.Directory]::GetFileSystemEntries($root).Length -ne 1 -or
        [IO.Directory]::GetFileSystemEntries($nested).Length -ne 1 -or
        @(Get-ChildItem -LiteralPath $root -Filter 'old.txt').Count -ne 0 -or
        @(Get-ChildItem -LiteralPath $nested -Filter 'old.txt').Count -ne 0) {
        throw 'A recreated directory exposed old directory entries'
    }
    foreach ($dir in @($root, $nested)) {
        $missing = $false
        try { $null = [IO.File]::ReadAllText((Join-Path $dir 'old.txt')) }
        catch {
            if ($_.Exception.GetBaseException() -isnot [IO.FileNotFoundException]) { throw }
            $missing = $true
        }
        if (!$missing) { throw "Direct open exposed lower data in $dir" }
    }
    Assert-Content $nested 'new.txt' 'new data'
    Assert-Content $Lower "$name\old.txt" 'old root data'
    Assert-Content $Lower "$name\child\old.txt" 'old nested data'
    Write-Host "PASS recreated directory / $Phase / lower tree stays hidden"
}

function Test-AtomicCopyUp([string] $Mount, [string] $Upper, [string] $Lower,
                           [string] $Probe, [string] $Label) {
    $stageName = Get-CopyStageName
    $stage = Join-Path $Upper $stageName
    foreach ($scenario in @('success', 'error', 'collision', 'abort')) {
        $name = "atomic-$scenario.bin"
        $visible = Join-Path $Mount $name
        $destination = Join-Path $Upper $name
        $source = Join-Path $Lower $name
        $before = (Get-FileHash -LiteralPath $source).Hash
        $id = [guid]::NewGuid().ToString('N')
        $readyName = "overlay-ready-$id"
        $resumeName = "overlay-resume-$id"
        $ready = [Threading.EventWaitHandle]::new($false, 'ManualReset', $readyName)
        $resume = [Threading.EventWaitHandle]::new($false, 'ManualReset', $resumeName)
        $writer = $null
        try {
            $writer = Start-Filesystem $Probe @($Lower, $Upper, $name, $readyName, $resumeName, $scenario)
            if (!$ready.WaitOne(10000)) { throw "$Label/$scenario did not reach the copy barrier" }

            $staged = @([IO.Directory]::GetFiles($stage))
            if ($staged.Count -ne 1 -or [IO.File]::Exists($destination) -or
                [IO.Directory]::Exists((Join-Path $Mount $stageName)) -or
                ((Get-FileHash -LiteralPath $visible).Hash -ne $before)) {
                throw "$Label/$scenario exposed an incomplete copy or internal staging directory"
            }

            if ($scenario -eq 'success') {
                $partialLength = [IO.FileInfo]::new($staged[0]).Length
                if ($partialLength -le 0 -or $partialLength -ge [IO.FileInfo]::new($source).Length) {
                    throw "$Label did not pause with a partially written file"
                }

                $abandoned = Join-Path $stage '00000000-0000000000000000-00000000.tmp'
                [IO.File]::WriteAllText($abandoned, 'interrupted copy')
                & $Probe '--clean-copy-stages' $Upper
                $remaining = @([IO.Directory]::GetFiles($stage))
                if ($LASTEXITCODE -ne 0 -or $remaining.Count -ne 1 -or
                    $remaining[0] -ne $staged[0] -or $writer.HasExited -or
                    [IO.FileInfo]::new($remaining[0]).Length -ne $partialLength -or
                    [IO.File]::Exists($destination)) {
                    throw "$Label startup cleanup did not preserve the still-copying file"
                }
            }
            if ($scenario -eq 'collision') {
                [IO.File]::WriteAllText($destination, 'upper winner')
            }
            if ($scenario -eq 'abort') {
                $writer.Kill()
            } else {
                $null = $resume.Set()
            }
            if (!$writer.WaitForExit(10000) -or ($scenario -ne 'abort' -and $writer.ExitCode -ne 0)) {
                throw "$Label/$scenario copy worker failed"
            }
            if ((Get-FileHash -LiteralPath $source).Hash -ne $before) { throw 'Lower changed' }
            switch ($scenario) {
                'success' {
                    if ((Get-FileHash -LiteralPath $destination).Hash -ne $before -or
                        (Get-FileHash -LiteralPath $visible).Hash -ne $before) {
                        throw "$Label published file differs after startup cleanup"
                    }
                    Write-Host "PASS startup recovery preserves partial live file through publication / $Label"
                }
                'collision' { Assert-Content $Upper $name 'upper winner' }
                default {
                    if ([IO.File]::Exists($destination) -or (Get-FileHash -LiteralPath $visible).Hash -ne $before) {
                        throw "$Label/$scenario changed the merged view"
                    }
                }
            }
            if ($scenario -ne 'abort' -and @([IO.Directory]::GetFiles($stage)).Count) {
                throw "$Label/$scenario left a staging file behind"
            }
            Write-Host "PASS $Label / atomic copy-up / $scenario"
        } finally {
            $null = $resume.Set()
            Stop-Filesystem $writer
            $ready.Dispose()
            $resume.Dispose()
        }
    }
}

# Compare the rules rather than the raw descriptor flags: copy-up protects the
# destination DACL from inheritance at its new backing path.
function Get-CopySecuritySnapshot([string] $Path) {
    ConvertTo-CopySecuritySnapshot (Get-Acl -LiteralPath $Path)
}

function ConvertTo-CopySecuritySnapshot($Acl) {
    $sidType = [Security.Principal.SecurityIdentifier]
    $rules = @($acl.GetAccessRules($true, $true, $sidType) | ForEach-Object {
        '{0}:{1}:{2}:{3}:{4}' -f $_.IdentityReference.Value, $_.AccessControlType,
            [int]$_.FileSystemRights, $_.InheritanceFlags, $_.PropagationFlags
    })
    [pscustomobject]@{
        Owner = $acl.GetOwner($sidType).Value
        Group = $acl.GetGroup($sidType).Value
        Rules = $rules -join ';'
        Protected = $acl.AreAccessRulesProtected
    }
}

function Assert-CopySecurity($Expected, [string] $Path, [switch] $RequireProtected) {
    $actual = Get-CopySecuritySnapshot $Path
    if ($actual.Owner -ne $Expected.Owner -or $actual.Group -ne $Expected.Group -or
        $actual.Rules -ne $Expected.Rules -or ($RequireProtected -and !$actual.Protected)) {
        throw "Unexpected security at ${Path}: expected ${Expected}; got ${actual}"
    }
}

function Test-MountedChangeTime([string] $Mount, [string] $Upper, [string] $Probe,
                                [string] $Label, [string] $Phase) {
    $name = 'change-time-upper-only.txt'
    $visible = Join-Path $Mount $name
    $backing = Join-Path $Upper $name
    if ($Phase -eq 'write') {
        $native = Join-Path $Upper 'change-time-native-control.txt'
        [IO.File]::WriteAllText($backing, 'unchanged data')
        [IO.File]::WriteAllText($native, 'unchanged data')
        & $Probe '--test-change-time' $visible $backing $native
    } else {
        & $Probe '--check-change-time' $visible $backing
    }
    if ($LASTEXITCODE -ne 0) { throw "$Label mounted metadata ChangeTime differs from native ($LASTEXITCODE)" }
    & $Probe '--enum-change-time' $Mount $Upper
    if ($LASTEXITCODE -ne 0) { throw "$Label bulk directory ChangeTime differs from native ($LASTEXITCODE)" }
    & $Probe '--exact-change-time' $Mount $Upper
    if ($LASTEXITCODE -ne 0) { throw "$Label exact-name ChangeTime differs from native ($LASTEXITCODE)" }
    Assert-Content $Mount $name 'unchanged data'
    Write-Host "PASS handle, bulk and exact-name ChangeTime match native backing / $Label / $Phase"
}

function Test-MountedAclEdit([string] $Mount, [string] $Upper, [string] $Lower,
                             [string] $Label, [string] $Phase, [hashtable] $Snapshots, [string] $Probe) {
    foreach ($name in @('acl-edit.txt', 'acl-edit-dir')) {
        $mounted = Join-Path $Mount $name
        $backing = Join-Path $Upper $name
        $source = Join-Path $Lower $name
        if ($Phase -eq 'write') {
            $acl = Get-Acl -LiteralPath $mounted
            if ([IO.File]::Exists($backing) -or [IO.Directory]::Exists($backing)) {
                throw "$Label reading $name security caused copy-up"
            }
            $access = [Security.AccessControl.AccessControlSections]::Access
            $entry = @{
                Original = Get-CopySecuritySnapshot $source
                OriginalDacl = $acl.GetSecurityDescriptorSddlForm($access)
            }
            $before = ConvertTo-CopySecuritySnapshot $acl
            $guest = [Security.Principal.SecurityIdentifier]::new('S-1-5-32-546')
            $rule = [Security.AccessControl.FileSystemAccessRule]::new($guest, 'WriteData', 'Deny')
            # Keep all existing rules but don't import the physical upper parent's ACL.
            $acl.SetAccessRuleProtection($true, $true)
            $acl.AddAccessRule($rule)
            $entry.Updated = ConvertTo-CopySecuritySnapshot $acl
            $Snapshots[$name] = $entry
            # Set-Acl can also request SACL access; this probe changes only the DACL.
            $sddl = $acl.GetSecurityDescriptorSddlForm($access)
            & $Probe '--set-dacl-readonly' $mounted $sddl
            if ($LASTEXITCODE -ne 0 -or [IO.File]::Exists($backing) -or [IO.Directory]::Exists($backing)) {
                throw "$Label a denied ACL update changed the backing state of $name"
            }
            Assert-CopySecurity $before $mounted
            & $Probe '--set-dacl' $mounted $sddl
            if ($LASTEXITCODE -ne 0) { throw "$Label could not update mounted DACL on $name" }
        } else {
            & $Probe '--set-dacl-readonly' $mounted $Snapshots[$name].OriginalDacl
            if ($LASTEXITCODE -ne 0) { throw "$Label read-only handle did not refuse ACL change on $name" }
        }
        $entry = $Snapshots[$name]
        Assert-CopySecurity $entry.Updated $backing -RequireProtected
        Assert-CopySecurity $entry.Updated $mounted -RequireProtected
        Assert-CopySecurity $entry.Original $source
    }
    foreach ($view in @($Lower, $Mount)) {
        Assert-Content $view 'acl-edit.txt' 'file data unchanged'
        Assert-Content $view 'acl-edit-dir\child.txt' 'lower child unchanged'
    }
    if ([IO.File]::Exists((Join-Path $Upper 'acl-edit-dir\child.txt'))) {
        throw 'Changing directory ACL copied an unchanged child'
    }
    Write-Host "PASS ACL edits respect handle rights and persist only in upper / $Label / $Phase"
}

function Test-CopyChildSecurity([string] $Mount, [string] $Upper, [string] $Lower,
                                [string] $Label, [string] $Phase) {
    $name = 'dir-copy-published'
    $mountedParent = Join-Path $Mount $name
    $upperParent = Join-Path $Upper $name
    foreach ($kind in @('file', 'directory')) {
        $leaf = if ($kind -eq 'file') { 'new.txt' } else { 'acl-new-directory' }
        $direct = Join-Path $upperParent "acl-direct-$kind"
        $mounted = Join-Path $mountedParent $leaf
        $backing = Join-Path $upperParent $leaf
        if ($Phase -eq 'write') {
            if ($kind -eq 'file') {
                [IO.File]::WriteAllText($direct, 'native control')
            } else {
                $null = [IO.Directory]::CreateDirectory($direct)
                $null = [IO.Directory]::CreateDirectory($mounted)
            }
        }
        $expected = Get-CopySecuritySnapshot $direct
        Assert-CopySecurity $expected $mounted
        Assert-CopySecurity $expected $backing

        if ($Label -eq 'ntfs-ntfs') {
            $lowerControl = Join-Path (Join-Path $Lower $name) "acl-lower-control-$kind"
            # Native NTFS can materialize CREATOR OWNER differently under the
            # protected copied parent. Compare the whole descriptor to the
            # upper native child above, and the actual deny ACE to both.
            $sidType = [Security.Principal.SecurityIdentifier]
            $denyCount = {
                param([string] $Path)
                $acl = Get-Acl -LiteralPath $Path
                @($acl.GetAccessRules(($kind -eq 'directory'), $true, $sidType) | Where-Object {
                    $_.IdentityReference.Value -eq 'S-1-5-32-546' -and
                    $_.AccessControlType -eq 'Deny' -and
                    ($_.FileSystemRights -band [Security.AccessControl.FileSystemRights]::CreateFiles)
                }).Count
            }
            $nativeDenyCount = & $denyCount $lowerControl
            if ($nativeDenyCount -ne 1) {
                throw "NTFS fixture did not produce the intended $kind deny"
            }
            foreach ($entry in @($direct, $backing, $mounted)) {
                if ((& $denyCount $entry) -ne $nativeDenyCount) {
                    throw "Guests write-deny rule differs from native NTFS on $entry"
                }
            }
        }

        $lowerChild = Join-Path (Join-Path $Lower $name) $leaf
        if ([IO.File]::Exists($lowerChild) -or [IO.Directory]::Exists($lowerChild)) {
            throw 'Creating a child in the merged directory changed the lower layer'
        }
    }
    Write-Host "PASS copied directory children inherit native backing security / $Label / $Phase"
}

function Test-PausedDirectoryCopy([string] $Mount, [string] $Upper, [string] $Lower,
                                  [string] $Probe, [string] $Label, [switch] $Abort) {
    $name = if ($Abort) { 'dir-copy-abort' } else { 'dir-copy-published' }
    $source = Join-Path $Lower $name
    $stageName = Get-CopyStageName
    $stage = Join-Path $Upper $stageName
    $id = [guid]::NewGuid().ToString('N')
    $readyName = "overlay-dir-ready-$id"
    $resumeName = "overlay-dir-resume-$id"
    $ready = [Threading.EventWaitHandle]::new($false, 'ManualReset', $readyName)
    $resume = [Threading.EventWaitHandle]::new($false, 'ManualReset', $resumeName)
    $worker = $null
    try {
        $pause = if ($Abort) { 'directory-pause' } else { 'directory-create' }
        $worker = Start-Filesystem $Probe @($Lower, $Upper, $name, $readyName, $resumeName, $pause)
        if (!$ready.WaitOne(10000)) { throw "$Label did not reach $pause" }
        $staged = @([IO.Directory]::GetDirectories($stage, '*.dir'))
        if ($staged.Count -ne 1 -or
            [IO.Directory]::Exists((Join-Path $Upper $name)) -or
            [IO.Directory]::Exists((Join-Path $Mount $stageName))) {
            throw "$Label exposed a staged directory before publication"
        }
        Assert-Content $Mount "$name\child.txt" 'lower child'

        if ($Abort) {
            & $Probe '--match-eas' $source $staged[0]
            if ($LASTEXITCODE -ne 0) { throw "$Label did not reach publication with complete directory EAs" }
            $worker.Kill()
            if (!$worker.WaitForExit(10000) -or ![IO.Directory]::Exists($staged[0]) -or
                [IO.Directory]::Exists((Join-Path $Upper $name))) {
                throw "$Label did not leave the unpublished staging directory after interruption"
            }
        } else {
            # A closed sibling proves the same cleanup used at startup actually ran.
            $abandoned = Join-Path $stage '00000000-0000000000000000-00000000.dir'
            $null = [IO.Directory]::CreateDirectory($abandoned)
            & $Probe '--clean-copy-stages' $Upper
            if ($LASTEXITCODE -ne 0 -or [IO.Directory]::Exists($abandoned)) {
                throw "$Label startup cleanup did not remove the abandoned sibling"
            }
            if (![IO.Directory]::Exists($staged[0]) -or $worker.HasExited) {
                throw "$Label startup cleanup interrupted a live directory copy-up"
            }
            $null = $resume.Set()
            if (!$worker.WaitForExit(10000) -or $worker.ExitCode -ne 0 -or
                [IO.Directory]::Exists($staged[0]) -or
                ![IO.Directory]::Exists((Join-Path $Upper $name))) {
                throw "$Label could not publish the active directory after recovery"
            }
            & $Probe '--match-eas' $source (Join-Path $Upper $name)
            if ($LASTEXITCODE -ne 0) { throw "$Label recovery changed the live directory's EAs" }
        }
    } finally {
        $null = $resume.Set()
        Stop-Filesystem $worker
        $ready.Dispose()
        $resume.Dispose()
    }
    if ($Abort) {
        Write-Host "PASS interrupted directory copy before publication / $Label"
    } else {
        [IO.File]::WriteAllText((Join-Path $Mount "$name\new.txt"), 'upper child')
        Write-Host "PASS recovery leaves active directory copy-up intact / $Label"
    }
}

function Get-CopyStageName {
    ([string][char]0xF03A) + 'copy-up' + ([string][char]0xF02E)
}

function Test-CopyStageRecovered([string] $Upper, [string] $Label) {
    $stage = Join-Path $Upper (Get-CopyStageName)
    if ([IO.Directory]::Exists($stage) -and @([IO.Directory]::GetFileSystemEntries($stage)).Count) {
        throw "$Label left an abandoned copy behind after remount"
    }
    Write-Host "PASS $Label / clean interrupted staging on remount"
}


function Invoke-DirectoryStreamProbe([string] $Probe, [string] $Mode, [string] $Path,
                                     [string] $Name, [string] $Value = '-') {
    & $Probe '--directory-stream' $Mode $Path $Name $Value
    if ($LASTEXITCODE -ne 0) { throw "Directory stream $Mode $Name failed: $LASTEXITCODE" }
}

function Test-MountedDirectoryStreams([string] $Mount, [string] $Lower, [string] $Upper,
                                       [string] $Probe, [string] $Label, [string] $Phase) {
    $dir = Join-Path $Mount 'directory-ads'
    $moved = Join-Path $Mount 'directory-ads-moved'
    if ($Phase -eq 'write') {
        if ($Label -eq 'ntfs-ntfs') {
            Invoke-DirectoryStreamProbe $Probe check $dir Preserved 'lower directory stream'
            if ([IO.Directory]::Exists((Join-Path $Upper 'directory-ads'))) {
                throw 'Reading a directory stream caused copy-up'
            }
        }
        Invoke-DirectoryStreamProbe $Probe set $dir Added 'upper directory stream'
        Invoke-DirectoryStreamProbe $Probe set $dir Temporary 'temp'
        Invoke-DirectoryStreamProbe $Probe delete $dir Temporary
        if ($Label -eq 'ntfs-ntfs') {
            Invoke-DirectoryStreamProbe $Probe check $dir Preserved 'lower directory stream'
        }
        [IO.Directory]::Move($dir, $moved)
    }
    Invoke-DirectoryStreamProbe $Probe check $moved Added 'upper directory stream'
    Assert-Content $Mount 'directory-ads-moved\seed.txt' 'directory seed'
    Assert-Content $Lower 'directory-ads\seed.txt' 'directory seed'
    if ([IO.Directory]::Exists($dir)) { throw 'Renamed directory exposed its old lower path' }
    if ($Label -eq 'ntfs-ntfs') {
        Invoke-DirectoryStreamProbe $Probe check $moved Preserved 'lower directory stream'
    }
    Write-Host "PASS mounted directory ADS / $Label / $Phase"
}

function Test-MountedStreams([string] $Mount, [string] $Lower, [string] $Upper,
                              [string] $Label, [string] $Phase) {
    $name = 'ads-live.txt'
    $path = Join-Path $Mount $name
    $moved = Join-Path $Mount 'ads-live-moved.txt'
    if ($Phase -eq 'write') {
        if ($Label -eq 'ntfs-ntfs') {
            $source = Join-Path $Mount 'ads-delete-lower.txt'
            if ((Get-Content -LiteralPath $source -Stream Old -Raw) -ne 'lower stream') {
                throw 'Could not read the lower ADS through the overlay'
            }
            $upperSource = Join-Path $Upper 'ads-delete-lower.txt'
            if ([IO.File]::Exists($upperSource)) { throw 'Reading a stream caused copy-up' }
            Remove-Item -LiteralPath $source -Stream Old
            if ((Get-Item -LiteralPath $source -Stream *).Stream -contains 'Old') {
                throw 'Deleted lower stream reappeared'
            }
            Assert-Content $Mount 'ads-delete-lower.txt' 'lower base'
            if ((Get-Content -LiteralPath (Join-Path $Lower 'ads-delete-lower.txt') -Stream Old -Raw) -ne 'lower stream') {
                throw 'Deleting a merged stream changed the lower stream'
            }
        }
        Set-Content -LiteralPath $path -Stream 'KeepData' -Value 'new data' -NoNewline
        Set-Content -LiteralPath $path -Stream 'DeleteMe' -Value 'extra' -NoNewline
        if ((Get-Content -LiteralPath $path -Stream KeepData -Raw) -ne 'new data') {
            throw 'Could not read the ADS just created'
        }
        Set-Content -LiteralPath $path -Stream 'KeepData' -Value 'overwritten' -NoNewline
        Remove-Item -LiteralPath $path -Stream DeleteMe
        Assert-Content $Mount $name 'ADS host main data'
        [IO.File]::Move($path, $moved)
    }
    $streams = @(Get-Item -LiteralPath $moved -Stream *)
    if ($streams.Stream -notcontains 'KeepData' -or $streams.Stream -contains 'DeleteMe' -or
        (Get-Content -LiteralPath $moved -Stream KeepData -Raw) -ne 'overwritten') {
        throw 'ADS listing, removal or rename did not preserve the expected state'
    }
    Assert-Content $Mount 'ads-live-moved.txt' 'ADS host main data'
    Assert-Content $Lower $name 'ADS host main data'
    if ([IO.File]::Exists($path)) { throw 'ADS host rename exposed the old lower path' }
    Write-Host "PASS mounted file ADS / $Label / $Phase"
}

function Test-MountedDirectoryCache($Mount, $Upper, $Probe, $Label, $Phase, $TimeoutMs) {
    $leaf = "dir-cache-$Phase"
    & $Probe '--directory-cache' (Join-Path $Mount $leaf) (Join-Path $Upper $leaf) $TimeoutMs
    if ($LASTEXITCODE -ne 0) { throw "Mounted directory cache regression: $LASTEXITCODE" }
    Write-Host "PASS mounted directory cache / $Label / $Phase"
}

function Test-WarmDirectoryEa($Mount, $Upper, $Probe, $Label, $Phase, $TimeoutMs) {
    $native = Join-Path $Upper "warm-ea-native-$Phase"
    $leaf = "warm-ea-mounted-$Phase"
    Write-Host "Native warm directory EA / $Label / $Phase"
    $parent = if ($Label -like '*memfs*') { 'release' } else { 'hold' }
    & $Probe '--warm-directory-ea' $native $native $TimeoutMs $parent
    if ($LASTEXITCODE -ne 0) { throw "Native directory EA baseline failed: $LASTEXITCODE" }
    Write-Host "Mounted warm directory EA / $Label / $Phase"
    & $Probe '--warm-directory-ea' (Join-Path $Mount $leaf) (Join-Path $Upper $leaf) $TimeoutMs $parent
    if ($LASTEXITCODE -ne 0) { throw "Mounted directory EA failed to refresh: $LASTEXITCODE" }
}

function Test-MountedStreamCache([string] $Mount, [string] $Upper, [string] $Probe,
                                 [string] $Label, [string] $Phase, [int] $TimeoutMs) {
    foreach ($kind in @('file', 'directory')) {
        $leaf = "ads-cache-$Phase-$kind"
        & $Probe '--stream-cache' $kind (Join-Path $Mount $leaf) (Join-Path $Upper $leaf) $TimeoutMs
        if ($LASTEXITCODE -ne 0) { throw "Mounted ADS cache $kind regression: $LASTEXITCODE" }
        Write-Host "PASS ADS listing continues across expiry and refreshes / $Label / $Phase / $kind"
    }
}

function Assert-BackingStreams([string] $Root) {
    $path = Join-Path $Root 'stream-copy-probe.bin'
    $mark = Get-Content -LiteralPath $path -Stream Zone.Identifier -Raw
    $text = Get-Content -LiteralPath $path -Stream ExtraData -Raw
    if ($mark -ne '[ZoneTransfer] ZoneId=3' -or $text -ne 'user stream') {
        throw 'Backing copy did not preserve named streams'
    }
}

function Test-StreamCopyUp([string] $Mount, [string] $Lower, [string] $Upper,
                           [string] $Probe, [string] $Phase) {
    $name = 'stream-copy-probe.bin'
    if ($Phase -eq 'write') {
        & $Probe $Lower $Upper 'copy-stream-failure'
        if ($LASTEXITCODE -ne 0) { throw "Stream copy rollback failed: $LASTEXITCODE" }
        Assert-Content $Mount $name 'base before copy'
        Write-InPlaceText (Join-Path $Mount $name) 'base after copy'
    }
    Assert-Content $Mount $name 'base after copy'
    Assert-Content $Lower $name 'base before copy'
    Assert-BackingStreams $Lower
    Assert-BackingStreams $Upper
    Write-Host "PASS copy-up preserves named streams / $Phase"
}

function New-RelativeLinkFixture([string] $Path) {
    $target = Join-Path $Path 'link-target'
    $nested = Join-Path $Path 'links'
    $null = [IO.Directory]::CreateDirectory($target)
    $null = [IO.Directory]::CreateDirectory($nested)
    [IO.File]::WriteAllText((Join-Path $target 'value.txt'), 'lower')
    $null = [IO.File]::CreateSymbolicLink((Join-Path $Path 'alias-file'), 'link-target\value.txt')
    $null = [IO.File]::CreateSymbolicLink((Join-Path $nested 'parent-file'), '..\link-target\value.txt')
    $null = [IO.Directory]::CreateSymbolicLink((Join-Path $Path 'alias-dir'), 'link-target')
    $null = [IO.File]::CreateSymbolicLink((Join-Path $Path 'lower-move-file'), 'link-target\value.txt')
    $null = [IO.Directory]::CreateSymbolicLink((Join-Path $Path 'lower-move-dir'), 'link-target')
    foreach ($phase in @('write', 'remount')) {
        $null = [IO.File]::CreateSymbolicLink((Join-Path $Path "posix-link-$Phase-lower-file"), 'link-target\value.txt')
        $null = [IO.Directory]::CreateSymbolicLink((Join-Path $Path "posix-link-$Phase-lower-dir"), 'link-target')
    }
    $null = [IO.File]::CreateSymbolicLink((Join-Path $Path 'alias-loop'), 'alias-loop')
    $null = [IO.File]::CreateSymbolicLink((Join-Path $Path 'alias-outside'), '..\outside-probe.txt')
    $shadow = Join-Path $Path 'shadow-dir'
    $null = [IO.Directory]::CreateDirectory($shadow)
    [IO.File]::WriteAllText((Join-Path $shadow 'old.txt'), 'lower shadowed child')
    $null = [IO.File]::CreateSymbolicLink((Join-Path $Path 'alias-shadow-file'), 'shadow-dir\old.txt')
    $null = [IO.Directory]::CreateSymbolicLink((Join-Path $Path 'alias-shadow-dir'), 'shadow-dir')
}

function Test-RelativeLinks([string] $Mount, [string] $Upper, [string] $Lower, [string] $Phase) {
    $file = Join-Path $Mount 'alias-file'
    $target = Join-Path $Mount 'link-target\value.txt'
    $aliases = @('alias-file', 'links\parent-file', 'alias-dir\value.txt')
    if ($Phase -eq 'write') {
        foreach ($alias in $aliases) { Assert-Content $Mount $alias 'lower' }
        if ((Get-Item -LiteralPath $file -Force).LinkTarget -ne 'link-target\value.txt') {
            throw 'File link metadata did not expose the relative target'
        }
        if ((Get-Item -LiteralPath (Join-Path $Mount 'alias-dir') -Force).LinkTarget -ne 'link-target') {
            throw 'Directory link metadata did not expose the relative target'
        }
        foreach ($name in @('alias-loop', 'alias-outside')) {
            $opened = $false
            try { $null = [IO.File]::ReadAllText((Join-Path $Mount $name)); $opened = $true }
            catch { if ($_.Exception.GetBaseException() -isnot [IO.IOException]) { throw } }
            if ($opened) { throw "Unsupported symlink unexpectedly opened: $name" }
        }

        [IO.File]::WriteAllText($target, 'upper')
        foreach ($alias in $aliases) { Assert-Content $Mount $alias 'upper' }
        [IO.File]::WriteAllText($file, 'via link')
        Assert-Content $Mount 'link-target\value.txt' 'via link'
        if ([IO.File]::Exists((Join-Path $Upper 'alias-file'))) {
            throw 'Writing through a link created a separate upper file'
        }

        [IO.File]::Delete($target)
        foreach ($alias in $aliases) {
            $missing = $false
            try { $null = [IO.File]::ReadAllText((Join-Path $Mount $alias)) }
            catch {
                if ($_.Exception.GetBaseException() -isnot [IO.FileNotFoundException]) { throw }
                $missing = $true
            }
            if (!$missing) { throw "Link exposed a hidden target: $alias" }
        }

        [IO.File]::WriteAllText($target, 'recreated')
        [IO.File]::Delete($file)
        [IO.Directory]::Delete((Join-Path $Mount 'alias-dir'))
    }

    Assert-Content $Mount 'link-target\value.txt' 'recreated'
    Assert-Content $Mount 'links\parent-file' 'recreated'
    Assert-Content $Lower 'alias-file' 'lower'
    Assert-Content $Lower 'alias-dir\value.txt' 'lower'
    if ([IO.File]::Exists($file) -or
        [IO.Directory]::Exists((Join-Path $Mount 'alias-dir'))) {
        throw 'Deleting a symlink did not remove just its name in the merged view'
    }
    Write-Host "PASS relative links / $Phase / merged target, copy-up, whiteout"
}


function Test-VolumeAbsoluteLinks([string] $Mount, [string] $Lower,
                                  [string] $Probe, [string] $Phase) {
    $target = Join-Path $Mount 'rooted-target.txt'
    $alias = Join-Path $Mount 'rooted-link'
    $nested = Join-Path $Mount 'rooted-links'
    $moved = Join-Path $nested 'moved'
    if ($Phase -eq 'write') {
        # The original target is lower-only; identify it through the merged volume.
        & $Probe '--link-control' 'create' $alias $target 'file'
        if ($LASTEXITCODE -ne 0) { throw "Could not create a same-volume absolute link: $LASTEXITCODE" }
        Assert-Content $Mount 'rooted-link' 'rooted lower target'
        $null = [IO.Directory]::CreateDirectory($nested)
        [IO.File]::Move($alias, $moved)
        Assert-Content $Mount 'rooted-links\moved' 'rooted lower target'
        [IO.File]::WriteAllText($moved, 'rooted upper target')
        Assert-Content $Mount 'rooted-target.txt' 'rooted upper target'
        [IO.File]::Delete($target)
        try {
            $null = [IO.File]::ReadAllText($moved)
            throw 'The rooted link bypassed the target whiteout'
        } catch [IO.FileNotFoundException] {}
        [IO.File]::WriteAllText($target, 'rooted upper target')


    }

    Assert-Content $Mount 'rooted-links\moved' 'rooted upper target'
    Assert-Content $Lower 'rooted-target.txt' 'rooted lower target'
    if ($Phase -eq 'remount') {
        & $Probe '--link-control' 'create' $alias $target 'file'
        if ($LASTEXITCODE -ne 0) { throw "Could not create an absolute link on the drive mount: $LASTEXITCODE" }
        Assert-Content $Mount 'rooted-link' 'rooted upper target'
        [IO.File]::Delete($alias)
        [IO.File]::Delete($moved)
        Assert-Content $Mount 'rooted-target.txt' 'rooted upper target'
    }
    Write-Host "PASS same-volume absolute links / $Phase"
}

function Test-OpaqueReparseData([string] $Mount, [string] $Outside, [string] $Upper,
                                [string] $Probe, [string] $Phase) {
    $outsideFile = Join-Path $Outside 'a.txt'
    $otherFile = Join-Path $Outside 'b.txt'
    $outsideDir = Join-Path $Outside 'directory'
    if ($Phase -eq 'write') {
        $null = [IO.Directory]::CreateDirectory($outsideDir)
        [IO.File]::WriteAllText($outsideFile, 'first host target')
        [IO.File]::WriteAllText($otherFile, 'external file')
        [IO.File]::WriteAllText((Join-Path $outsideDir 'value.txt'), 'external directory')
    }
    $original = Join-Path $Mount 'opaque-original'
    $alias = Join-Path $Mount 'opaque-file'
    $junction = Join-Path $Mount 'opaque-junction'
    if ($Phase -eq 'write') {
        [IO.File]::Open($original, [IO.FileMode]::CreateNew).Dispose()
        $null = [IO.Directory]::CreateDirectory($junction)
        & $Probe '--link-control' 'raw-set' $original $outsideFile 'file'
        if ($LASTEXITCODE -ne 0) { throw "Opaque symlink write failed: $LASTEXITCODE" }
        [IO.File]::Move($original, $alias)
        & $Probe '--link-control' 'raw-set' $junction $outsideDir 'dir'
        if ($LASTEXITCODE -ne 0) { throw "Opaque junction write failed: $LASTEXITCODE" }

        # Replacing an existing opaque record of the same type must work.
        Assert-Content $Mount 'opaque-file' 'first host target'
        & $Probe '--link-control' 'raw-set' $alias $otherFile 'file'
        if ($LASTEXITCODE -ne 0) { throw "Opaque symlink replacement failed: $LASTEXITCODE" }
    }
    $outsideFile = $otherFile
    & $Probe '--link-control' 'raw-check' $alias $outsideFile 'file'
    if ($LASTEXITCODE -ne 0) { throw "Opaque symlink read failed: $LASTEXITCODE" }
    & $Probe '--link-control' 'raw-check' $junction $outsideDir 'dir'
    if ($LASTEXITCODE -ne 0) { throw "Opaque junction read failed: $LASTEXITCODE" }
    Assert-Content $Mount 'opaque-file' 'external file'
    Assert-Content $Mount 'opaque-junction\value.txt' 'external directory'
    [IO.File]::WriteAllText($alias, 'through file alias')
    [IO.File]::WriteAllText((Join-Path $junction 'value.txt'), 'through junction')
    Assert-Content $Outside 'b.txt' 'through file alias'
    Assert-Content $Outside 'directory\value.txt' 'through junction'
    [IO.File]::WriteAllText($otherFile, 'external file')
    [IO.File]::WriteAllText((Join-Path $outsideDir 'value.txt'), 'external directory')
    foreach ($path in @((Join-Path $Upper 'opaque-file'),
                        (Join-Path $Upper 'opaque-junction\value.txt'))) {
        try {
            $null = [IO.File]::ReadAllText($path)
            throw "Opaque backing record was followed: $path"
        } catch [IO.IOException] {} catch [UnauthorizedAccessException] {}
    }
    if ($Phase -eq 'remount') {
        & $Probe '--link-control' 'raw-clear' $junction $outsideDir 'dir'
        if ($LASTEXITCODE -ne 0) { throw "Opaque junction clear failed: $LASTEXITCODE" }
        if (@([IO.Directory]::GetFileSystemEntries($junction)).Count) {
            throw 'Clearing an opaque junction did not leave an empty directory'
        }
        & $Probe '--link-control' 'raw-clear' $alias $outsideFile 'file'
        if ($LASTEXITCODE -ne 0) { throw "Opaque symlink clear failed: $LASTEXITCODE" }
        if ([IO.File]::ReadAllText($alias) -ne '') { throw 'Cleared symlink is no longer an empty file' }
    }
    Write-Host "PASS opaque symlink and junction data / $Phase"
}

function Test-LowerLinkMove([string] $Mount, [string] $Lower, [string] $Phase) {
    $file = Join-Path $Mount 'lower-move-file'
    $dir = Join-Path $Mount 'lower-move-dir'
    $newFile = Join-Path $Mount 'lower-move-file-dest'
    $newDir = Join-Path $Mount 'lower-move-dir-dest'
    if ($Phase -eq 'write') {
        Assert-Content $Mount 'lower-move-file' 'recreated'
        Assert-Content $Mount 'lower-move-dir\value.txt' 'recreated'
        [IO.File]::Move($file, $newFile)
        [IO.Directory]::Move($dir, $newDir)
    }
    if ([IO.File]::Exists($file) -or [IO.Directory]::Exists($dir)) {
        throw 'Moving the lower link left the old merged name visible'
    }
    if ((Get-Item -LiteralPath $newFile -Force).LinkTarget -ne 'link-target\value.txt' -or
        (Get-Item -LiteralPath $newDir -Force).LinkTarget -ne 'link-target') {
        throw 'Moving a lower link copied the target rather than the link'
    }
    Assert-Content $Mount 'lower-move-file-dest' 'recreated'
    Assert-Content $Mount 'lower-move-dir-dest\value.txt' 'recreated'
    Assert-Content $Lower 'lower-move-file' 'lower'
    Assert-Content $Lower 'lower-move-dir\value.txt' 'lower'
    if ($Phase -eq 'remount') {
        [IO.File]::Delete($newFile)
        [IO.Directory]::Delete($newDir)
        Assert-Content $Mount 'link-target\value.txt' 'recreated'
        if ([IO.File]::Exists($file) -or [IO.Directory]::Exists($dir)) {
            throw 'Deleting the moved links exposed the old lower names'
        }
    }
    Write-Host "PASS lower relative link move, source whiteout and unchanged lower / $Phase"
}

function Test-UpperLinkMutation([string] $Mount, [string] $Probe, [string] $Phase) {
    $alias = Join-Path $Mount 'alias-file'
    $moved = Join-Path $Mount 'new-file-link'
    $nested = Join-Path $Mount 'new-links'
    $dir = Join-Path $nested 'directory'
    $renamedDir = Join-Path $nested 'moved-directory'
    if ($Phase -eq 'write') {
        & $Probe '--link-control' 'create' $alias 'link-target\value.txt' 'file'
        if ($LASTEXITCODE -ne 0) { throw "Could not create an upper file link: $LASTEXITCODE" }
        Assert-Content $Mount 'alias-file' 'recreated'
        [IO.File]::Move($alias, $moved)
        if ([IO.File]::Exists($alias)) { throw 'Moving the upper link exposed the lower link' }
        $null = [IO.Directory]::CreateDirectory($nested)
        & $Probe '--link-control' 'create' $dir '..\link-target' 'dir'
        if ($LASTEXITCODE -ne 0) { throw "Could not create an upper directory link: $LASTEXITCODE" }
        [IO.Directory]::Move($dir, $renamedDir)
        $escaped = Join-Path $Mount 'would-escape'
        try {
            [IO.Directory]::Move($renamedDir, $escaped)
            throw 'Renaming a link to an out-of-volume destination unexpectedly succeeded'
        } catch [System.IO.IOException] {}
        Assert-Content $Mount 'new-links\moved-directory\value.txt' 'recreated'
        [IO.File]::WriteAllText($moved, 'upper link write')
    }
    $expected = if ($Phase -eq 'write') { 'upper link write' } else { 'recreated' }
    Assert-Content $Mount 'new-file-link' $expected
    Assert-Content $Mount 'new-links\moved-directory\value.txt' $expected
    if ($Phase -eq 'remount') {
        & $Probe '--link-control' 'clear' $renamedDir
        if ($LASTEXITCODE -ne 0) { throw "Could not clear upper directory link: $LASTEXITCODE" }
        if ((Get-Item -LiteralPath $renamedDir -Force).Attributes -band [IO.FileAttributes]::ReparsePoint) {
            throw 'Clearing the tag left a reparse point'
        }
        if (@([IO.Directory]::GetFileSystemEntries($renamedDir)).Count) {
            throw 'Clearing a directory link did not leave an empty directory'
        }
        [IO.File]::Delete($moved)
        Assert-Content $Mount 'link-target\value.txt' 'recreated'
    } else {
        # Restore the fixture for earlier read-only link checks on remount.
        [IO.File]::WriteAllText($moved, 'recreated')
    }
    Write-Host "PASS upper relative link mutation / $Phase"
}

function Test-ShadowedDirectory([string] $Mount, [string] $Upper, [string] $Lower, [string] $Phase) {
    $lowerChild = 'shadow-dir\old.txt'
    if ($Phase -eq 'write') {
        Assert-Content $Mount $lowerChild 'lower shadowed child'
        Assert-Content $Mount 'alias-shadow-file' 'lower shadowed child'
        Assert-Content $Mount 'alias-shadow-dir\old.txt' 'lower shadowed child'
        [IO.File]::WriteAllText((Join-Path $Upper 'shadow-dir'), 'upper regular file')
    }
    Assert-Content $Mount 'shadow-dir' 'upper regular file'
    foreach ($name in @($lowerChild, 'alias-shadow-file', 'alias-shadow-dir\old.txt')) {
        $path = Join-Path $Mount $name
        $missing = $false
        try { $null = [IO.File]::ReadAllText($path) }
        catch {
            $e = $_.Exception.GetBaseException()
            if ($e -isnot [IO.DirectoryNotFoundException] -and $e -isnot [IO.FileNotFoundException]) { throw }
            if ($name -eq $lowerChild -and $e -isnot [IO.DirectoryNotFoundException]) { throw }
            $missing = $true
        }
        if (!$missing) { throw "Upper regular file did not hide lower directory entry: $name" }
    }
    $rejected = $false
    try { [IO.File]::WriteAllText((Join-Path $Mount 'shadow-dir\new.txt'), 'unexpected') }
    catch {
        if ($_.Exception.GetBaseException() -isnot [IO.DirectoryNotFoundException]) { throw }
        $rejected = $true
    }
    if (!$rejected) { throw 'Created a file below an upper regular file' }
    Assert-Content $Mount 'shadow-dir' 'upper regular file'
    Assert-Content $Lower $lowerChild 'lower shadowed child'
    Write-Host "PASS shadowed directory / $Phase / direct and link paths stay hidden"
}


function Test-DirectoryOverLowerFile([string] $Mount, [string] $Upper, [string] $Lower, [string] $Phase) {
    $name = 'lower-file-shadowed-by-dir'
    $directory = Join-Path $Mount $name
    $child = Join-Path $directory 'upper-child.txt'
    $metadata = ([string][char]0xF03A) + 'whiteout' + [char]0xF02E
    $marker = [IO.Path]::Combine($Upper, $metadata, $name)
    if ($Phase -eq 'write') {
        Assert-Content $Mount $name 'unchanged lower file'
        $null = [IO.Directory]::CreateDirectory((Join-Path $Upper $name))
        if ([IO.Directory]::GetFileSystemEntries($directory).Length) {
            throw 'Empty upper directory over lower file is not empty'
        }
        [IO.File]::WriteAllText($child, 'upper child')
        $entries = [IO.Directory]::GetFileSystemEntries($directory)
        if ($entries.Length -ne 1 -or [IO.Path]::GetFileName($entries[0]) -ne 'upper-child.txt') {
            throw 'Upper directory over lower file did not enumerate its child'
        }

        $notEmpty = $false
        try { [IO.Directory]::Delete($directory) }
        catch {
            $e = $_.Exception.GetBaseException()
            # ERROR_DIR_NOT_EMPTY
            if ($e -isnot [IO.IOException] -or ($e.HResult -band 0xFFFF) -ne 145) { throw }
            $notEmpty = $true
        }
        if (!$notEmpty) { throw 'Deleting a nonempty upper directory succeeded' }
        Assert-Content $directory 'upper-child.txt' 'upper child'

        [IO.File]::Delete($child)
        [IO.Directory]::Delete($directory)
    }
    if ([IO.File]::Exists($directory) -or [IO.Directory]::Exists($directory) -or
        ![IO.File]::Exists($marker)) {
        throw 'Deleting the upper directory did not keep the lower regular file hidden'
    }
    Assert-Content $Lower $name 'unchanged lower file'
    Write-Host "PASS directory over lower file / $Phase / enumerate, delete, retain whiteout"
}


function Test-TypeReplacement([string] $Mount, [string] $Upper, [string] $Lower, [string] $Phase) {
    $formerDir = Join-Path $Mount 'swap-dir'
    $formerFile = Join-Path $Mount 'swap-file'
    $oldChild = Join-Path $formerDir 'old.txt'
    $newChild = Join-Path $formerFile 'new.txt'
    if ($Phase -eq 'write') {
        Assert-Content $Mount 'swap-dir\old.txt' 'old child'
        Assert-Content $Mount 'swap-file' 'old file'
        [IO.File]::Delete($oldChild)
        [IO.Directory]::Delete($formerDir)
        [IO.File]::Delete($formerFile)
        [IO.File]::WriteAllText($formerDir, 'new file')
        $null = [IO.Directory]::CreateDirectory($formerFile)
        [IO.File]::WriteAllText($newChild, 'new child')

        $moved = Join-Path $Mount 'swap-moved'
        [IO.File]::Move($formerDir, $moved)
        if ([IO.Directory]::Exists($formerDir)) { throw 'Moving the replacement file exposed the lower directory' }
        [IO.File]::Move($moved, $formerDir)
    }

    Assert-Content $Mount 'swap-dir' 'new file'
    Assert-Content $Mount 'swap-file\new.txt' 'new child'
    $blocked = $false
    try { $null = [IO.File]::ReadAllText($oldChild) }
    catch {
        if ($_.Exception.GetBaseException() -isnot [IO.DirectoryNotFoundException]) { throw }
        $blocked = $true
    }
    if (!$blocked) { throw 'Reading through the replacement file exposed a lower child' }

    if ($Phase -eq 'remount') {
        [IO.File]::Delete($formerDir)
        [IO.File]::Delete($newChild)
        [IO.Directory]::Delete($formerFile)
        $markerDir = Join-Path $Upper (([string][char]0xF03A) + 'whiteout' + [char]0xF02E)
        if ([IO.Directory]::Exists($formerDir) -or [IO.File]::Exists($formerFile) -or
            ![IO.File]::Exists((Join-Path $markerDir 'swap-dir')) -or
            ![IO.File]::Exists((Join-Path $markerDir 'swap-file'))) {
            throw 'Deleting a type replacement exposed its lower name'
        }
    }
    Assert-Content $Lower 'swap-dir\old.txt' 'old child'
    Assert-Content $Lower 'swap-file' 'old file'
    Write-Host "PASS type replacement / $Phase / file and directory swaps stay isolated"
}


function Test-MergedDirectoryMove([string] $Mount, [string] $Upper, [string] $Lower, [string] $Phase) {
    $source = Join-Path $Mount 'move-source'
    $target = Join-Path $Mount 'move-dest\replaced'
    if ($Phase -eq 'write') {
        [IO.File]::WriteAllText((Join-Path $source 'sub\live.txt'), 'upper edit')
        [IO.File]::WriteAllText((Join-Path $source 'sub\new.txt'), 'upper-only child')
        [IO.File]::Delete((Join-Path $source 'sub\hidden.txt'))
        [IO.File]::Delete((Join-Path $target 'old.txt'))
        [IO.Directory]::Delete($target)
        [IO.Directory]::Move($source, $target)
    }

    Assert-Content $target 'root.txt' 'lower carry over'
    Assert-Content $target 'sub\live.txt' 'upper edit'
    Assert-Content $target 'sub\new.txt' 'upper-only child'
    Assert-Content $Lower 'move-source\sub\live.txt' 'lower original'
    Assert-Content $Lower 'move-source\sub\hidden.txt' 'lower hidden'
    Assert-Content $Lower 'move-dest\replaced\old.txt' 'old destination'
    $metadata = ([string][char]0xF03A) + 'whiteout' + [char]0xF02E
    if ([IO.Directory]::Exists($source) -or ![IO.Directory]::Exists((Join-Path $target 'sub\empty')) -or
        [IO.File]::Exists((Join-Path $target 'old.txt')) -or
        [IO.File]::Exists((Join-Path $target 'sub\hidden.txt')) -or
        [IO.Directory]::GetFileSystemEntries((Join-Path $target 'sub')).Length -ne 3 -or
        ![IO.File]::Exists([IO.Path]::Combine($Upper, $metadata, 'move-source')) -or
        ![IO.File]::Exists([IO.Path]::Combine($Upper, 'move-dest', $metadata, 'replaced'))) {
        throw 'Directory move lost an entry, exposed lower data, or dropped a required whiteout'
    }
    Write-Host "PASS merged directory move / $Phase / source hidden and destination complete"
}


function Test-RenamePublication([string] $Mount, [string] $Upper, [string] $Lower,
                                [string] $Probe, [string] $Phase) {
    $source = Join-Path $Mount 'publish-src\folder'
    $target = Join-Path $Mount 'published-folder'
    $metadata = ([string][char]0xF03A) + 'whiteout' + [char]0xF02E
    if ($Phase -eq 'write') {
        $parent = Join-Path $Upper 'publish-src'
        $null = [IO.Directory]::CreateDirectory($parent)
        $blocker = Join-Path $parent $metadata
        [IO.File]::WriteAllText($blocker, 'not a marker directory')
        try {
            $denied = $false
            try { [IO.Directory]::Move($source, $target) }
            catch {
                $e = $_.Exception.GetBaseException()
                if ($e -isnot [IO.IOException] -and $e -isnot [UnauthorizedAccessException]) { throw }
                $denied = $true
            }
            if (!$denied -or [IO.Directory]::Exists($target)) {
                throw 'The destination was published despite failure to prepare the source whiteout'
            }
        } finally {
            [IO.File]::Delete($blocker)
        }
        # Some backing filesystems reject the malformed marker path during lookup.
        Assert-Content $source 'child.txt' 'lower source'
        [IO.Directory]::Move($source, $target)

        $name = 'rollback-file.txt'
        [IO.File]::WriteAllText((Join-Path $Upper $name), 'upper rollback file')
        $markerDir = Join-Path $Upper $metadata
        $null = [IO.Directory]::CreateDirectory($markerDir)
        $marker = Join-Path $markerDir $name
        foreach ($existing in @($false, $true)) {
            if ($existing) { [IO.File]::WriteAllBytes($marker, [byte[]]::new(0)) }
            & $Probe $Lower $Upper $name 'rename-must-fail.txt'
            if ($LASTEXITCODE -ne 0) { throw "Injected native move failed its checks: $LASTEXITCODE" }
            if ([IO.File]::Exists($marker) -ne $existing -or
                [IO.File]::Exists((Join-Path $Mount 'rename-must-fail.txt'))) {
                throw 'Failed native move did not roll back only its new whiteout'
            }
            Assert-Content $Mount $name 'upper rollback file'
        }
        [IO.File]::Delete($marker)
        Write-Host 'PASS failed native moves remove only newly created markers'
        & $Probe $Lower $Upper
        if ($LASTEXITCODE -ne 0) { throw "Injected backing-handle open failed its checks: $LASTEXITCODE" }
        Write-Host 'PASS rename retry rejects a replacement of its prepared directory'
    }
    if ([IO.Directory]::Exists($source) -or
        ![IO.File]::Exists([IO.Path]::Combine($Upper, 'publish-src', $metadata, 'folder'))) {
        throw 'A successful move did not keep the old lower directory hidden'
    }
    if ([IO.Directory]::Exists((Join-Path $Mount 'rename-handle-src')) -or
        ![IO.Directory]::Exists((Join-Path $Mount 'rename-handle-dst')) -or
        ![IO.Directory]::Exists((Join-Path $Lower 'rename-handle-src'))) {
        throw 'The handle-backed rename is not visible in the expected layer'
    }
    Assert-Content $Mount 'rename-handle-dst\child.txt' 'lower directory child'
    Assert-Content $Lower 'rename-handle-src\child.txt' 'lower directory child'
    Write-Host "PASS rename retains the prepared upper handle / $Phase"
    Assert-Content $target 'child.txt' 'lower source'
    Assert-Content $Lower 'publish-src\folder\child.txt' 'lower source'
    Write-Host "PASS rename publication / $Phase / source whiteout required"
}

function Test-LegacyFileRenameIdentity($Mount, $Upper, $Probe, $Label, $Phase) {
    foreach ($mode in @('no-replace', 'replace')) {
        $stem = "legacy-file-rename-$Phase-$mode"
        $src = "$stem\source"
        $dst = "$stem\dest"
        $moved = Join-Path $Upper "$stem\moved"
        $null = [IO.Directory]::CreateDirectory((Join-Path $Upper $stem))
        [IO.File]::WriteAllText((Join-Path $Upper $src), 'a')
        if ($mode -eq 'replace') { [IO.File]::WriteAllText((Join-Path $Upper $dst), 't') }
        & $Probe '--legacy-upper-rename' ([IO.Path]::Combine($Mount, $src)) ([IO.Path]::Combine($Mount, $dst)) (Join-Path $Upper $src) $moved $mode 'file'
        if ($LASTEXITCODE -ne 0) { throw "Legacy file rename failed: $Label / $Phase / $mode" }
        Assert-Content $Upper $dst 'a'
        Assert-Content $Upper $src 'p'
        Assert-Content $Mount $dst 'a'
        if ([IO.File]::Exists($moved)) { throw "Legacy rename left the original file at the displaced path" }
        Write-Host "PASS legacy file rename identity / $Label / $Phase / $mode"
    }
}

function Test-LegacyLowerFileRename($Mount, $Upper, $Lower, $Probe, $Label, $Phase) {
    $failed = @()
    foreach ($mode in @('no-replace', 'replace')) {
        $stem = "legacy-lower-rename-$Phase-$mode"
        $src = "$stem\source"
        $dst = "$stem\dest"
        $upperDst = Join-Path $Upper $dst
        $null = [IO.Directory]::CreateDirectory((Join-Path $Upper $stem))
        if ($mode -eq 'replace') { [IO.File]::WriteAllText($upperDst, 't') }
        & $Probe '--legacy-lower-rename' ([IO.Path]::Combine($Mount, $src)) ([IO.Path]::Combine($Mount, $dst)) (Join-Path $Upper $src) $upperDst $mode
        if ($LASTEXITCODE -ne 0) { $failed += $mode; continue }
        Assert-Content $Mount $dst 'l'
        Assert-Content $Lower $src 'l'
        if ([IO.File]::Exists((Join-Path $Mount $src))) { throw "Legacy rename exposed old lower file: $src" }
        Write-Host "PASS legacy lower file rename identity / $Label / $Phase / $mode"
    }
    if ($failed.Count) { throw "Legacy lower file rename failed: $Label / $Phase / $failed" }
}

function Test-LegacyUpperDirectoryRename($Mount, $Upper, $Probe, $Label, $Phase) {
    $failed = @()
    foreach ($layout in @('same', 'cross')) {
        $left = "legacy-upper-dir-$Phase-$layout-left"
        $right = if ($layout -eq 'cross') { "legacy-upper-dir-$Phase-$layout-right" } else { $left }
        $src = "$left\source"
        $dst = "$right\dest"
        $upperSrc = Join-Path $Upper $src
        $moved = Join-Path $Upper "$left\moved"
        $null = [IO.Directory]::CreateDirectory($upperSrc)
        $null = [IO.Directory]::CreateDirectory((Join-Path $Upper $right))
        [IO.File]::WriteAllText((Join-Path $upperSrc 'child'), 'a')
        & $Probe '--legacy-upper-rename' ([IO.Path]::Combine($Mount, $src)) ([IO.Path]::Combine($Mount, $dst)) $upperSrc $moved 'no-replace' 'directory'
        if ($LASTEXITCODE -ne 0 -or ![IO.Directory]::Exists($upperSrc) -or
            [IO.File]::Exists((Join-Path $upperSrc 'child')) -or [IO.Directory]::Exists($moved)) {
            $failed += $layout
            continue
        }
        Assert-Content $Upper "$dst\child" 'a'
        Assert-Content $Mount "$dst\child" 'a'
        Write-Host "PASS legacy upper directory rename identity / $Label / $Phase / $layout"
    }
    if ($failed.Count) { throw "Legacy upper directory rename moved the wrong object or failed: $Label / $Phase / $failed" }
}

function Test-LegacyMergedDirectoryRename($Mount, $Upper, $Lower, $Probe, $Label, $Phase) {
    $failed = @()
    foreach ($layout in @('same', 'cross')) {
        $left = "legacy-merged-dir-$Phase-$layout-left"
        $right = if ($layout -eq 'cross') { "legacy-merged-dir-$Phase-$layout-right" } else { $left }
        $src = "$left\source"
        $dst = "$right\dest"
        $upperSrc = Join-Path $Upper $src
        $null = [IO.Directory]::CreateDirectory($upperSrc)
        $null = [IO.Directory]::CreateDirectory((Join-Path $Upper $right))
        [IO.File]::WriteAllText((Join-Path $upperSrc 'upper-child'), 'u')
        & $Probe '--legacy-merged-rename' ([IO.Path]::Combine($Mount, $src)) ([IO.Path]::Combine($Mount, $dst)) $upperSrc (Join-Path $Upper "$left\moved") (Join-Path $Upper $dst)
        if ($LASTEXITCODE -ne 0) { $failed += $layout; continue }
        Assert-Content $Mount "$dst\upper-child" 'u'
        Assert-Content $Mount "$dst\lower-child" 'l'
        Assert-Content $Lower "$src\lower-child" 'l'
        if ([IO.Directory]::Exists((Join-Path $Mount $src))) { throw "Legacy merged rename exposed old source: $src" }
        Write-Host "PASS legacy merged directory rename identity / $Label / $Phase / $layout"
    }
    if ($failed.Count) { throw "Legacy merged directory rename failed: $Label / $Phase / $failed" }
}

function Test-LegacyLowerDirectoryRename($Mount, $Upper, $Lower, $Probe, $Label, $Phase) {
    $failed = @()
    foreach ($kind in @('file', 'directory')) {
        $left = "legacy-lower-dir-$Phase-$kind-left"
        $right = "legacy-lower-dir-$Phase-$kind-right"
        $src = "$left\source"
        $dst = "$right\dest"
        $child = "$src\nested\child"
        $null = [IO.Directory]::CreateDirectory((Join-Path $Upper $left))
        $null = [IO.Directory]::CreateDirectory((Join-Path $Upper $right))
        & $Probe '--legacy-lower-dir-rename' ([IO.Path]::Combine($Mount, $src)) ([IO.Path]::Combine($Mount, $dst)) (Join-Path $Upper $src) (Join-Path $Upper $dst) (Join-Path $Lower $child) $kind
        if ($LASTEXITCODE -ne 0) { $failed += $kind; continue }
        Assert-Content $Mount "$dst\nested\child" 'l'
        Assert-Content $Lower $child 'l'
        if ([IO.Directory]::Exists((Join-Path $Mount $src))) { throw "Legacy rename exposed old lower directory: $src" }
        Write-Host "PASS legacy lower directory rename and retry / $Label / $Phase / $kind"
    }
    if ($failed.Count) { throw "Legacy lower directory rename and retry failed: $Label / $Phase / $failed" }
}

function Assert-ExactName($Root, $Parent, $Name) {
    $entries = [IO.Directory]::GetFileSystemEntries((Join-Path $Root $Parent)) |
        ForEach-Object { [IO.Path]::GetFileName($_) } |
        Where-Object { $_ -eq $Name }
    if (@($entries).Count -ne 1 -or $entries -cne $Name) {
        throw "Expected exactly '$Name' under '$Root\$Parent', got '$entries'"
    }
}

function Test-LegacyCaseRename($Mount, $Upper, $Lower, $Probe, $Label, $Phase) {
    $parent = "legacy-case-$Phase"
    $null = [IO.Directory]::CreateDirectory((Join-Path $Upper $parent))
    $src = "$parent\report.txt"
    $dst = "$parent\REPORT.txt"
    $upperSrc = Join-Path $Upper $src
    [IO.File]::WriteAllText($upperSrc, 'a')
    & $Probe '--legacy-case-rename' ([IO.Path]::Combine($Mount, $src)) ([IO.Path]::Combine($Mount, $dst)) $upperSrc (Join-Path $Upper "$parent\displaced.txt")
    if ($LASTEXITCODE -ne 0) { throw "Legacy upper-file case rename failed: $Label / $Phase" }
    Assert-Content $Mount $dst 'a'
    Assert-ExactName $Upper $parent 'REPORT.txt'
    Assert-ExactName $Mount $parent 'REPORT.txt'
    Write-Host "PASS legacy case rename protects replacement / $Label / $Phase"

    $src = "$parent\source"
    $dst = "$parent\SOURCE"
    & $Probe '--legacy-case-rename' ([IO.Path]::Combine($Mount, $src)) ([IO.Path]::Combine($Mount, $dst))
    if ($LASTEXITCODE -ne 0) { throw "Legacy lower-directory case rename failed: $Label / $Phase" }
    Assert-ExactName $Upper $parent 'SOURCE'
    Assert-ExactName $Mount $parent 'SOURCE'
    Assert-ExactName $Lower $parent 'source'
    Assert-Content $Mount "$dst\child.txt" 'lower case child'
    Assert-Content $Lower "$src\child.txt" 'lower case child'
    if (![IO.File]::Exists((Join-Path $Lower "$dst\child.txt"))) { throw 'The lower mount must resolve both directory spellings' }
    if ([IO.File]::Exists((Join-Path $Upper "$dst\child.txt"))) { throw 'Case-only rename should not copy lower descendants' }
    if ($Phase -eq 'remount') {
        [IO.File]::Delete((Join-Path $Mount "$dst\child.txt"))
        foreach ($alias in @($src, $dst)) {
            if ([IO.File]::Exists((Join-Path $Mount "$alias\child.txt"))) {
                throw "Deleted lower child reappeared through casing alias: $alias"
            }
        }
        Assert-Content $Lower "$src\child.txt" 'lower case child'
    }
    Write-Host "PASS legacy case rename preserves merged directory / $Label / $Phase"
}

function Test-LegacyCaseRemount($Mount, $Label) {
    Assert-ExactName $Mount 'legacy-case-write' 'REPORT.txt'
    Assert-ExactName $Mount 'legacy-case-write' 'SOURCE'
    Assert-Content $Mount 'legacy-case-write\REPORT.txt' 'a'
    Assert-Content $Mount 'legacy-case-write\SOURCE\child.txt' 'lower case child'
    Write-Host "PASS legacy case rename spelling after remount / $Label"
}


function Test-UnicodeMergeNames($Mount, $Lower, $Upper, $Label, $Phase) {
    $dir = 'unicode-merge'
    $shadow = 'étage.txt'
    $hidden = 'ömega.txt'
    $composed = 'Café.txt'
    $decomposed = "Cafe$([char]0x0301).txt"
    if ($Phase -eq 'write') {
        $writable = Join-Path $Upper $dir
        $markers = Join-Path $writable "$([char]0xF03A)whiteout$([char]0xF02E)"
        $null = [IO.Directory]::CreateDirectory($markers)
        [IO.File]::WriteAllText((Join-Path $writable $shadow), 'upper Unicode')
        [IO.File]::WriteAllBytes((Join-Path $markers $hidden), [byte[]]::new(0))
    }

    $entries = @(Get-ChildItem -LiteralPath (Join-Path $Mount $dir) -Force -Name)
    $ordinal = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    $ordinal.UnionWith([string[]]$entries)
    if ($entries.Count -ne 3 -or !$ordinal.SetEquals([string[]]@($shadow, $composed, $decomposed))) {
        throw "Unicode directory merge ($Label / $Phase): got $($entries -join ', ')"
    }
    Assert-Content $Mount "$dir\Étage.txt" 'upper Unicode'
    Assert-Content $Lower "$dir\Étage.txt" 'lower Unicode'
    Assert-Content $Lower "$dir\Ömega.txt" 'hidden lower Unicode'
    Write-Host "PASS Unicode shadow and whiteout; distinct normalization forms stay distinct / $Label / $Phase"
}
