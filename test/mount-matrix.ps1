[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $OverlayPath,
    [Parameter(Mandatory)] [string] $CopyProbePath,
    [switch] $Posix,
    [switch] $Benchmark,
    [string] $WinFspVersion = $env:WINFSP_VER,
    [string] $WinFspArchive = $env:WINFSP_TESTS_NAME,
    [string] $WinFspSha256 = $env:WINFSP_TESTS_SHA256,
    [string] $DwarfsVersion = $env:DWARFS_VER,
    [string] $DwarfsArchive = $env:DWARFS_NAME,
    [string] $DwarfsSha256 = $env:DWARFS_SHA256
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'overlayfs.ps1')
if (!$WinFspVersion -or !$WinFspArchive -or !$WinFspSha256 -or
    !$DwarfsVersion -or !$DwarfsArchive -or !$DwarfsSha256) {
    throw 'The pinned WinFsp test and DwarFS release inputs are required'
}
$overlayExe = (Resolve-Path -LiteralPath $OverlayPath).Path
$copyProbe = (Resolve-Path -LiteralPath $CopyProbePath).Path
$root = Join-Path $env:RUNNER_TEMP ("overlay matrix " + [guid]::NewGuid())
$sdk = Join-Path ([Environment]::GetEnvironmentVariable('ProgramFiles(x86)')) 'WinFsp'
$bin = Join-Path $sdk 'bin'
$seed = Join-Path $root 'seed'
$null = [IO.Directory]::CreateDirectory($seed)

function Get-PinnedFile([string] $Url, [string] $Path, [string] $Sha256) {
    Invoke-WebRequest -Uri $Url -OutFile $Path
    if ((Get-FileHash -LiteralPath $Path -Algorithm SHA256).Hash -ne $Sha256) {
        throw "SHA256 mismatch: $Url"
    }
}

function Start-Filesystem([string] $Exe, [string[]] $Arguments) {
    $info = [Diagnostics.ProcessStartInfo]::new($Exe)
    $info.UseShellExecute = $false
    $info.WorkingDirectory = $root
    foreach ($argument in $Arguments) { $info.ArgumentList.Add($argument) }
    [Diagnostics.Process]::Start($info)
}

function Wait-Path([string] $Path, $Process, [switch] $Unmounted) {
    $deadline = (Get-Date).AddSeconds(15)
    while ([IO.File]::Exists($Path) -eq $Unmounted.IsPresent) {
        if (!$Unmounted -and $Process.HasExited) { throw "Mount process exited $($Process.ExitCode): $Path" }
        if ((Get-Date) -ge $deadline) { throw "Mount state did not change: $Path (unmount=$Unmounted)" }
        Start-Sleep -Milliseconds 150
    }
}

function Stop-Filesystem($Process) {
    if (!$Process) { return }
    try {
        if (!$Process.HasExited) {
            $Process.Kill($true)
            if (!$Process.WaitForExit(5000)) { throw 'Filesystem process did not exit' }
        }
    } finally {
        $Process.Dispose()
    }
}

function Invoke-Memfs([string] $Name, [scriptblock] $Body) {
    $upper = Join-Path $root $Name
    $ready = Join-Path $upper '.ready'
    # Match WinAppImg's --write-memory launcher settings.
    $server = Start-Filesystem (Join-Path $bin 'memfs-x64.exe') @('-i', '-n', '65536', '-s', '268435456', '-m', $Name)
    try {
        $deadline = (Get-Date).AddSeconds(15)
        while (![IO.Directory]::Exists($upper)) {
            if ($server.HasExited -or (Get-Date) -ge $deadline) { throw "MemFS mount failed: $Name" }
            Start-Sleep -Milliseconds 150
        }
        [IO.File]::WriteAllText($ready, 'ready')
        & $Body $upper
    } finally {
        Stop-Filesystem $server
    }
    Wait-Path $ready $null -Unmounted
}

function Assert-NativeEa([string] $Mode, [string] $Path) {
    & $copyProbe '--native-ea' $Mode $Path
    if ($LASTEXITCODE -ne 0) { throw "Backing EA $Mode failed: $Path ($LASTEXITCODE)" }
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

function Invoke-LayerCase([string] $Lower, [string] $Upper, [string] $Label,
                          [switch] $FreshOnly, [switch] $DeniedOnly, [switch] $NtfsFixtures) {
    $phases = if ($DeniedOnly) { @('denied') } elseif ($FreshOnly) { @('fresh') } else { @('write', 'remount') }
    $errors = [Collections.Generic.List[string]]::new()
    foreach ($phase in $phases) {
        # Exercise normal file operations through a real directory mount.
        # Remount the same upper on O: for tests that assume a volume root.
        $drive = $phase -eq 'remount'
        $mountPoint = "$Label-mount"
        $mount = Join-Path $root $mountPoint
        if ($drive) {
            $mountPoint = 'O:'
            $mount = 'O:\'
            if ([IO.DriveInfo]::GetDrives().Name -contains $mount) { throw 'Test drive O: is already occupied' }
        }
        $visible = [IO.Path]::Combine($mount, 'config.txt')
        $cacheTimeoutMs = 1000
        $overlay = Start-Filesystem $overlayExe @('-l', $Lower, '-u', $Upper, '-m', $mountPoint, '-i', [string]$cacheTimeoutMs)
        try {
            Wait-Path $visible $overlay
            if ($Posix -and $phase -eq 'remount') {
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
            Test-OverlayState $mount $Upper $Lower $phase
            if ($Label -eq 'ntfs-ntfs') {
                $eaMount = Join-Path $mount 'ea-mounted.bin'
                if ($phase -eq 'write') {
                    Assert-NativeEa 'check' $eaMount
                    if ([IO.File]::Exists((Join-Path $Upper 'ea-mounted.bin'))) {
                        throw 'Querying lower EA triggered copy-up'
                    }
                    Assert-NativeEa 'update' $eaMount
                    Assert-Content $mount 'ea-mounted.bin' 'lower'
                    [IO.File]::AppendAllText($eaMount, ' upper')
                }
                Assert-NativeEa 'updated' $eaMount
                Assert-Content $mount 'ea-mounted.bin' 'lower upper'
                Assert-Content $Lower 'ea-mounted.bin' 'lower'
                Assert-NativeEa 'check' (Join-Path $Lower 'ea-mounted.bin')
                Assert-NativeEa 'updated' (Join-Path $Upper 'ea-mounted.bin')
                Write-Host "PASS NTFS EA stays intact across mounted copy-up / $phase"
            } elseif ($Label -in @('dwarfs-ntfs','dwarfs-memfs-live') -and $phase -in @('write','remount')) {
                & $copyProbe '--match-eas' (Join-Path $Lower 'config.txt') (Join-Path $Upper 'config.txt')
                if ($LASTEXITCODE -ne 0) { throw "DwarFS EA copy-up mismatch: $LASTEXITCODE" }
                if ($phase -eq 'remount') {
                    & $copyProbe '--match-eas' (Join-Path $Lower 'copy-directory-time') (Join-Path $Upper 'copy-directory-time')
                    if ($LASTEXITCODE -ne 0) { throw "DwarFS directory EA remount mismatch: $LASTEXITCODE" }
                }
                Write-Host "PASS DwarFS EA bytes preserved / $Label / $phase"
            }
            if ($phase -in @('write','remount')) {
                foreach ($kind in @('file','directory')) {
                    $name = "ea-new-$kind"
                    $path = Join-Path $mount $name
                    if ($phase -eq 'write') {
                        & $copyProbe '--create-with-ea' $kind $path
                        if ($LASTEXITCODE -ne 0) { throw "Atomic EA $kind creation failed: $LASTEXITCODE" }
                    }
                    Assert-NativeEa 'check' $path
                    Assert-NativeEa 'check' (Join-Path $Upper $name)
                    if ([IO.File]::Exists((Join-Path $Lower $name)) -or
                        [IO.Directory]::Exists((Join-Path $Lower $name))) {
                        throw "EA creation modified the lower layer: $name"
                    }
                }
                Write-Host "PASS atomic EA file and directory creation / $Label / $phase"
            }
            if ($phase -eq 'write') {
                & $copyProbe '--ea-overwrite-rollback' $Upper
                if ($LASTEXITCODE -ne 0) { throw "EA overwrite rollback regression: $LASTEXITCODE" }
                Write-Host "PASS interrupted EA overwrite restores original EA and data / $Label"
                & $copyProbe '--ea-mounted-overwrite' $mount
                if ($LASTEXITCODE -ne 0) { throw "Mounted EA overwrite regression: $LASTEXITCODE" }
                Write-Host "PASS EA overwrite replaces EA list and preserves ADS / $Label"
            }
            Write-Host "PASS $Label / $phase (lower preserved)"
            if ($phase -eq 'write') {
                Test-AtomicCopyUp $mount $Upper $Lower $copyProbe $Label
                & $copyProbe '--guid-identity' (Join-Path $mount 'guid-identity-probe')
                if ($LASTEXITCODE -ne 0) { throw "GUID reparse identity test failed: $LASTEXITCODE" }
                Write-Host "PASS GUID tag and ownership checks / $Label"
                & $copyProbe $Lower $Upper 'copy-source-time'
                if ($LASTEXITCODE -ne 0) { throw "Copy-up timestamp check failed: $LASTEXITCODE" }
                Assert-Content $mount 'copy-source-time.txt' 'copy-up metadata'
                $lowerTime = [IO.File]::GetLastWriteTimeUtc((Join-Path $Lower 'copy-source-time.txt'))
                $upperTime = [IO.File]::GetLastWriteTimeUtc((Join-Path $Upper 'copy-source-time.txt'))
                if ($upperTime -ne $lowerTime) { throw "Copy-up did not preserve LastWriteTime: $lowerTime -> $upperTime" }
                Write-Host "PASS copy-up preserves source timestamps on retry / $Label"
                & $copyProbe $Lower $Upper 'copy-directory-time'
                if ($LASTEXITCODE -ne 0) { throw "Directory copy-up metadata check failed: $LASTEXITCODE" }
                $lowerTime = [IO.Directory]::GetLastWriteTimeUtc((Join-Path $Lower 'copy-directory-time'))
                $upperTime = [IO.Directory]::GetLastWriteTimeUtc((Join-Path $Upper 'copy-directory-time'))
                if ($upperTime -ne $lowerTime) { throw "Directory copy-up lost LastWriteTime: $lowerTime -> $upperTime" }
                Assert-Content $mount 'copy-directory-time\seed.txt' 'lower directory'
                if ($Label -like 'dwarfs-*') {
                    & $copyProbe '--match-eas' (Join-Path $Lower 'copy-directory-time') (Join-Path $Upper 'copy-directory-time')
                    if ($LASTEXITCODE -ne 0) { throw "DwarFS directory EA copy-up mismatch: $LASTEXITCODE" }
                    Write-Host "PASS DwarFS directory EA bytes preserved / $Label"
                }
                Write-Host "PASS directory copy-up handles metadata errors and collisions / $Label"
                & $copyProbe $Lower $Upper 'enum'
                if ($LASTEXITCODE -ne 0) { throw "Injected directory-read failure failed its checks: $LASTEXITCODE" }
                Write-Host "PASS directory read error and continuation retry / $Label"
                $deleteUpper = Join-Path $Upper 'delete-upper-check'
                $null = [IO.Directory]::CreateDirectory($deleteUpper)
                [IO.File]::WriteAllText((Join-Path $deleteUpper 'child.txt'), 'upper child')
                & $copyProbe $Lower $Upper 'delete'
                if ($LASTEXITCODE -ne 0) { throw "Injected delete-scan failure failed its checks: $LASTEXITCODE" }
                Assert-Content $mount 'delete-upper-check\child.txt' 'upper child'
                Assert-Content $mount 'delete-check\child.txt' 'lower child'
                Write-Host "PASS delete scan preserves directory on backing errors / $Label"
                & $copyProbe $Lower $Upper 'allocation'
                if ($LASTEXITCODE -ne 0) { throw "Allocation cleanup failed its checks: $LASTEXITCODE" }
                Write-Host "PASS last-handle allocation cleanup / $Label"
                & $copyProbe $Lower $Upper 'overwrite-allocation'
                if ($LASTEXITCODE -ne 0) { throw "Overwrite allocation failed its checks: $LASTEXITCODE" }
                if ($Label -eq 'dwarfs-memfs-live') {
                    & $copyProbe $Lower $Upper 'overwrite-full'
                    if ($LASTEXITCODE -ne 0) { throw "Overwrite at the MemFS file limit failed its checks: $LASTEXITCODE" }
                }
                Write-Host "PASS overwrite preserves data on attribute or allocation failure / $Label"
                $lookupUpper = Join-Path $Upper 'lookup-check'
                $null = [IO.Directory]::CreateDirectory($lookupUpper)
                [IO.File]::WriteAllText((Join-Path $lookupUpper 'shared.txt'), 'upper data')
                & $copyProbe $Lower $Upper 'lookup'
                if ($LASTEXITCODE -ne 0) { throw "Injected named lookup failed its checks: $LASTEXITCODE" }
                Assert-Content $mount 'lookup-check\shared.txt' 'upper data'
                Write-Host "PASS named lookup falls back only on missing paths / $Label"
                [IO.File]::WriteAllText((Join-Path $Upper 'rename-lookup-src.txt'), 'source content')
                & $copyProbe $Lower $Upper 'rename-lookup'
                if ($LASTEXITCODE -ne 0) { throw "Rename destination lookup failed its checks: $LASTEXITCODE" }
                Assert-Content $mount 'rename-lookup-dst.txt' 'source content'
                Write-Host "PASS rename stops on destination lookup errors / $Label"
                & $copyProbe $Lower $Upper 'create-lookup'
                if ($LASTEXITCODE -ne 0) { throw "Create lookup failed its checks: $LASTEXITCODE" }
                $createPath = Join-Path $mount 'create-lookup.txt'
                [IO.File]::Open($createPath, [IO.FileMode]::CreateNew).Dispose()
                if (![IO.File]::Exists((Join-Path $Upper 'create-lookup.txt'))) {
                    throw 'CreateNew did not publish an upper file after the backing error cleared'
                }
                Write-Host "PASS create stops on backing lookup errors and can retry / $Label"
                & $copyProbe $Lower $Upper 'append-interleaving'
                if ($LASTEXITCODE -ne 0) { throw "Interleaved append failed its checks: $LASTEXITCODE" }
                Write-Host "PASS interleaved appends preserve both writes / $Label"
                & $copyProbe $Lower $Upper 'constrained-write'
                if ($LASTEXITCODE -ne 0) { throw "Constrained write failed its checks: $LASTEXITCODE" }
                Write-Host "PASS constrained writes stop at EOF / $Label"
                & $copyProbe $Lower $Upper 'basic-info'
                if ($LASTEXITCODE -ne 0) { throw "Basic information update failed its checks: $LASTEXITCODE" }
                Write-Host "PASS basic information updates use one backing operation / $Label"
                & $copyProbe $Lower $Upper 'create-rollback'
                if ($LASTEXITCODE -ne 0) { throw "Create rollback failed its checks: $LASTEXITCODE" }
                [IO.File]::Open((Join-Path $mount 'create-rollback.txt'), [IO.FileMode]::CreateNew).Dispose()
                $createdDir = [IO.Directory]::CreateDirectory((Join-Path $mount 'create-rollback-dir'))
                if (@($createdDir.GetFileSystemInfos()).Count) { throw 'Created directory exposed a lower child' }
                Write-Host "PASS failed creates preserve the original whiteout / $Label"
                & $copyProbe $Lower $Upper 'open-lookup'
                if ($LASTEXITCODE -ne 0) { throw "Open and parent lookup failed their checks: $LASTEXITCODE" }
                Assert-Content $mount 'open-lookup\seed.txt' 'lower parent'
                [IO.File]::WriteAllText((Join-Path $mount 'open-lookup\new.txt'), 'new upper child')
                Assert-Content $Upper 'open-lookup\new.txt' 'new upper child'
                Write-Host "PASS open and parent copy-up preserve backing errors / $Label"
                [IO.File]::WriteAllText((Join-Path $Upper 'delete-publication.txt'), 'upper content')
                $null = [IO.Directory]::CreateDirectory((Join-Path $Upper 'delete-publication-dir'))
                & $copyProbe $Lower $Upper 'delete-publication'
                if ($LASTEXITCODE -ne 0) { throw "Delete publication failed its checks: $LASTEXITCODE" }
                Write-Host "PASS delete safeguards upper file and directory / $Label"
                [IO.File]::WriteAllText((Join-Path $Upper 'delete-uncertain.txt'), 'upper content')
                $null = [IO.Directory]::CreateDirectory((Join-Path $Upper 'delete-uncertain-dir'))
                & $copyProbe $Lower $Upper 'delete-unknown'
                if ($LASTEXITCODE -ne 0) { throw "Indeterminate lower delete failed its checks: $LASTEXITCODE" }
                if ([IO.File]::Exists((Join-Path $mount 'delete-uncertain.txt'))) {
                    throw 'Deletion revealed a lower file that was unreadable at open'
                }
                Assert-Content $mount 'delete-uncertain-dir\child.txt' 'lower child'
                Write-Host "PASS deletion resolves an unknown lower entry / $Label"
                [IO.File]::WriteAllText((Join-Path $Upper 'rename-uncertain.txt'), 'upper content')
                $null = [IO.Directory]::CreateDirectory((Join-Path $Upper 'rename-uncertain-dir'))
                [IO.File]::WriteAllText((Join-Path $Upper 'rename-uncertain-dir\upper.txt'), 'upper child')
                & $copyProbe $Lower $Upper 'rename-unknown'
                if ($LASTEXITCODE -ne 0) { throw "Indeterminate lower rename failed its checks: $LASTEXITCODE" }
                [IO.File]::WriteAllText((Join-Path $Upper 'replace-check-src.txt'), 'replacement content')
                [IO.File]::WriteAllText((Join-Path $Upper 'replace-check-dst.txt'), 'old upper target')
                & $copyProbe $Lower $Upper 'replace-lookup'
                if ($LASTEXITCODE -ne 0) { throw "Rename replacement lookup failed its checks: $LASTEXITCODE" }
                Assert-Content $mount 'replace-check-dst.txt' 'replacement content'
                [IO.File]::Delete((Join-Path $mount 'replace-check-dst.txt'))
                if ($Label -in @('ntfs-ntfs', 'dwarfs-ntfs')) {
                    $linkTarget = Join-Path $Upper 'link-delete-target'
                    $null = [IO.Directory]::CreateDirectory($linkTarget)
                    [IO.File]::WriteAllText((Join-Path $linkTarget 'value.txt'), 'link target')
                    $null = [IO.File]::CreateSymbolicLink((Join-Path $Upper 'delete-upper-file-link'), 'link-delete-target\value.txt')
                    $null = [IO.Directory]::CreateSymbolicLink((Join-Path $Upper 'delete-upper-dir-link'), 'link-delete-target')
                    Assert-Content $mount 'delete-upper-file-link' 'link target'
                    Assert-Content $mount 'delete-upper-dir-link\value.txt' 'link target'
                    & $copyProbe $Lower $Upper 'delete-link'
                    if ($LASTEXITCODE -ne 0) { throw "Upper link removal failed its checks: $LASTEXITCODE" }
                }
                $null = [IO.Directory]::CreateDirectory((Join-Path $Upper 'delete-staged'))
                & $copyProbe $Lower $Upper 'delete-staged'
                if ($LASTEXITCODE -ne 0) { throw "Staged directory removal failed its checks: $LASTEXITCODE" }
            }
            if ($phase -eq 'remount') { Test-CopyStageRecovered $Upper $Label }
            if ($phase -in @('write', 'remount')) {
                $stageDir = Join-Path $Upper (Get-CopyStageName)
                $staged = @(Get-ChildItem -LiteralPath $stageDir -Directory -Force -Filter '*.dir')
                if ($staged.Count -ne [int]($phase -eq 'write') -or
                    [IO.Directory]::Exists((Join-Path $mount 'delete-staged'))) {
                    throw "Unexpected staged directory state during $phase"
                }
                Assert-Content $Lower 'delete-staged\child.txt' 'hidden lower child'
                Write-Host "PASS staged directory removal / $Label / $phase"
            }
            if ($phase -in @('write', 'remount')) {
                Test-RecreatedDirectory $mount $Lower $phase
                Test-RelativeLinks $mount $Upper $Lower $phase
                Test-UpperLinkMutation $mount $copyProbe $phase
                Test-LowerLinkMove $mount $Lower $Upper $copyProbe $phase
                Test-VolumeAbsoluteLinks $mount $Lower $copyProbe $phase
                Test-OpaqueReparseData $mount (Join-Path $root "$Label-host-targets") $Upper $copyProbe $phase
                Test-MountedStreams $mount $Lower $Upper $Label $phase
                Test-LowerOnlyCrossParentRename $mount $Upper $Lower $Label $phase
                Test-PosixWhiteout $mount $Upper $Lower $copyProbe $Label $phase
                Test-PosixBoundary $mount $Upper $copyProbe $Label $phase
                Test-MountedDirectoryCache $mount $Upper $copyProbe $Label $phase $cacheTimeoutMs
                Test-MountedStreamCache $mount $Upper $copyProbe $Label $phase $cacheTimeoutMs
                Test-MountedDirectoryStreams $mount $Lower $Upper $copyProbe $Label $phase
                if ($Label -eq 'ntfs-ntfs') {
                    Assert-NativeEa 'check' (Join-Path $Lower 'directory-ads')
                    Assert-NativeEa 'check' (Join-Path $Upper 'directory-ads-moved')
                    Write-Host "PASS NTFS directory EA and ADS are preserved together / $phase"
                }
                if ($Label -eq 'ntfs-ntfs') {
                    Test-StreamCopyUp $mount $Lower $Upper $copyProbe $phase
                }
                if ($Label -in @('ntfs-ntfs', 'dwarfs-ntfs')) {
                    if ([IO.File]::Exists((Join-Path $mount 'delete-upper-file-link')) -or
                        [IO.Directory]::Exists((Join-Path $mount 'delete-upper-dir-link'))) {
                        throw 'Removing an upper symlink revealed the lower counterpart'
                    }
                    Assert-Content $Lower 'delete-upper-file-link' 'lower file'
                    Assert-Content $Lower 'delete-upper-dir-link\value.txt' 'lower directory'
                    Assert-Content $mount 'link-delete-target\value.txt' 'link target'
                    Write-Host "PASS upper links delete without touching their targets / $Label / $phase"
                }
                Test-ShadowedDirectory $mount $Upper $Lower $phase
                Test-DirectoryOverLowerFile $mount $Upper $Lower $phase
                Test-TypeReplacement $mount $Upper $Lower $phase
                Test-MergedDirectoryMove $mount $Upper $Lower $phase
                Test-RenamePublication $mount $Upper $Lower $copyProbe $phase
                if ([IO.File]::Exists((Join-Path $mount 'rename-uncertain.txt')) -or
                    [IO.Directory]::Exists((Join-Path $mount 'rename-uncertain-dir'))) {
                    throw 'Renaming the upper entry revealed the lower source'
                }
                Assert-Content $mount 'rename-checked.txt' 'upper content'
                Assert-Content $mount 'rename-checked-dir\upper.txt' 'upper child'
                Assert-Content $mount 'rename-checked-dir\child.txt' 'lower child'
                Assert-Content $Lower 'rename-uncertain-dir\child.txt' 'lower child'
                Write-Host "PASS rename resolves an unknown lower source / $Label / $phase"
                if ([IO.File]::Exists((Join-Path $mount 'replace-check-dst.txt'))) {
                    throw 'Deleting the replacement revealed the lower target'
                }
                Assert-Content $Lower 'replace-check-dst.txt' 'lower target'
                Write-Host "PASS replacement resolves lower destination before moving / $Label / $phase"
                if ([IO.File]::Exists((Join-Path $mount 'delete-publication.txt'))) {
                    throw 'Deleting the upper file revealed its lower counterpart'
                }
                Assert-Content $Lower 'delete-publication.txt' 'lower content'
                if ([IO.Directory]::Exists((Join-Path $mount 'delete-publication-dir')) -or
                    ![IO.Directory]::Exists((Join-Path $Lower 'delete-publication-dir'))) {
                    throw 'Directory delete did not keep its lower counterpart hidden'
                }
                $mode = if ($drive) { 'Drive' } else { 'Directory' }
                Write-Host "=== Official WinFsp suite: $Label / $mode ==="
                $work = Join-Path $root "$Label-$mode"
                $null = [IO.Directory]::CreateDirectory($work)
                & (Join-Path $PSScriptRoot 'winfsp-tests.ps1') -Mount $mount -WorkDir $work -TestExe $winfspTestExe -Mode $mode
                if ($drive -and $NtfsFixtures) { Test-NtfsFixtures $mount $Upper $Lower }
            }
        } catch {
            $errors.Add(('{0}: {1}' -f $phase, $_.Exception.GetBaseException().Message))
        } finally {
            Stop-Filesystem $overlay
        }
        Wait-Path $visible $null -Unmounted
        if ($Posix -and $phase -in @('write', 'remount')) {
            try { Test-PosixLiveMount $mount $mountPoint $Upper $Lower $Label $phase }
            catch { $errors.Add(('POSIX {0}: {1}' -f $phase, $_.Exception.GetBaseException().Message)) }
        }
    }
    if ($errors.Count) { throw ($errors -join [Environment]::NewLine) }
}

try {
    $fs = [IO.DriveInfo]::new([IO.Path]::GetPathRoot($seed)).DriveFormat
    if ($fs -ne 'NTFS') { throw "Expected NTFS runner backing volume, got $fs" }
    [IO.File]::WriteAllText((Join-Path $seed 'config.txt'), 'seed')
    [IO.File]::WriteAllText((Join-Path $seed 'ads-live.txt'), 'ADS host main data')
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'ordinary-cross-left'))
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'ordinary-cross-right'))
    [IO.File]::WriteAllText((Join-Path $seed 'ordinary-cross-left\move.txt'), 'moved')
    [IO.File]::WriteAllText((Join-Path $seed 'ordinary-cross-right\anchor.txt'), 'anchor')
    foreach ($phase in @('write', 'remount')) {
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
    foreach ($phase in @('write', 'remount')) {
        $cacheDir = Join-Path $seed "dir-cache-$phase"
        $null = [IO.Directory]::CreateDirectory($cacheDir)
        for ($i = 1; $i -lt 12; $i += 2) {
            [IO.File]::WriteAllBytes((Join-Path $cacheDir ('cached{0:D2}.txt' -f $i)), [byte[]]::new($i + 1))
        }
    }
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'directory-ads'))
    [IO.File]::WriteAllText((Join-Path $seed 'directory-ads\seed.txt'), 'directory seed')
    [IO.File]::WriteAllText((Join-Path $seed 'rooted-target.txt'), 'rooted lower target')
    $copyTimeSeed = Join-Path $seed 'copy-source-time.txt'
    [IO.File]::WriteAllText($copyTimeSeed, 'copy-up metadata')
    [IO.File]::SetLastWriteTimeUtc($copyTimeSeed, [datetime]::new(2021, 1, 1, 0, 0, 0, [DateTimeKind]::Utc))
    $copyDirSeed = Join-Path $seed 'copy-directory-time'
    $null = [IO.Directory]::CreateDirectory($copyDirSeed)
    [IO.File]::WriteAllText((Join-Path $copyDirSeed 'seed.txt'), 'lower directory')
    [IO.Directory]::SetLastWriteTimeUtc($copyDirSeed, [datetime]::new(2021, 1, 1, 0, 0, 0, [DateTimeKind]::Utc))
    [IO.File]::WriteAllText((Join-Path $seed 'remove-me.txt'), 'lower')
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'reset-dir\child'))
    [IO.File]::WriteAllText((Join-Path $seed 'reset-dir\old.txt'), 'old root data')
    [IO.File]::WriteAllText((Join-Path $seed 'reset-dir\child\old.txt'), 'old nested data')
    [IO.File]::WriteAllText((Join-Path $root 'outside-probe.txt'), 'outside fixture')
    [IO.File]::WriteAllText((Join-Path $seed 'lower-file-shadowed-by-dir'), 'unchanged lower file')
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'swap-dir'))
    [IO.File]::WriteAllText((Join-Path $seed 'swap-dir\old.txt'), 'old child')
    [IO.File]::WriteAllText((Join-Path $seed 'swap-file'), 'old file')
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'move-source\sub\empty'))
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'move-dest\replaced'))
    [IO.File]::WriteAllText((Join-Path $seed 'move-source\sub\live.txt'), 'lower original')
    [IO.File]::WriteAllText((Join-Path $seed 'move-source\sub\hidden.txt'), 'lower hidden')
    [IO.File]::WriteAllText((Join-Path $seed 'move-source\root.txt'), 'lower carry over')
    [IO.File]::WriteAllText((Join-Path $seed 'move-dest\replaced\old.txt'), 'old destination')
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'publish-src\folder'))
    [IO.File]::WriteAllText((Join-Path $seed 'publish-src\folder\child.txt'), 'lower source')
    [IO.File]::WriteAllText((Join-Path $seed 'rollback-file.txt'), 'lower rollback file')
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'rename-handle-src'))
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'delete-check'))
    [IO.File]::WriteAllText((Join-Path $seed 'delete-check\child.txt'), 'lower child')
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'lookup-check'))
    [IO.File]::WriteAllText((Join-Path $seed 'lookup-check\shared.txt'), 'lower')
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'open-lookup'))
    [IO.File]::WriteAllText((Join-Path $seed 'open-lookup\seed.txt'), 'lower parent')
    [IO.File]::WriteAllText((Join-Path $seed 'delete-publication.txt'), 'lower content')
    [IO.File]::WriteAllText((Join-Path $seed 'delete-uncertain.txt'), 'lower content')
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'delete-uncertain-dir'))
    [IO.File]::WriteAllText((Join-Path $seed 'delete-uncertain-dir\child.txt'), 'lower child')
    [IO.File]::WriteAllText((Join-Path $seed 'rename-uncertain.txt'), 'lower content')
    [IO.File]::WriteAllText((Join-Path $seed 'create-rollback.txt'), 'lower file')
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'create-rollback-dir'))
    [IO.File]::WriteAllText((Join-Path $seed 'create-rollback-dir\child.txt'), 'hidden lower child')
    [IO.File]::WriteAllText((Join-Path $seed 'replace-check-dst.txt'), 'lower target')
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'rename-uncertain-dir'))
    [IO.File]::WriteAllText((Join-Path $seed 'rename-uncertain-dir\child.txt'), 'lower child')
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'delete-publication-dir'))
    [IO.File]::WriteAllText((Join-Path $seed 'delete-upper-file-link'), 'lower file')
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'delete-upper-dir-link'))
    [IO.File]::WriteAllText((Join-Path $seed 'delete-upper-dir-link\value.txt'), 'lower directory')
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'delete-staged'))
    [IO.File]::WriteAllText((Join-Path $seed 'delete-staged\child.txt'), 'hidden lower child')
    $data = [byte[]]::new(1MB + 17)
    $data[0] = 37
    $data[$data.Length - 1] = 99
    foreach ($scenario in @('success', 'error', 'collision', 'abort')) {
        [IO.File]::WriteAllBytes((Join-Path $seed "atomic-$scenario.bin"), $data)
    }

    $winfspZip = Join-Path $root $WinFspArchive
    $winfspSuite = Join-Path $root 'winfsp-suite'
    Get-PinnedFile "https://github.com/winfsp/winfsp/releases/download/$WinFspVersion/$WinFspArchive" $winfspZip $WinFspSha256
    Expand-Archive -LiteralPath $winfspZip -DestinationPath $winfspSuite
    $env:PATH = "$bin;$env:PATH"
    $winfspTestExe = Join-Path $winfspSuite 'winfsp-tests-x64.exe'
    if ($Posix) {
        $control = Join-Path $root 'native-posix-control'
        $null = [IO.Directory]::CreateDirectory($control)
        & (Join-Path $PSScriptRoot 'posix-official.ps1') -Mount $control -WorkDir $control -TestExe $winfspTestExe -Probe $copyProbe -Mode NTFS
    }

    $archive = Join-Path $root $DwarfsArchive
    Get-PinnedFile "https://github.com/mhx/dwarfs/releases/download/$DwarfsVersion/$DwarfsArchive" $archive $DwarfsSha256
    $dwarfsTools = Join-Path $root 'dwarfs-tools'
    & 7z x $archive "-o$dwarfsTools" -y
    if ($LASTEXITCODE -ne 0) { throw "DwarFS archive extraction failed: $LASTEXITCODE" }
    $dwarfsExe = @(Get-ChildItem -LiteralPath $dwarfsTools -Recurse -File -Filter 'dwarfs.exe')
    $mkdwarfsExe = @(Get-ChildItem -LiteralPath $dwarfsTools -Recurse -File -Filter 'mkdwarfs.exe')
    if ($dwarfsExe.Count -ne 1 -or $mkdwarfsExe.Count -ne 1) {
        throw 'Expected one dwarfs.exe and one mkdwarfs.exe in the pinned archive'
    }

    $ntfsUpper = Join-Path $root 'ntfs-upper'
    $dwarfsUpper = Join-Path $root 'dwarfs-ntfs-upper'
    $null = [IO.Directory]::CreateDirectory($ntfsUpper)
    $null = [IO.Directory]::CreateDirectory($dwarfsUpper)
    $ntfsLower = Join-Path $root 'ntfs-lower'
    Copy-Item -LiteralPath $seed -Destination $ntfsLower -Recurse
    New-RelativeLinkFixture $ntfsLower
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
    Invoke-DirectoryStreamProbe $copyProbe set (Join-Path $ntfsLower 'directory-ads') Preserved 'lower directory stream'
    $adsDeleteLower = Join-Path $ntfsLower 'ads-delete-lower.txt'
    [IO.File]::WriteAllText($adsDeleteLower, 'lower base')
    Set-Content -LiteralPath $adsDeleteLower -Stream Old -NoNewline -Value 'lower stream'
    $streamFixture = Join-Path $ntfsLower 'stream-copy-probe.bin'
    [IO.File]::WriteAllText($streamFixture, 'base before copy')
    Set-Content -LiteralPath $streamFixture -Stream Zone.Identifier -NoNewline -Value '[ZoneTransfer] ZoneId=3'
    Set-Content -LiteralPath $streamFixture -Stream ExtraData -NoNewline -Value 'user stream'
    foreach ($name in @('ea-mounted.bin','ea-copy-probe.bin')) {
        $file = Join-Path $ntfsLower $name
        [IO.File]::WriteAllText($file, 'lower')
        Assert-NativeEa 'set' $file
    }
    $eaDirProbe = [IO.Directory]::CreateDirectory((Join-Path $ntfsLower 'ea-copy-dir-probe')).FullName
    Assert-NativeEa 'set' $eaDirProbe
    Assert-NativeEa 'set' (Join-Path $ntfsLower 'directory-ads')
    & $copyProbe $ntfsLower $ntfsUpper 'copy-ea-failure-retry'
    if ($LASTEXITCODE -ne 0) { throw "NTFS EA failure/retry check failed: $LASTEXITCODE" }
    Write-Host 'PASS File and directory EA errors leave no upper entry; retry preserves EA on NTFS'
    $failures = [Collections.Generic.List[string]]::new()
    try { Invoke-LayerCase $ntfsLower $ntfsUpper 'ntfs-ntfs' -NtfsFixtures }
    catch { $failures.Add("NTFS / NTFS: $($_.Exception.GetBaseException().Message)") }

    # The Windows mkdwarfs default owner can map to no usable Windows SID.
    # Preserve this restrictive case separately; never loosen the runtime ACL.
    $restrictiveImage = Join-Path $root 'restrictive.dwarfs'
    & $mkdwarfsExe[0].FullName -i $seed -o $restrictiveImage
    if ($LASTEXITCODE -ne 0) { throw 'Could not pack restrictive DwarFS fixture' }
    $restrictiveHash = (Get-FileHash -LiteralPath $restrictiveImage).Hash
    $restrictiveMount = Join-Path $root 'restrictive-lower'
    $restrictiveUpper = Join-Path $root 'restrictive-upper'
    $null = [IO.Directory]::CreateDirectory($restrictiveUpper)
    $dwarfs = Start-Filesystem $dwarfsExe[0].FullName @($restrictiveImage, 'restrictive-lower')
    try {
        Wait-Path (Join-Path $restrictiveMount 'config.txt') $dwarfs
        Invoke-LayerCase $restrictiveMount $restrictiveUpper 'dwarfs-restrictive-ntfs' -DeniedOnly
    } finally {
        Stop-Filesystem $dwarfs
    }
    Wait-Path (Join-Path $restrictiveMount 'config.txt') $null -Unmounted
    if ((Get-FileHash -LiteralPath $restrictiveImage).Hash -ne $restrictiveHash) { throw 'Restrictive DwarFS image changed' }

    # Build the writable test case with the runner's enabled admin group as owner.
    # Only this fixture's owner write bit is set, not permissions for everyone.
    Add-Type -TypeDefinition @'
using System;
using System.Runtime.InteropServices;

public static class MatrixWinFsp {
    [DllImport("winfsp-x64.dll", ExactSpelling = true)]
    public static extern int FspPosixMapSidToUid(IntPtr sid, out uint uid);
}
'@
    function Convert-SidToUid([Security.Principal.SecurityIdentifier] $Sid) {
        $bytes = [byte[]]::new($Sid.BinaryLength)
        $Sid.GetBinaryForm($bytes, 0)
        $pin = [Runtime.InteropServices.GCHandle]::Alloc($bytes, 'Pinned')
        try {
            [uint32] $id = 0
            $status = [MatrixWinFsp]::FspPosixMapSidToUid($pin.AddrOfPinnedObject(), [ref] $id)
            if ($status -ne 0) { throw "WinFsp SID mapping failed: $status" }
            $id
        } finally {
            $pin.Free()
        }
    }
    # DwarFS stores 16-bit IDs; domain-account UIDs can be larger.
    # Use the enabled Administrators SID of this elevated CI runner.
    $admins = [Security.Principal.SecurityIdentifier]::new('S-1-5-32-544')
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    try {
        if (![Security.Principal.WindowsPrincipal]::new($identity).IsInRole($admins)) {
            throw 'The fixture owner requires an elevated Windows CI runner'
        }
        $owner = Convert-SidToUid $admins
        if ($owner -gt [uint16]::MaxValue) { throw "Fixture owner ID is out of range: $owner" }
        $group = $owner
    } finally {
        $identity.Dispose()
    }

    New-RelativeLinkFixture $seed
    $image = Join-Path $root 'fixture.dwarfs'
    & $mkdwarfsExe[0].FullName -i $seed -o $image "--set-owner=$owner" "--set-group=$group" '--chmod=u+w'
    if ($LASTEXITCODE -ne 0) { throw 'mkdwarfs failed' }
    $hash = (Get-FileHash -LiteralPath $image).Hash
    $dwarfsMount = Join-Path $root 'dwarfs-lower'
    $dwarfsReady = Join-Path $dwarfsMount 'config.txt'
    $dwarfs = Start-Filesystem $dwarfsExe[0].FullName @($image, 'dwarfs-lower')
    try {
        Wait-Path $dwarfsReady $dwarfs
        Assert-Pristine $dwarfsMount
        try { Invoke-LayerCase $dwarfsMount $dwarfsUpper 'dwarfs-ntfs' }
        catch { $failures.Add("DwarFS / NTFS: $($_.Exception.GetBaseException().Message)") }

        foreach ($session in @('live', 'restarted')) {
            try {
                Invoke-Memfs 'memfs-upper' -Body {
                    param($Upper)
                    Invoke-LayerCase $dwarfsMount $Upper "dwarfs-memfs-$session" -FreshOnly:($session -eq 'restarted')
                    if ($session -eq 'live') {
                        & $copyProbe $ntfsLower $Upper 'copy-stream-success'
                        if ($LASTEXITCODE -ne 0) { throw "Could not preserve NTFS streams on MemFS upper: $LASTEXITCODE" }
                        Assert-BackingStreams $Upper
                        Write-Host 'PASS NTFS named streams copied into MemFS backing upper'
                        & $copyProbe $ntfsLower $Upper 'copy-ea-failure-retry'
                        if ($LASTEXITCODE -ne 0) { throw "MemFS EA failure/retry check failed: $LASTEXITCODE" }
                        Write-Host 'PASS File and directory EA errors leave no upper entry; retry preserves EA on MemFS'
                    }
                }
            } catch {
                $failures.Add(('DwarFS / MemFS ({0}): {1}' -f $session, $_.Exception.GetBaseException().Message))
            }
        }
    } finally {
        Stop-Filesystem $dwarfs
    }
    Wait-Path $dwarfsReady $null -Unmounted
    if ((Get-FileHash -LiteralPath $image).Hash -ne $hash) { throw 'DwarFS image changed' }
    Assert-Pristine $seed
    if ($failures.Count) { throw "Mount matrix failures:`n$($failures -join [Environment]::NewLine)" }
    if ($Benchmark) {
        & (Join-Path $PSScriptRoot 'benchmark/mount.ps1') -OverlayPath $overlayExe `
            -Dwarfs $dwarfsExe[0].FullName -MkDwarfs $mkdwarfsExe[0].FullName -Sdk $sdk `
            -WorkDir (Join-Path $root 'benchmark') -ResultPath (Join-Path $env:GITHUB_WORKSPACE 'windows-mount-bench.csv')
    }
} finally {
    Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
}
