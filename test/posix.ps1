# OverlayFS POSIX fixtures and assertions. The mount matrix supplies the test binaries and mount helpers.

function New-PosixSeed($Seed) {
    foreach ($phase in @('write', 'remount')) {
        $retry = Join-Path $seed "posix-lower-dir-retry-$Phase-left\source"
        $null = [IO.Directory]::CreateDirectory($retry)
        [IO.File]::WriteAllText((Join-Path $retry 'lower-child'), 'l')
        $partial = Join-Path $seed "posix-dir-copy-retry-$Phase-left\source\nested"
        $null = [IO.Directory]::CreateDirectory($partial)
        [IO.File]::WriteAllText((Join-Path $partial 'blocked'), 'l')
        $merged = Join-Path $seed "posix-dir-anchor-$Phase-merged-left\source"
        $null = [IO.Directory]::CreateDirectory($merged)
        [IO.File]::WriteAllText((Join-Path $merged 'lower-child'), 'l')
        foreach ($kind in @('file', 'directory')) {
            $shadow = Join-Path $seed "posix-lower-dir-shadow-$Phase-$kind\source"
            $null = [IO.Directory]::CreateDirectory($shadow)
            [IO.File]::WriteAllText((Join-Path $shadow 'lower-child'), 'l')
            foreach ($mode in @('no-replace', 'replace')) {
                $file = Join-Path $seed "posix-lower-file-shadow-$Phase-$kind-$mode"
                $null = [IO.Directory]::CreateDirectory($file)
                [IO.File]::WriteAllText((Join-Path $file 'source'), 'l')
            }
        }
        [IO.File]::WriteAllText((Join-Path $seed "legacy-readonly-delete-$Phase-shadow"), 'l')
        foreach ($layer in @('upper', 'lower')) {
            foreach ($layout in @('same', 'cross')) {
                $left = "posix-noreplace-$Phase-$layer-$layout"
                $right = if ($layout -eq 'cross') { "$left-right" } else { $left }
                $null = [IO.Directory]::CreateDirectory((Join-Path $seed $left))
                $null = [IO.Directory]::CreateDirectory((Join-Path $seed $right))
                [IO.File]::WriteAllText((Join-Path $seed "$left\source"), 's')
                [IO.File]::WriteAllText((Join-Path $seed "$right\occupied"), 'b')
            }
        }
        foreach ($failure in @('marker', 'read-only')) {
            $dir = Join-Path $seed "late-posix-$Phase-$failure"
            $null = [IO.Directory]::CreateDirectory($dir)
            [IO.File]::WriteAllText((Join-Path $dir 'source'), 'l')
        }
        foreach ($case in @('upper', 'lower', 'acl')) {
            $dir = Join-Path $seed "posix-preflight-$Phase-$case"
            $null = [IO.Directory]::CreateDirectory($dir)
            [IO.File]::WriteAllText((Join-Path $dir 'source'), 'l')
        }
        foreach ($sourceLayer in @('upper', 'lower')) {
            $dir = Join-Path $seed "posix-rollback-$Phase-$sourceLayer-left"
            $null = [IO.Directory]::CreateDirectory($dir)
            [IO.File]::WriteAllText((Join-Path $dir 'source'), 's')
        }
        [IO.File]::WriteAllText((Join-Path $seed "posix-link-$Phase-shadow"), 'covered')
        foreach ($kind in @('shadow', 'lower', 'lower-child', 'markers')) {
            $dir = Join-Path $seed "posix-directory-$Phase-$kind"
            $null = [IO.Directory]::CreateDirectory($dir)
            if ($kind -in @('lower-child', 'markers')) {
                [IO.File]::WriteAllText((Join-Path $dir 'child'), 'lower')
            }
        }
        foreach ($kind in @('upper', 'shadow', 'lower')) {
            if ($kind -ne 'upper') {
                [IO.File]::WriteAllText((Join-Path $seed "posix-probe-$Phase-$kind"), 'l')
            }
            foreach ($sourceLayer in @('upper', 'lower')) {
                Set-PosixCrossFixture $seed $Phase $sourceLayer $kind -Lower
                [IO.File]::WriteAllText((Join-Path $seed "posix-rename-$Phase-$sourceLayer-$kind-src"), 's')
                if ($kind -ne 'upper') {
                    [IO.File]::WriteAllText((Join-Path $seed "posix-rename-$Phase-$sourceLayer-$kind-dst"), 'l')
                }
            }
        }
    }
    foreach ($name in @('posix-unlink-shadow', 'posix-unlink-lower')) {
        [IO.File]::WriteAllBytes((Join-Path $seed $name), [byte[]]@(108))
    }
}

function New-PosixNtfsFixture($NtfsLower) {
    foreach ($phase in @('write', 'remount')) {
        $path = Join-Path $ntfsLower "legacy-readonly-delete-$Phase-lower"
        [IO.File]::WriteAllText($path, 'l')
        [IO.File]::SetAttributes($path, [IO.FileAttributes]::ReadOnly)
    }
    foreach ($phase in @('write', 'remount')) {
        foreach ($held in @('closed', 'live')) {
            $dir = Join-Path $ntfsLower "readonly-rename-$Phase-lower-$held"
            $null = [IO.Directory]::CreateDirectory($dir)
            $file = Join-Path $dir 'target'
            [IO.File]::WriteAllText($file, 't')
            [IO.File]::SetAttributes($file, [IO.FileAttributes]::ReadOnly)
        }
    }
}

function Test-NativePosixControl($Root, $WinfspTestExe, $CopyProbe) {
    $control = Join-Path $root 'native-posix-control'
    $null = [IO.Directory]::CreateDirectory($control)
    & (Join-Path $PSScriptRoot 'posix-official.ps1') -Mount $control -WorkDir $control -TestExe $winfspTestExe -Probe $copyProbe -Mode NTFS
}

function Test-PosixWhiteout($Mount, $Upper, $Lower, $Probe, $Label, $Phase) {
    if ($Phase -eq 'write') {
        & $Probe $Lower $Upper 'posix-whiteout' $Mount
        if ($LASTEXITCODE -ne 0) { throw "POSIX unlink whiteout probe failed: $LASTEXITCODE" }
    }
    $markers = Join-Path $Upper (([string][char]0xF03A) + 'whiteout' + [char]0xF02E)
    foreach ($name in @('posix-unlink-shadow', 'posix-unlink-lower')) {
        if ([IO.File]::Exists((Join-Path $Mount $name)) -or
            ![IO.File]::Exists((Join-Path $markers $name))) {
            throw "POSIX unlink whiteout did not hide $name"
        }
        Assert-Content $Lower $name 'l'
        Write-Host "PASS POSIX unlink whiteout / $Label / $Phase / $name"
    }
}

function Test-PosixBoundary($Mount, $Upper, $Probe, $Label, $Phase) {
    foreach ($mode in @('overlay', 'native')) {
        $parent = if ($mode -eq 'native') { $Upper } else { $Mount }
        $dir = Join-Path $parent "posix-$mode-$Phase"
        $null = [IO.Directory]::CreateDirectory($dir)
        & $Probe '--posix-boundary' $mode $dir
        if ($LASTEXITCODE -ne 0) { throw "POSIX unlink/rename $mode control failed: $LASTEXITCODE" }
        Remove-Item -LiteralPath $dir -Recurse -ErrorAction Stop
        Write-Host "PASS POSIX unlink/rename boundary / $Label / $Phase / $mode"
    }
}

function Test-PosixRemount($Mount, $Lower, $Label) {
    $dir = Join-Path $mount 'posix-directory-write-markers'
    if (![IO.Directory]::Exists($dir) -or [IO.File]::Exists((Join-Path $dir 'child'))) {
        throw 'Remount lost the recreated marked directory or exposed its hidden child'
    }
    Write-Host "PASS recreated POSIX marked directory after remount / $Label"
    foreach ($sourceLayer in @('upper', 'lower')) {
        $stem = "posix-rollback-write-$sourceLayer"
        if ([IO.File]::Exists((Join-Path $mount "$stem-left\source"))) {
            throw "POSIX retry remount exposed the old source: $stem"
        }
        $expected = if ($sourceLayer -eq 'upper') { 'u' } else { 's' }
        Assert-Content $mount "$stem-right\target" $expected
        Assert-Content $Lower "$stem-left\source" 's'
    }
    Write-Host "PASS POSIX backing rename retry after remount / $Label"
    foreach ($failure in @('marker', 'read-only')) {
        $stem = "late-posix-write-$failure"
        if ([IO.File]::Exists((Join-Path $mount "$stem\source"))) {
            throw "Late unlink retry remount exposed the lower source: $stem"
        }
        Assert-Content (Join-Path $Lower $stem) 'source' 'l'
    }
    Write-Host "PASS late POSIX unlink retry after remount / $Label"
}

function Set-PosixCrossFixture($Root, $Phase, $SourceLayer, $Kind, [switch] $Lower) {
    $stem = "posix-cross-$Phase-$SourceLayer-$Kind"
    $leaf = 'posix-rename-item'
    $entries = @(
        @{ Dir = "$stem-left"; Byte = $(if ($Lower) { 's' } elseif ($SourceLayer -eq 'upper') { 'a' }) }
        @{ Dir = "$stem-right"; Byte = $(if ($Lower -and $Kind -ne 'upper') { 'l' } elseif (!$Lower -and $Kind -ne 'lower') { 't' }) }
    )
    foreach ($entry in $entries) {
        if (!$entry.Byte) { continue }
        $dir = Join-Path $Root $entry.Dir
        $null = [IO.Directory]::CreateDirectory($dir)
        [IO.File]::WriteAllText((Join-Path $dir $leaf), $entry.Byte)
    }
}

function Test-PosixCrossRename($Mount, $Upper, $Lower, $Phase, $SourceLayer, $Kind) {
    $stem = "posix-cross-$Phase-$SourceLayer-$Kind"
    $leaf = 'posix-rename-item'
    $src = "$stem-left\$leaf"
    $dst = "$stem-right\$leaf"
    & $copyProbe '--posix-mounted-rename' $Kind $SourceLayer ([IO.Path]::Combine($Mount, $src)) ([IO.Path]::Combine($Mount, $dst))
    if ($LASTEXITCODE -ne 0) { throw "Cross-directory POSIX replace failed: $Phase / $SourceLayer / $Kind" }
    Assert-Content $Lower $src 's'
    if ($Kind -ne 'upper') { Assert-Content $Lower $dst 'l' }
    $whiteout = ([string][char]0xF03A) + 'whiteout' + [char]0xF02E
    $srcMarker = Join-Path $Upper "$stem-left\$whiteout\$leaf"
    $dstMarker = Join-Path $Upper "$stem-right\$whiteout\$leaf"
    if (![IO.File]::Exists($srcMarker) -or
        [IO.File]::Exists($dstMarker) -ne ($Kind -ne 'upper')) {
        throw "Cross-directory POSIX replace wrote a whiteout to the wrong parent: $stem"
    }
}

function Test-LowerOnlyCrossParentRename($Mount, $Upper, $Lower, $Label, $Phase) {
    $src = 'ordinary-cross-left\move.txt'
    $dst = 'ordinary-cross-right\move.txt'
    if ($Phase -eq 'write') {
        if ([IO.Directory]::Exists((Join-Path $Upper 'ordinary-cross-left')) -or
            [IO.Directory]::Exists((Join-Path $Upper 'ordinary-cross-right'))) {
            throw 'Ordinary cross-directory rename fixture already has an upper parent'
        }
        [IO.File]::Move((Join-Path $Mount $src), (Join-Path $Mount $dst))
    }
    if ([IO.File]::Exists((Join-Path $Mount $src)) -or [IO.File]::Exists((Join-Path $Lower $dst))) {
        throw 'Ordinary cross-directory rename did not isolate the source and destination'
    }
    Assert-Content $Mount $dst 'moved'
    Assert-Content $Lower $src 'moved'
    Assert-Content $Mount 'ordinary-cross-right\anchor.txt' 'anchor'
    Write-Host "PASS ordinary cross-directory rename with lower-only parents / $Label / $Phase"
}

function Test-PosixDirectoryCases($Mount, $Upper, $Lower, $Label, $Phase) {
    $native = Join-Path $Upper "posix-directory-native-$Phase"
    $null = [IO.Directory]::CreateDirectory($native)
    & $copyProbe '--posix-directory' $native 0
    if ($LASTEXITCODE -ne 0) { throw "Backing POSIX directory unlink control failed: $Label / $Phase" }
    Write-Host "PASS backing POSIX directory unlink / $Label / $Phase"
    $cases = [ordered]@{ 'upper' = 0; 'shadow' = 0; 'lower' = 0; 'lower-child' = 145; 'upper-child' = 145; 'markers' = 0 }
    foreach ($kind in $cases.Keys) {
        $name = "posix-directory-$Phase-$kind"
        $path = Join-Path $Mount $name
        if ($kind -in @('upper', 'shadow', 'upper-child')) {
            $dir = Join-Path $Upper $name
            $null = [IO.Directory]::CreateDirectory($dir)
            if ($kind -eq 'upper-child') { [IO.File]::WriteAllText((Join-Path $dir 'child'), 'upper') }
        }
        if ($kind -eq 'markers') { [IO.File]::Delete((Join-Path $path 'child')) }
        & $copyProbe '--posix-directory' $path $cases[$kind] 'isolate'
        if ($LASTEXITCODE -ne 0) { throw "POSIX directory unlink failed: $Label / $Phase / $kind" }
        if ($kind -eq 'lower-child') { Assert-Content $path 'child' 'lower' }
        if ($kind -eq 'upper-child') { Assert-Content $path 'child' 'upper' }
        if ($kind -eq 'markers') {
            if ([IO.File]::Exists((Join-Path $path 'child'))) { throw 'POSIX removal and recreation exposed a hidden child' }
            Assert-Content (Join-Path $Lower $name) 'child' 'lower'
        }
        if ($cases[$kind] -eq 0 -and $kind -ne 'upper') {
            $whiteout = ([string][char]0xF03A) + 'whiteout' + [char]0xF02E
            if (![IO.Directory]::Exists((Join-Path $Lower $name)) -or
                ![IO.File]::Exists((Join-Path (Join-Path $Upper $whiteout) $name))) {
                throw "POSIX directory unlink must retain the lower directory and its whiteout: $name"
            }
        }
        Write-Host "PASS mounted POSIX directory unlink / $Label / $Phase / $kind"
    }
}

function Test-PosixLinkCases($Mount, $Upper, $Lower, $Label, $Phase) {
    $targetName = "posix-link-target-$Phase"
    $target = Join-Path $Mount $targetName
    $outside = Join-Path $root "posix-link-outside-$Label-$Phase"
    $null = [IO.Directory]::CreateDirectory($target)
    $null = [IO.Directory]::CreateDirectory($outside)
    [IO.File]::WriteAllText((Join-Path $target 'value.txt'), 'relative target')
    [IO.File]::WriteAllText((Join-Path $outside 'value.txt'), 'junction target')
    foreach ($kind in @('shadow', 'dir', 'junction', 'lower-file', 'lower-dir')) {
        $name = "posix-link-$Phase-$kind"
        $path = Join-Path $Mount $name
        $isDir = $kind -in @('dir', 'junction', 'lower-dir')
        $type = if ($isDir) { 'dir' } else { 'file' }
        if ($kind -eq 'shadow') {
            & $copyProbe '--link-control' 'create' (Join-Path $Upper $name) "$targetName\value.txt" 'file'
        } elseif ($kind -eq 'dir') {
            & $copyProbe '--link-control' 'create' $path $targetName 'dir'
        } elseif ($kind -eq 'junction') {
            $null = [IO.Directory]::CreateDirectory($path)
            & $copyProbe '--link-control' 'raw-set' $path $outside 'dir'
        }
        if ($kind -notlike 'lower-*' -and $LASTEXITCODE -ne 0) { throw "POSIX link setup failed: $kind" }
        $expected = switch ($kind) {
            'junction' { 'junction target' }
            { $_ -like 'lower-*' } { Assert-Content $Lower 'link-target\value.txt' 'lower'; [IO.File]::ReadAllText((Join-Path $Mount 'link-target\value.txt')) }
            default { 'relative target' }
        }
        $livePath = if ($isDir) { Join-Path $path 'value.txt' } else { $path }
        Assert-Content ([IO.Path]::GetDirectoryName($livePath)) ([IO.Path]::GetFileName($livePath)) $expected
        & $copyProbe '--posix-link' $type $path
        if ($LASTEXITCODE -ne 0) { throw "POSIX reparse unlink failed: $Label / $Phase / $kind" }
        Assert-Content $target 'value.txt' 'relative target'
        Assert-Content $outside 'value.txt' 'junction target'
        Assert-Content $Lower 'link-target\value.txt' 'lower'
        if ($kind -eq 'shadow') { Assert-Content $Lower $name 'covered' }
        if ($kind -like 'lower-*' -and !(Get-Item -LiteralPath (Join-Path $Lower $name) -Force).LinkTarget) {
            throw "POSIX unlink removed the lower link itself: $name"
        }
        Write-Host "PASS POSIX reparse unlink / $Label / $Phase / $kind"
    }
}

function Test-ReadonlyRenameCases($Mount, $Upper, $Lower, $Label, $Phase) {
    foreach ($held in @('closed', 'live')) {
        foreach ($mode in @('native', 'overlay')) {
            $rootPath = if ($mode -eq 'native') { $Upper } else { $Mount }
            $dir = Join-Path $rootPath "readonly-rename-$Phase-$mode-$held"
            $null = [IO.Directory]::CreateDirectory($dir)
            & $copyProbe '--readonly-rename' $held 'upper' $dir
            if ($LASTEXITCODE -ne 0) { throw "Read-only replace failed: $Label / $Phase / $mode / $held" }
            Write-Host "PASS read-only replace / $Label / $Phase / $mode / $held"
        }
        if ($Label -eq 'ntfs-ntfs') {
            $name = "readonly-rename-$Phase-lower-$held"
            $dir = Join-Path $Mount $name
            & $copyProbe '--readonly-rename' $held 'lower' $dir
            if ($LASTEXITCODE -ne 0) { throw "Read-only lower replace failed: $Phase / $held" }
            Assert-Content (Join-Path $Lower $name) 'target' 't'
            if (!([IO.File]::GetAttributes((Join-Path (Join-Path $Lower $name) 'target')) -band [IO.FileAttributes]::ReadOnly)) {
                throw 'Replacing the read-only lower target changed its attributes'
            }
            Write-Host "PASS read-only replace / $Label / $Phase / lower / $held"
        }
    }
}

function Test-PosixRenameRollback($Mount, $Upper, $Lower, $Label, $Phase) {
    $whiteout = ([string][char]0xF03A) + 'whiteout' + [char]0xF02E
    foreach ($sourceLayer in @('upper', 'lower')) {
        $stem = "posix-rollback-$Phase-$sourceLayer"
        $src = "$stem-left\source"
        $dst = "$stem-right\target"
        if ($sourceLayer -eq 'upper') {
            $null = [IO.Directory]::CreateDirectory((Join-Path $Upper "$stem-left"))
            [IO.File]::WriteAllText((Join-Path $Upper $src), 'u')
        }
        $null = [IO.Directory]::CreateDirectory((Join-Path $Upper "$stem-right"))
        $backing = Join-Path $Upper $dst
        [IO.File]::WriteAllText($backing, 't')
        $marker = Join-Path $Upper "$stem-left\$whiteout\source"
        & $copyProbe '--posix-rename-rollback' $sourceLayer (Join-Path $Mount $src) (Join-Path $Mount $dst) $backing $marker
        if ($LASTEXITCODE -ne 0) { throw "POSIX backing rename rollback failed: $Label / $Phase / $sourceLayer" }
        Assert-Content $Lower $src 's'
        Write-Host "PASS POSIX backing rename rollback / $Label / $Phase / $sourceLayer"
    }
}

function Test-PosixWhiteoutPreflight($Mount, $Upper, $Lower, $Label, $Phase) {
    $whiteout = ([string][char]0xF03A) + 'whiteout' + [char]0xF02E
    foreach ($case in @('upper', 'lower', 'acl')) {
        $stem = "posix-preflight-$Phase-$case"
        $path = Join-Path $Mount "$stem\source"
        $dir = Join-Path $Upper $stem
        $null = [IO.Directory]::CreateDirectory($dir)
        if ($case -ne 'lower') { [IO.File]::WriteAllText((Join-Path $dir 'source'), 'u') }
        $storage = Join-Path $dir $whiteout
        if ($case -eq 'acl') {
            $null = [IO.Directory]::CreateDirectory($storage)
            & $copyProbe '--whiteout-preflight' 'upper' 'acl' $path $storage
            if ($LASTEXITCODE -ne 0) { throw "POSIX whiteout ACL preflight failed: $Label / $Phase" }
            if ([IO.File]::Exists((Join-Path $storage 'source'))) { throw 'Denied marker creation left a marker' }
        } else {
            & $copyProbe '--whiteout-preflight' $case 'blocked' $path $storage
            if ($LASTEXITCODE -ne 0) { throw "POSIX whiteout preflight failed: $Label / $Phase / $case" }
        }
        Assert-Content (Join-Path $Lower $stem) 'source' 'l'
        Write-Host "PASS POSIX whiteout preflight / $Label / $Phase / $case"
    }
}

function Test-LegacyReadonlyDelete($Mount, $Upper, $Lower, $Label, $Phase) {
    $name = "legacy-readonly-delete-$Phase-shadow"
    $path = Join-Path $Upper $name
    [IO.File]::WriteAllText($path, 'r')
    [IO.File]::SetAttributes($path, [IO.FileAttributes]::ReadOnly)
    & $copyProbe '--legacy-readonly-delete' 'shadow' (Join-Path $Mount $name)
    if ($LASTEXITCODE -ne 0) { throw "Legacy read-only deletion failed: $Label / $Phase / shadow" }
    Assert-Content $Lower $name 'l'
    Write-Host "PASS legacy read-only delete / $Label / $Phase / shadow"

    if ($Label -eq 'ntfs-ntfs') {
        $name = "legacy-readonly-delete-$Phase-lower"
        & $copyProbe '--legacy-readonly-delete' 'lower' (Join-Path $Mount $name)
        if ($LASTEXITCODE -ne 0) { throw "Legacy read-only deletion failed: $Label / $Phase / lower" }
        Assert-Content $Lower $name 'l'
        if (!([IO.File]::GetAttributes((Join-Path $Lower $name)) -band [IO.FileAttributes]::ReadOnly)) {
            throw "Legacy delete changed the read-only lower object: $name"
        }
        Write-Host "PASS legacy read-only delete / $Label / $Phase / lower"
    }
}

function Test-LatePosixUnlink($Mount, $Upper, $Lower, $Label, $Phase) {
    $whiteout = ([string][char]0xF03A) + 'whiteout' + [char]0xF02E
    foreach ($failure in @('marker', 'read-only')) {
        $stem = "late-posix-$Phase-$failure"
        $upperDir = Join-Path $Upper $stem
        $null = [IO.Directory]::CreateDirectory($upperDir)
        $backing = Join-Path $upperDir 'source'
        [IO.File]::WriteAllText($backing, 'u')
        & $copyProbe '--late-posix-unlink' $failure (Join-Path $Mount "$stem\source") $backing (Join-Path $upperDir $whiteout)
        if ($LASTEXITCODE -ne 0) { throw "Late POSIX unlink rollback failed: $Label / $Phase / $failure" }
        Assert-Content (Join-Path $Lower $stem) 'source' 'l'
        Write-Host "PASS late POSIX unlink rollback / $Label / $Phase / $failure"
    }
}

function Test-PosixNoReplace($Mount, $Upper, $Lower, $Label, $Phase) {
    $whiteout = ([string][char]0xF03A) + 'whiteout' + [char]0xF02E
    foreach ($layer in @('upper', 'lower')) {
        foreach ($layout in @('same', 'cross')) {
            $left = "posix-noreplace-$Phase-$layer-$layout"
            $right = if ($layout -eq 'cross') { "$left-right" } else { $left }
            if ($layer -eq 'upper') {
                $dir = Join-Path $Upper $left
                $null = [IO.Directory]::CreateDirectory($dir)
                [IO.File]::WriteAllText((Join-Path $dir 'source'), 'u')
            }
            $marker = Join-Path $Upper "$left\$whiteout\source"
            & $copyProbe '--posix-no-replace' $layer (Join-Path $Mount "$left\source") (Join-Path $Mount "$right\occupied") (Join-Path $Mount "$right\new") $marker
            if ($LASTEXITCODE -ne 0) { throw "POSIX no-replace failed: $Label / $Phase / $layer / $layout" }
            Assert-Content $Lower "$left\source" 's'
            Assert-Content $Lower "$right\occupied" 'b'
            Write-Host "PASS POSIX no-replace / $Label / $Phase / $layer / $layout"
        }
    }
}

function Test-PosixRenameAnchor($Mount, $Upper, $Label, $Phase) {
    $left = "posix-anchor-$Phase-left"
    $right = "posix-anchor-$Phase-right"
    $null = [IO.Directory]::CreateDirectory((Join-Path $Upper $left))
    $null = [IO.Directory]::CreateDirectory((Join-Path $Upper $right))
    $src = "$left\source"
    $dst = "$left\dest"
    $backingSrc = Join-Path $Upper $src
    [IO.File]::WriteAllText($backingSrc, 'a')
    & $copyProbe '--posix-rename-anchor' ([IO.Path]::Combine($Mount, $src)) ([IO.Path]::Combine($Mount, $dst)) $backingSrc (Join-Path $Upper "$right\relocated") (Join-Path $Upper $dst) (Join-Path $Upper "$right\dest")
    if ($LASTEXITCODE -ne 0) { throw "POSIX rename destination anchor failed: $Label / $Phase" }
    Write-Host "PASS POSIX rename destination anchor / $Label / $Phase"
}

function Test-PosixDirectoryRenameAnchor($Mount, $Upper, $Lower, $Label, $Phase) {
    foreach ($kind in @('upper', 'merged')) {
        $left = "posix-dir-anchor-$Phase-$kind-left"
        $right = "posix-dir-anchor-$Phase-$kind-right"
        $src = "$left\source"
        $dst = "$left\dest"
        $backingSrc = Join-Path $Upper $src
        $null = [IO.Directory]::CreateDirectory($backingSrc)
        $null = [IO.Directory]::CreateDirectory((Join-Path $Upper $right))
        [IO.File]::WriteAllText((Join-Path $backingSrc 'child'), 'a')
        & $copyProbe '--posix-directory-rename-anchor' ([IO.Path]::Combine($Mount, $src)) ([IO.Path]::Combine($Mount, $dst)) $backingSrc (Join-Path $Upper "$right\relocated") (Join-Path $Upper $dst) (Join-Path $Upper "$right\dest") $kind
        if ($LASTEXITCODE -ne 0) { throw "POSIX directory rename destination anchor failed: $Label / $Phase / $kind" }
        Assert-Content $Mount "$dst\child" 'a'
        if ($kind -eq 'merged') {
            Assert-Content $Mount "$dst\lower-child" 'l'
            Assert-Content $Lower "$src\lower-child" 'l'
            if ([IO.Directory]::Exists((Join-Path $Mount $src))) { throw "Merged rename exposed old source: $src" }
        }
        Write-Host "PASS POSIX directory rename destination anchor / $Label / $Phase / $kind"
    }
}

function Test-PosixLowerDirectoryShadow($Mount, $Upper, $Lower, $Label, $Phase) {
    $failed = @()
    foreach ($kind in @('file', 'directory')) {
        $stem = "posix-lower-dir-shadow-$Phase-$kind"
        $null = [IO.Directory]::CreateDirectory((Join-Path $Upper $stem))
        $src = "$stem\source"
        $dst = "$stem\dest"
        & $copyProbe '--posix-lower-shadow' ([IO.Path]::Combine($Mount, $src)) ([IO.Path]::Combine($Mount, $dst)) (Join-Path $Upper $src) (Join-Path $Upper $dst) 'directory' $kind 'no-replace'
        if ($LASTEXITCODE -ne 0) { $failed += $kind; continue }
        Assert-Content $Mount "$dst\lower-child" 'l'
        Assert-Content $Lower "$src\lower-child" 'l'
        if ([IO.Directory]::Exists((Join-Path $Mount $src))) { throw "POSIX rename exposed old lower directory: $src" }
        Write-Host "PASS POSIX lower directory shadow / $Label / $Phase / $kind"
    }
    if ($failed.Count) { throw "POSIX lower directory shadow failed: $Label / $Phase / $failed" }
}

function Test-PosixLowerFileShadow($Mount, $Upper, $Lower, $Label, $Phase) {
    $failed = @()
    foreach ($kind in @('file', 'directory')) {
        foreach ($mode in @('no-replace', 'replace')) {
            $stem = "posix-lower-file-shadow-$Phase-$kind-$mode"
            $null = [IO.Directory]::CreateDirectory((Join-Path $Upper $stem))
            $src = "$stem\source"
            $dst = "$stem\dest"
            $backingDst = Join-Path $Upper $dst
            if ($mode -eq 'replace') { [IO.File]::WriteAllText($backingDst, 't') }
            & $copyProbe '--posix-lower-shadow' ([IO.Path]::Combine($Mount, $src)) ([IO.Path]::Combine($Mount, $dst)) (Join-Path $Upper $src) $backingDst 'file' $kind $mode
            if ($LASTEXITCODE -ne 0) { $failed += "$kind/$mode"; continue }
            Assert-Content $Mount $dst 'l'
            Assert-Content $Lower $src 'l'
            if ([IO.File]::Exists((Join-Path $Mount $src))) { throw "POSIX rename exposed old lower file: $src" }
            Write-Host "PASS POSIX lower file shadow / $Label / $Phase / $kind / $mode"
        }
    }
    if ($failed.Count) { throw "POSIX lower file shadow failed: $Label / $Phase / $failed" }
}

function Test-PosixLowerDirectoryRetry($Mount, $Upper, $Lower, $Label, $Phase) {
    $left = "posix-lower-dir-retry-$Phase-left"
    $right = "posix-lower-dir-retry-$Phase-right"
    $src = "$left\source"
    $dst = "$right\dest"
    $whiteout = ([string][char]0xF03A) + 'whiteout' + [char]0xF02E
    $null = [IO.Directory]::CreateDirectory((Join-Path $Upper $left))
    $null = [IO.Directory]::CreateDirectory((Join-Path $Upper $right))
    & $copyProbe '--posix-lower-dir-retry' ([IO.Path]::Combine($Mount, $src)) ([IO.Path]::Combine($Mount, $dst)) (Join-Path $Upper "$left\$whiteout") (Join-Path $Upper "$src\lower-child") (Join-Path $Upper $dst)
    if ($LASTEXITCODE -ne 0) { throw "POSIX lower directory retry failed: $Label / $Phase" }
    Assert-Content $Mount "$dst\lower-child" 'l'
    Assert-Content $Lower "$src\lower-child" 'l'
    if ([IO.Directory]::Exists((Join-Path $Mount $src))) { throw "POSIX retry exposed old lower directory: $src" }
    Write-Host "PASS POSIX lower directory retry / $Label / $Phase"
}

function Test-PosixLowerDirectoryCopyRetry($Mount, $Upper, $Lower, $Label, $Phase) {
    $left = "posix-dir-copy-retry-$Phase-left"
    $right = "posix-dir-copy-retry-$Phase-right"
    $src = "$left\source"
    $dst = "$right\dest"
    $whiteout = ([string][char]0xF03A) + 'whiteout' + [char]0xF02E
    $lowerFile = "$src\nested\blocked"
    $null = [IO.Directory]::CreateDirectory((Join-Path $Upper $left))
    $null = [IO.Directory]::CreateDirectory((Join-Path $Upper $right))
    & $copyProbe '--posix-lower-dir-copy-retry' ([IO.Path]::Combine($Mount, $src)) ([IO.Path]::Combine($Mount, $dst)) (Join-Path $Lower $lowerFile) (Join-Path $Upper "$src\nested") (Join-Path $Upper $dst) (Join-Path $Upper "$left\$whiteout\source")
    if ($LASTEXITCODE -ne 0) { throw "POSIX partial directory copy retry failed: $Label / $Phase" }
    Assert-Content $Mount "$dst\nested\blocked" 'l'
    Assert-Content $Lower $lowerFile 'l'
    if ([IO.Directory]::Exists((Join-Path $Mount $src))) { throw "POSIX copy retry exposed old lower directory: $src" }
    Write-Host "PASS POSIX partial directory copy retry / $Label / $Phase"
}

function Test-PosixMappedDirectoryRename($Mount, $Upper, $Label, $Phase) {
    if ($Phase -eq 'write') {
        $nativeSrc = Join-Path $Upper 'native-mapped-ads\source'
        $nativeDst = Join-Path $Upper 'native-mapped-ads\dest'
        $null = [IO.Directory]::CreateDirectory((Join-Path $nativeSrc 'nested'))
        [IO.File]::WriteAllText((Join-Path $nativeSrc 'nested\child'), 'host')
        Write-Host "Native classic mapped ADS control / $Label"
        & $copyProbe '--native-mapped-ads-rename' $nativeSrc $nativeDst
        if ($LASTEXITCODE -ne 0) { throw "Native mapped ADS control failed: $Label" }
    }
    $stem = "posix-mapped-ads-$Phase"
    $src = "$stem\source"
    $dst = "$stem\dest"
    $null = [IO.Directory]::CreateDirectory((Join-Path $Upper "$src\nested"))
    [IO.File]::WriteAllText((Join-Path $Upper "$src\nested\child"), 'host')
    $mode = if ($Label -eq 'dwarfs-memfs-live') { 'live' } else { 'retry' }
    & $copyProbe '--posix-mapped-ads-rename' ([IO.Path]::Combine($Mount, $src)) ([IO.Path]::Combine($Mount, $dst)) $mode
    if ($LASTEXITCODE -ne 0) { throw "POSIX mapped ADS directory rename failed: $Label / $Phase / $mode" }
    Assert-Content $Mount "$dst\nested\child" 'host'
    Write-Host "PASS POSIX mapped ADS directory rename and writeback / $Label / $Phase / $mode"
}

function Test-PosixLiveMount($Mount, $MountPoint, $Upper, $Lower, $Label, $Phase) {
    $cases = @('upper', 'shadow', 'lower')
    foreach ($kind in $cases) {
        $name = "posix-probe-$Phase-$kind"
        foreach ($sourceLayer in @('upper', 'lower')) {
            Set-PosixCrossFixture $Upper $Phase $sourceLayer $kind
        }
        if ($kind -ne 'lower') { [IO.File]::WriteAllText((Join-Path $Upper $name), 'u') }
        [IO.File]::WriteAllText((Join-Path $Upper "posix-rename-$Phase-upper-$kind-src"), 'a')
        if ($kind -ne 'lower') {
            foreach ($sourceLayer in @('upper', 'lower')) {
                [IO.File]::WriteAllText((Join-Path $Upper "posix-rename-$Phase-$sourceLayer-$kind-dst"), 't')
            }
        }
    }
    # O: is not visible to the PowerShell provider until the mount is ready.
    $ready = [IO.Path]::Combine($Mount, 'config.txt')
    $server = Start-Filesystem $overlayExe @('-l', $Lower, '-u', $Upper, '-m', $MountPoint, '--posix')
    try {
        Wait-Path $ready $server
        foreach ($kind in $cases) {
            $name = "posix-probe-$Phase-$kind"
            & $copyProbe '--posix-mounted-unlink' $kind ([IO.Path]::Combine($Mount, $name))
            if ($LASTEXITCODE -ne 0) { throw "Mounted POSIX unlink failed: $Label / $Phase / $kind" }
            Assert-Content $Upper $name 'n'
            if ($kind -ne 'upper') { Assert-Content $Lower $name 'l' }
            Write-Host "PASS live mounted POSIX unlink / $Label / $Phase / $kind"

            foreach ($sourceLayer in @('upper', 'lower')) {
                $src = "posix-rename-$Phase-$sourceLayer-$kind-src"
                $dst = "posix-rename-$Phase-$sourceLayer-$kind-dst"
                if ([IO.File]::Exists((Join-Path $Upper $src)) -ne ($sourceLayer -eq 'upper')) {
                    throw "Unexpected source placement before POSIX rename: $src"
                }
                & $copyProbe '--posix-mounted-rename' $kind $sourceLayer ([IO.Path]::Combine($Mount, $src)) ([IO.Path]::Combine($Mount, $dst))
                if ($LASTEXITCODE -ne 0) { throw "Mounted POSIX replace failed: $Label / $Phase / $sourceLayer / $kind" }
                Assert-Content $Lower $src 's'
                if ($kind -ne 'upper') { Assert-Content $Lower $dst 'l' }
                Write-Host "PASS live mounted POSIX replace / $Label / $Phase / $sourceLayer / $kind"
                Test-PosixCrossRename $Mount $Upper $Lower $Phase $sourceLayer $kind
                Write-Host "PASS cross-directory POSIX replace / $Label / $Phase / $sourceLayer / $kind"
            }
        }
        Test-LegacyReadonlyDelete $Mount $Upper $Lower $Label $Phase
        Test-PosixWhiteoutPreflight $Mount $Upper $Lower $Label $Phase
        Test-LatePosixUnlink $Mount $Upper $Lower $Label $Phase
        Test-PosixRenameRollback $Mount $Upper $Lower $Label $Phase
        Test-PosixNoReplace $Mount $Upper $Lower $Label $Phase
        Test-PosixRenameAnchor $Mount $Upper $Label $Phase
        Test-PosixDirectoryRenameAnchor $Mount $Upper $Lower $Label $Phase
        Test-PosixLowerDirectoryShadow $Mount $Upper $Lower $Label $Phase
        Test-PosixLowerFileShadow $Mount $Upper $Lower $Label $Phase
        Test-PosixLowerDirectoryRetry $Mount $Upper $Lower $Label $Phase
        Test-PosixLowerDirectoryCopyRetry $Mount $Upper $Lower $Label $Phase
        Test-PosixMappedDirectoryRename $Mount $Upper $Label $Phase
        Test-ReadonlyRenameCases $Mount $Upper $Lower $Label $Phase
        Test-PosixDirectoryCases $Mount $Upper $Lower $Label $Phase
        Test-PosixLinkCases $Mount $Upper $Lower $Label $Phase
        foreach ($mode in @('native', 'overlay')) {
            $parent = if ($mode -eq 'native') { $Upper } else { $Mount }
            foreach ($hostKind in @('file', 'directory')) {
                $path = Join-Path $parent "posix-ads-$Phase-$mode-$hostKind"
                & $copyProbe '--posix-ads' $mode $hostKind $path
                if ($LASTEXITCODE -ne 0) { throw "POSIX ADS boundary failed: $Label / $Phase / $mode / $hostKind" }
                Write-Host "PASS POSIX ADS boundary / $Label / $Phase / $mode / $hostKind"
            }
        }
        if ($Phase -eq 'remount') {
            $work = Join-Path $root "$Label-official-posix"
            $null = [IO.Directory]::CreateDirectory($work)
            & (Join-Path $PSScriptRoot 'posix-official.ps1') -Mount $Mount -WorkDir $work -TestExe $winfspTestExe -Probe $copyProbe -Mode Overlay
        }
    } finally {
        Stop-Filesystem $server
        Wait-Path $ready $null -Unmounted
    }
}
