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

function Test-LateLowerDirectoryRename($Mount, $Lower, $Upper, $CopyProbe, $Label, $Phase) {
    if ($phase -eq 'write') {
        $lateSrc = Join-Path $Upper 'rename-late-source'
        $null = [IO.Directory]::CreateDirectory($lateSrc)
        [IO.File]::WriteAllText((Join-Path $lateSrc 'from-upper.txt'), 'upper source')
        & $copyProbe $Lower $Upper 'rename-late-lower-directory'
        if ($LASTEXITCODE -ne 0) { throw "Rename did not reject a late lower target or retry with its whiteout: $LASTEXITCODE" }
    }
    $lateNames = @(Get-ChildItem -LiteralPath (Join-Path $mount 'rename-late-target') -Force -Name)
    if ($lateNames.Count -ne 1 -or $lateNames[0] -cne 'from-upper.txt') {
        throw "Directory rename exposed a lower child: $($lateNames -join ', ')"
    }
    Assert-Content $mount 'rename-late-target\from-upper.txt' 'upper source'
    Assert-Content $Lower 'rename-late-target\from-lower.txt' 'lower destination'
    Write-Host "PASS late lower directory collision rejected and opaque target preserved / $Label / $phase"
}

function Test-RetainedDirectoryRename($Mount, $Lower, $Probe, $Phase, $Label, [int] $ExpectedParentStatus) {
    $cases = if ($Lower) { @('upper', 'merged', 'upper-parent', 'merged-parent') }
             else { @('native', 'native-parent') }
    foreach ($kind in $cases) {
        $nested = $kind.EndsWith('-parent')
        $leaf = "retained-dir-$Phase-$kind"
        $from = Join-Path $Mount $leaf
        $to = Join-Path $Mount "$leaf-moved"
        $fromChild = if ($nested) { Join-Path $from 'child' } else { $from }
        $toChild = if ($nested) { Join-Path $to 'child' } else { $to }
        if (!$kind.StartsWith('merged')) {
            $null = [IO.Directory]::CreateDirectory($fromChild)
            [IO.File]::WriteAllText((Join-Path $fromChild 'first.txt'), 'first')
        }
        [IO.File]::WriteAllText((Join-Path $fromChild 'second.txt'), 'second')
        $layout = if ($nested) { 'parent' } else { 'self' }
        & $Probe '--retained-directory-rename' $from $to $layout | Out-Host
        $status = $LASTEXITCODE
        if (($status -ne 0) -and (!$nested -or $status -ne 50)) {
            throw "Retained directory rename failed / $Label / $Phase / $kind ($status)"
        }
        if ($nested -and $PSBoundParameters.ContainsKey('ExpectedParentStatus') -and
            $status -ne $ExpectedParentStatus) {
            throw "Parent rename with retained child handle differs from native NTFS / $Label / $Phase / $kind"
        }
        if ($kind.StartsWith('merged')) {
            $original = Join-Path $Lower $leaf
            if ($nested) { $original = Join-Path $original 'child' }
            Assert-Content $original 'first.txt' 'first'
        }
        if ($status -eq 50) {
            Write-Host "PASS parent rename leaves the tree unchanged while busy and succeeds after release / $Label / $Phase / $kind"
        } else {
            Write-Host "PASS restarted enumeration follows the directory handle, not the reused name / $Label / $Phase / $kind"
            Assert-Content $toChild 'arrived.txt' 'moved-child'
            Assert-Content $toChild 'root-relative.txt' 'new-child'
            Assert-Content $toChild 'root-renamed.txt' 'relocated-child'
            foreach ($name in @('arrived.txt', 'root-relative.txt', 'root-renamed.txt', 'incoming.tmp')) {
                if (Test-Path -LiteralPath (Join-Path $fromChild $name)) {
                    throw "Handle-relative write reached the reused pathname / $Label / $Phase / $kind"
                }
            }
            Write-Host "PASS handle-relative child read, write and create stay in the moved directory / $Label / $Phase / $kind"
            Write-Host "PASS native rename directed by the retained destination handle lands in the moved directory / $Label / $Phase / $kind"
            if ($nested) { Write-Host "PASS child directory handle stays usable across an ancestor rename / $Label / $Phase / $kind" }
        }
        if ($nested -and !$Lower) { return $status }
    }
}
