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
    $deep = Join-Path $Path 'ancestor-probe\walk\deep'
    $null = [IO.Directory]::CreateDirectory((Join-Path $deep 'last'))
    [IO.File]::WriteAllText((Join-Path $deep 'last\leaf.txt'), 'deep lower')
    $null = [IO.Directory]::CreateSymbolicLink((Join-Path $deep 'alias'), 'last')
    $masked = Join-Path $Path 'ancestor-probe\outer\masked\sub'
    $null = [IO.Directory]::CreateDirectory($masked)
    [IO.File]::WriteAllText((Join-Path $masked 'old.txt'), 'masked lower')
}

function Test-DeepAncestorVisibility([string] $Mount, [string] $Lower, [string] $Phase) {
    $deep = 'ancestor-probe\walk\deep'
    Assert-Content $Mount "$deep\last\leaf.txt" 'deep lower'
    Assert-Content $Mount "$deep\alias\leaf.txt" 'deep lower'
    $masked = 'ancestor-probe\outer\masked'
    $visible = Join-Path $Mount $masked
    $old = Join-Path $visible 'sub\old.txt'
    if ($Phase -eq 'write') {
        Assert-Content $Mount "$masked\sub\old.txt" 'masked lower'
        [IO.File]::Delete($old)
        [IO.Directory]::Delete((Join-Path $visible 'sub'))
        [IO.Directory]::Delete($visible)
        $null = [IO.Directory]::CreateDirectory($visible)
        $null = [IO.Directory]::CreateDirectory((Join-Path $visible 'sub'))
        [IO.File]::WriteAllText((Join-Path $visible 'sub\upper.txt'), 'visible upper')
    }
    Assert-Content $Mount "$masked\sub\upper.txt" 'visible upper'
    try {
        $null = [IO.File]::ReadAllText($old)
        throw 'The recreated upper ancestor exposed a masked lower descendant'
    } catch [IO.FileNotFoundException] {}
    Assert-Content $Lower "$masked\sub\old.txt" 'masked lower'
    Write-Host "PASS deep ancestor visibility / $Phase / lower links and recreated upper"
}

function Test-DeepAncestorModePair([string] $Exe, [string] $WorkDir, [string] $Lower) {
    foreach ($enabled in @($false, $true)) {
        $mode = if ($enabled) { 'batch-on' } else { 'batch-off' }
        $upper = [IO.Directory]::CreateDirectory((Join-Path $WorkDir "ancestor-$mode-upper")).FullName
        $mount = Join-Path $WorkDir "ancestor-$mode-mount"
        $ready = Join-Path $mount 'config.txt'
        $arguments = @('-l', $Lower, '-u', $upper, '-m', $mount)
        if ($enabled) { $arguments += '--batch-lower-parents' }
        foreach ($phase in @('write', 'remount')) {
            $process = Start-Filesystem $Exe $arguments
            try {
                Wait-Path $ready $process
                $missing = Join-Path $mount 'ancestor-probe\walk\deep\last\missing.txt'
                try {
                    $null = [IO.File]::ReadAllText($missing)
                    throw "Deep missing name unexpectedly resolved: $mode"
                } catch [IO.FileNotFoundException] {}
                Test-DeepAncestorVisibility $mount $Lower $phase
            } finally {
                Stop-Filesystem $process
                Wait-Path $ready $null -Unmounted
            }
        }
        Write-Host "PASS DwarFS deep ancestor parity / $mode / write and remount"
    }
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

function New-LowerNativeJunctionFixture([string] $Lower, [string] $Probe) {
    $target = [IO.Directory]::CreateDirectory((Join-Path $Lower 'native-junction-target')).FullName
    [IO.File]::WriteAllText((Join-Path $target 'value.txt'), 'native lower target')
    $link = [IO.Directory]::CreateDirectory((Join-Path $Lower 'native-lower-junction')).FullName
    & $Probe '--link-control' 'raw-set' $link $target 'dir'
    if ($LASTEXITCODE -ne 0) { throw "Could not create the native lower junction: $LASTEXITCODE" }
}

function Test-LowerNativeJunction([string] $Mount, [string] $Lower, [string] $Upper,
                                  [string] $Probe, [string] $Phase) {
    $target = Join-Path $Lower 'native-junction-target'
    $link = Join-Path $Mount 'native-lower-junction'
    if ($Phase -eq 'write') {
        [IO.File]::WriteAllText((Join-Path $Mount 'native-junction-target\value.txt'), 'upper override')
    }
    # The target text names the physical lower tree, not the OverlayFS mount.
    # Reading or following the lower junction must not reinterpret it.
    foreach ($path in @((Join-Path $Lower 'native-lower-junction'), $link)) {
        & $Probe '--link-control' 'raw-check' $path $target 'dir'
        if ($LASTEXITCODE -ne 0) { throw "Native junction data changed for $path ($LASTEXITCODE)" }
    }
    Assert-Content $Mount 'native-junction-target\value.txt' 'upper override'
    Assert-Content $Mount 'native-lower-junction\value.txt' 'native lower target'
    Assert-Content $Lower 'native-junction-target\value.txt' 'native lower target'
    if (Test-Path -LiteralPath (Join-Path $Upper 'native-lower-junction')) {
        throw 'Opening the native lower junction unexpectedly copied it up'
    }
    Write-Host "PASS native lower junction preserves raw target and follows host path / $Phase"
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
