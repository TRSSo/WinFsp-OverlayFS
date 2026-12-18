function Assert-InternalDirectoryAttributes([string] $Path) {
    $expected = [IO.FileAttributes]'Directory, Hidden, System'
    if (([IO.File]::GetAttributes($Path) -band $expected) -ne $expected) {
        throw "Internal directory lacks Hidden or System: $Path"
    }
}

function Test-PrivateDirectoryAttributeDenied([string] $Mount, [string] $Upper, [string] $Lower) {
    $folder = 'private-attrs-denied'
    $privateName = "$([char]0xF03A)whiteout$([char]0xF02E)"
    $stage = Join-Path $Upper (Get-CopyStageName)
    $markers = Join-Path (Join-Path $Upper $folder) $privateName
    $lowerDir = [IO.Directory]::CreateDirectory((Join-Path $Lower $folder)).FullName
    $null = [IO.Directory]::CreateDirectory($markers)
    foreach ($name in @('copy.txt', 'copy-retry.txt', 'delete.txt', 'delete-retry.txt')) {
        [IO.File]::WriteAllText((Join-Path $lowerDir $name), 'lower')
    }

    $bits = [IO.FileAttributes]'Hidden, System'
    $sid = [Security.Principal.WindowsIdentity]::GetCurrent().User
    $deny = [Security.AccessControl.FileSystemAccessRule]::new(
        $sid, [Security.AccessControl.FileSystemRights]::WriteAttributes, 'Deny')
    $original = @{}
    try {
        foreach ($dir in @($stage, $markers)) {
            $item = [IO.DirectoryInfo]::new($dir)
            $attrs = [IO.File]::GetAttributes($dir)
            [IO.File]::SetAttributes($dir, ($attrs -band (-bnot [int]$bits)))
            $modified = [IO.FileSystemAclExtensions]::GetAccessControl($item, 'Access')
            $original[$dir] = $modified.GetSecurityDescriptorSddlForm('Access')
            $modified.AddAccessRule($deny)
            [IO.FileSystemAclExtensions]::SetAccessControl($item, $modified)
            $rejected = $false
            try {
                [IO.File]::SetAttributes($dir, ($attrs -bor $bits))
            } catch {
                if (($_.Exception.GetBaseException().HResult -band 0xffff) -ne 5) { throw }
                $rejected = $true
            }
            if (!$rejected) { throw "Backing NTFS did not deny writing attributes: $dir" }
        }

        [IO.File]::AppendAllText((Join-Path $Mount "$folder\copy.txt"), '+edited')
        Assert-SharedBackingContent (Join-Path $Upper "$folder\copy.txt") 'lower+edited'
        Assert-Content $Lower "$folder\copy.txt" 'lower'
        [IO.File]::Delete((Join-Path $Mount "$folder\delete.txt"))
        if (![IO.File]::Exists((Join-Path $markers 'delete.txt')) -or
            [IO.File]::Exists((Join-Path $Mount "$folder\delete.txt"))) {
            throw 'WriteAttributes denial blocked publishing a whiteout'
        }
        Assert-Content $Lower "$folder\delete.txt" 'lower'
        foreach ($dir in @($stage, $markers)) {
            if ([IO.File]::GetAttributes($dir) -band $bits) {
                throw "Private attributes unexpectedly changed despite denial: $dir"
            }
        }
    } finally {
        foreach ($dir in $original.Keys) {
            $item = [IO.DirectoryInfo]::new($dir)
            $restored = [IO.FileSystemAclExtensions]::GetAccessControl($item, 'Access')
            $restored.SetSecurityDescriptorSddlForm($original[$dir], 'Access')
            [IO.FileSystemAclExtensions]::SetAccessControl($item, $restored)
        }
    }

    [IO.File]::AppendAllText((Join-Path $Mount "$folder\copy-retry.txt"), '+edited')
    [IO.File]::Delete((Join-Path $Mount "$folder\delete-retry.txt"))
    Assert-SharedBackingContent (Join-Path $Upper "$folder\copy-retry.txt") 'lower+edited'
    if (![IO.File]::Exists((Join-Path $markers 'delete-retry.txt'))) { throw 'Whiteout retry did not publish the marker' }
    Assert-InternalDirectoryAttributes $stage
    Assert-InternalDirectoryAttributes $markers
    Write-Host 'PASS NTFS WriteAttributes denial does not block copy-up or whiteouts; attributes recover after ACL restore'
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

    # More than 512 bytes: force the heap-sized descriptor retry without
    # granting any extra permissions to the account that runs the copy.
    $large = 'acl-copy-large.txt'
    $largeLower = Join-Path $Lower $large
    $largeUpper = Join-Path $Upper $large
    [IO.File]::WriteAllText($largeLower, 'lower')
    $largeItem = [IO.FileInfo]::new($largeLower)
    $largeAcl = [IO.FileSystemAclExtensions]::GetAccessControl($largeItem, 'Access')
    foreach ($rid in 2000..2031) {
        $unused = [Security.Principal.SecurityIdentifier]::new("S-1-5-21-666000001-666000002-666000003-$rid")
        $ace = [Security.AccessControl.FileSystemAccessRule]::new($unused, 'ReadData', 'Deny')
        $largeAcl.AddAccessRule($ace)
    }
    [IO.FileSystemAclExtensions]::SetAccessControl($largeItem, $largeAcl)
    if ((Get-Acl -LiteralPath $largeLower).GetSecurityDescriptorBinaryForm().Length -le 512) {
        throw 'Large copy-up security fixture does not exceed the inline buffer'
    }
    $expected = Get-CopySecuritySnapshot $largeLower
    [IO.File]::AppendAllText((Join-Path $Mount $large), '+append')
    Assert-CopySecurity $expected $largeUpper -RequireProtected
    Assert-CopySecurity $expected $largeLower
    Assert-Content $Upper $large 'lower+append'
    Assert-Content $Lower $large 'lower'
    Write-Host 'PASS copy-up larger than inline security buffer preserves owner, group and DACL'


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
      if ($leaf -eq $leaves[1]) {
        # Simulate an existing whiteout directory without these attributes.
        [IO.File]::SetAttributes($physicalMarkers, [IO.FileAttributes]::Directory)
      }
      $lowerFile = [IO.Path]::Combine($lowerMarker, $leaf)
      $mergedFile = [IO.Path]::Combine($mergedMarker, $leaf)
      [IO.File]::WriteAllText($lowerFile, 'lower, unchanged')
      if ([IO.File]::ReadAllText($mergedFile) -ne 'lower, unchanged') { throw 'Lower file could not be read' }
      [IO.File]::Delete($mergedFile)
      Assert-InternalDirectoryAttributes $physicalMarkers
      $marker = [IO.FileInfo]::new([IO.Path]::Combine($physicalMarkers, $leaf))
      if (!$marker.Exists -or $marker.Length -ne 0 -or
          !($marker.Attributes -band [IO.FileAttributes]::Hidden) -or
          [IO.File]::Exists($mergedFile) -or [IO.File]::ReadAllText($lowerFile) -ne 'lower, unchanged') {
        throw "Wrong marker layout or overlay visibility (name length $($leaf.Length))"
      }
    }
    if ([IO.File]::GetAttributes($upperMarker) -band [IO.FileAttributes]'Hidden, System') {
      throw 'The ordinary parent of a whiteout directory must not be hidden'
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

    Test-PrivateDirectoryAttributeDenied $Mount $Upper $Lower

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
        [IO.File]::WriteAllText((Join-Path $writable 'collision-lge63m.txt'), 'upper collision')
        [IO.File]::WriteAllBytes((Join-Path $markers $hidden), [byte[]]::new(0))
    }

    $entries = @(Get-ChildItem -LiteralPath (Join-Path $Mount $dir) -Force -Name)
    $ordinal = [Collections.Generic.HashSet[string]]::new([StringComparer]::Ordinal)
    $ordinal.UnionWith([string[]]$entries)
    $expected = [string[]]@($shadow, $composed, $decomposed, 'collision-o2zotx.txt', 'collision-lge63m.txt')
    if ($entries.Count -ne $expected.Count -or !$ordinal.SetEquals($expected)) {
        throw "Unicode directory merge ($Label / $Phase): got $($entries -join ', ')"
    }
    Assert-Content $Mount "$dir\Étage.txt" 'upper Unicode'
    Assert-Content $Lower "$dir\Étage.txt" 'lower Unicode'
    Assert-Content $Lower "$dir\Ömega.txt" 'hidden lower Unicode'
    Assert-Content $Mount "$dir\collision-o2zotx.txt" 'lower collision'
    Assert-Content $Mount "$dir\collision-lge63m.txt" 'upper collision'
    Write-Host "PASS Unicode shadow and whiteout; distinct normalizations and equal-hash names retained / $Label / $Phase"
}
