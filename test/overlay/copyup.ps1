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

function Assert-CopySecurity($Expected, [string] $Path, [switch] $RequireProtected,
                             [switch] $IgnoreAllowOrder) {
    $actual = Get-CopySecuritySnapshot $Path
    $rulesMatch = $actual.Rules -ceq $Expected.Rules
    # NTFS may reorder allow-only ACEs when creating a new protected object.
    # Do not ignore order when either descriptor has a deny rule.
    if (!$rulesMatch -and $IgnoreAllowOrder -and
        $actual.Rules -notmatch ':Deny:' -and $Expected.Rules -notmatch ':Deny:') {
        $rulesMatch = (($actual.Rules -split ';' | Sort-Object) -join ';') -ceq
                      (($Expected.Rules -split ';' | Sort-Object) -join ';')
    }
    if ($actual.Owner -ne $Expected.Owner -or $actual.Group -ne $Expected.Group -or
        !$rulesMatch -or ($RequireProtected -and !$actual.Protected)) {
        throw "Unexpected security at ${Path}: expected ${Expected}; got ${actual}"
    }
}

function Test-DataCopySecurity([string] $Mount, [string] $Upper, [string] $Lower,
                               [string] $Label, [string] $Phase, [hashtable] $Snapshots) {
    $name = 'acl-data-copy.txt'
    $mounted = Join-Path $Mount $name
    $backing = Join-Path $Upper $name
    $source = Join-Path $Lower $name
    if ($Phase -eq 'write') {
        $Snapshots[$name] = @{
            Visible = Get-CopySecuritySnapshot $mounted
            Source = Get-CopySecuritySnapshot $source
        }
        if ([IO.File]::Exists($backing)) { throw 'Reading the lower ACL caused copy-up' }
        [IO.File]::AppendAllText($mounted, ' + upper')
    }

    $state = $Snapshots[$name]
    Assert-CopySecurity $state.Visible $backing -RequireProtected -IgnoreAllowOrder
    Assert-CopySecurity $state.Visible $mounted -RequireProtected -IgnoreAllowOrder
    Assert-CopySecurity $state.Source $source
    Assert-Content $Mount $name 'lower + upper'
    Assert-Content $Lower $name 'lower'
    Write-Host "PASS file data copy-up preserves owner, group and DACL / $Label / $Phase"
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
