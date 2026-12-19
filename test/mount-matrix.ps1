[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $OverlayPath,
    [Parameter(Mandatory)] [string] $CopyProbePath,
    [switch] $Posix,
    [ValidateSet('none', 'core', 'full', 'copy-up', 'small-io', 'large-directory', 'directory-names', 'directory-entry-init', 'dwarfs-directory-hash')] [string] $BenchmarkScope = 'none',
    [switch] $StandardUser,
    [string] $WinFspVersion = $env:WINFSP_VER,
    [string] $WinFspArchive = $env:WINFSP_TESTS_NAME,
    [string] $WinFspSha256 = $env:WINFSP_TESTS_SHA256,
    [string] $DwarfsVersion = $env:DWARFS_VER,
    [string] $DwarfsArchive = $env:DWARFS_NAME,
    [string] $DwarfsSha256 = $env:DWARFS_SHA256,
    [hashtable] $CiSummary
)

$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot '../scripts/download.ps1')
. (Join-Path $PSScriptRoot 'overlayfs.ps1')
. (Join-Path $PSScriptRoot 'posix.ps1')
. (Join-Path $PSScriptRoot 'restricted-upper.ps1')
. (Join-Path $PSScriptRoot 'stage-recovery.ps1')
. (Join-Path $PSScriptRoot 'link-security.ps1')
. (Join-Path $PSScriptRoot 'mount-process.ps1')
. (Join-Path $PSScriptRoot 'standard-user.ps1')
if (!$WinFspVersion -or !$WinFspArchive -or !$WinFspSha256 -or
    !$DwarfsVersion -or !$DwarfsArchive -or !$DwarfsSha256) {
    throw 'The pinned WinFsp test and DwarFS release inputs are required'
}
$overlayExe = (Resolve-Path -LiteralPath $OverlayPath).Path
$copyProbe = (Resolve-Path -LiteralPath $CopyProbePath).Path
$tempRoot = if ($env:RUNNER_TEMP) { $env:RUNNER_TEMP } else { [IO.Path]::GetTempPath() }
$root = Join-Path $tempRoot ("overlay matrix " + [guid]::NewGuid())
$sdk = Join-Path ([Environment]::GetEnvironmentVariable('ProgramFiles(x86)')) 'WinFsp'
$bin = Join-Path $sdk 'bin'
$seed = Join-Path $root 'seed'
$null = [IO.Directory]::CreateDirectory($seed)

function Invoke-Memfs([string] $Name, [scriptblock] $Body, [uint32] $MaxFileBytes = 268435456) {
    $upper = Join-Path $root $Name
    $ready = Join-Path $upper '.ready'
    # Match WinAppImg's --write-memory launcher settings.
    $server = Start-Filesystem (Join-Path $bin 'memfs-x64.exe') @('-i', '-n', '65536', '-s', "$MaxFileBytes", '-m', $Name)
    try {
        Wait-Path $upper $server -Directory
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

function Invoke-LayerCase([string] $Lower, [string] $Upper, [string] $Label,
                          [switch] $FreshOnly, [switch] $DeniedOnly, [switch] $NtfsFixtures, [switch] $BatchLowerParents) {
    $phases = if ($DeniedOnly) { @('denied') } elseif ($FreshOnly) { @('fresh') } else { @('write', 'remount') }
    $errors = [Collections.Generic.List[string]]::new()
    $aclEdits = @{}
    $linkAclEdits = @{}
    $lowerLinkAclEdits = @{}
    foreach ($phase in $phases) {
        $phaseReport = [pscustomobject]@{ Backend = $Label; Phase = $phase; Status = 'Incomplete'; Errors = @() }
        if ($CiSummary) { $CiSummary.Matrix.Add($phaseReport) }
        $previousErrors = $errors.Count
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
        $mountArgs = @('-l', $Lower, '-u', $Upper, '-m', $mountPoint, '-i', [string]$cacheTimeoutMs)
        if ($BatchLowerParents) { $mountArgs += '--batch-lower-parents' }
        $overlay = Start-Filesystem $overlayExe $mountArgs
        try {
            Wait-Path $visible $overlay
            if ($Posix -and $phase -eq 'remount') {
                Test-PosixRemount $mount $Lower $Label
            }
            if ($phase -eq 'remount') { Test-LegacyCaseRemount $mount $Label }
            Test-OverlayState $mount $Upper $Lower $phase
            if ($phase -in @('write', 'remount', 'fresh')) {
                Test-MountedZipPackage $mount $Lower $Upper 'portable-project.zip' $phase $Label
            }
            if ($phase -in @('write', 'remount')) {
                Test-DirectoryNotify $mount $Lower $Upper "notify-$phase" $copyProbe "$Label / $phase"
                Test-LockedConfigSave $mount $Lower $Upper "save-lock-$phase" $copyProbe "$Label / $phase"
                Test-ConfigSharedReader $mount $Lower $Upper "save-lock-$phase" $copyProbe "$Label / $phase" -ExpectedStatus $nativeSharedSaveStatus | Out-Null
                Test-FirstCopyRangeLock $mount $Lower $Upper "first-copy-lock-$phase.bin" $copyProbe "$Label / $phase"
                Test-MountedDeleteOnClose $mount $Lower $Upper $copyProbe $phase $Label
                Test-RetainedDirectoryRename $mount $Lower $copyProbe $phase $Label -ExpectedParentStatus $retainedNativeParentStatus | Out-Null
            }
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
                Test-MountedChangeTime $mount $Upper $copyProbe $Label $phase
                Test-DataCopySecurity $mount $Upper $Lower $Label $phase $aclEdits
                Test-MountedAclEdit $mount $Upper $Lower $Label $phase $aclEdits $copyProbe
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
                & $copyProbe '--directory-ea-sizes' $mount $Upper
                if ($LASTEXITCODE -ne 0) { throw "$Label directory EA sizes differ from native ($LASTEXITCODE)" }
                Write-Host "PASS native directory EA sizes / $Label / $phase"
                & $copyProbe '--lower-directory-ea-sizes' (Join-Path $mount 'ea-directory-view') `
                    (Join-Path $Lower 'ea-directory-view') (Join-Path $Upper 'ea-directory-view') $phase
                if ($LASTEXITCODE -ne 0) { throw "Lower/copy-up directory EA mismatch: $LASTEXITCODE" }
                Write-Host "PASS lower and copied directory EA sizes / $Label / $phase"
                & $copyProbe '--directory-name-casing' (Join-Path $mount 'ea-directory-view') `
                    (Join-Path $Lower 'ea-directory-view')
                if ($LASTEXITCODE -ne 0) { throw "Unexpected casing in directory name queries: $LASTEXITCODE" }
                Write-Host "PASS directory name casing against native backing / $Label / $phase"
                Test-UnicodeMergeNames $mount $Lower $Upper $Label $phase
                & $copyProbe '--directory-file-ids' $mount $Lower $Upper
                if ($LASTEXITCODE -ne 0) { throw "Directory file IDs differ from native handle IDs: $LASTEXITCODE" }
                Write-Host "PASS native directory and handle file IDs / $Label / $phase"
                & $copyProbe '--directory-copy-up-ids' $mount $Lower $Upper $phase
                if ($LASTEXITCODE -ne 0) { throw "File identity after copy-up differs: $LASTEXITCODE" }
                Write-Host "PASS file IDs after copy-up / $Label / $phase"
                Test-MountedSparseCopy $mount $Lower $Upper $copyProbe $Label $phase
            }
            if ($phase -eq 'write') {

                $allocationMode = if ($Label -eq 'dwarfs-memfs-live') { 'limit' } else { 'normal' }
                & $copyProbe '--create-preallocated' $mount $allocationMode $Upper
                if ($LASTEXITCODE -ne 0) { throw "Initial preallocation regression: $LASTEXITCODE" }
                Write-Host "PASS native directory allocation and file, file stream and directory stream preallocation / $Label / $allocationMode"
                & $copyProbe '--ea-mounted-overwrite' $mount
                if ($LASTEXITCODE -ne 0) { throw "Mounted EA overwrite regression: $LASTEXITCODE" }
                Write-Host "PASS EA overwrite delegates EA replacement and truncation to upper / $Label"
            }
            Write-Host "PASS $Label / $phase (lower preserved)"
            if ($phase -eq 'write') {
                Test-StageDirectoryLookup $Upper $copyProbe ($Label -in @('ntfs-ntfs', 'dwarfs-ntfs'))
                # Run inline recovery probes before creating residues for the next mount.
                & $copyProbe $Lower $Upper 'lower-link-rollback'
                if ($LASTEXITCODE -ne 0) { throw "Lower link recovery and rollback failed: $LASTEXITCODE" }
                Write-Host "PASS startup recovery preserves active file and directory link stages / $Label"
                if ($Label -eq 'ntfs-ntfs') {
                    & $copyProbe $Lower $Upper 'lower-link-ea-rollback'
                    if ($LASTEXITCODE -ne 0) { throw "Link EA failure did not roll back: $LASTEXITCODE" }
                    Write-Host "PASS link EA failure leaves the source and namespace intact / $Label"
                    & $copyProbe $Lower $Upper 'lower-link-stream-rollback'
                    if ($LASTEXITCODE -ne 0) { throw "Link stream failure did not roll back: $LASTEXITCODE" }
                    Write-Host "PASS link ADS failure leaves the source and namespace intact / $Label"
                }
                $null = [IO.Directory]::CreateDirectory((Join-Path $Upper 'delete-staged-recovered'))
                & $copyProbe $Lower $Upper 'delete-staged-recovered'
                if ($LASTEXITCODE -ne 0) { throw "Recovery of a detached directory failed: $LASTEXITCODE" }
                Write-Host "PASS startup recovery finishes already-detached directory removal / $Label"
                if ($Label -eq 'ntfs-ntfs') {
                    $directorySecurity = Get-CopySecuritySnapshot (Join-Path $Lower 'dir-copy-published')
                    Assert-CopySecurity $directorySecurity (Join-Path $mount 'dir-copy-published')
                } else {
                    $directorySecurity = Get-CopySecuritySnapshot (Join-Path $mount 'dir-copy-published')
                }
                Test-PausedDirectoryCopy $mount $Upper $Lower $copyProbe $Label
                Assert-CopySecurity $directorySecurity (Join-Path $Upper 'dir-copy-published') -RequireProtected
                Assert-CopySecurity $directorySecurity (Join-Path $mount 'dir-copy-published') -RequireProtected
                Write-Host "PASS directory copy-up preserves security / $Label / $phase"
                Test-CopyChildSecurity $mount $Upper $Lower $Label $phase
                Test-AtomicCopyUp $mount $Upper $Lower $copyProbe $Label
                Test-PausedDirectoryCopy $mount $Upper $Lower $copyProbe $Label -Abort
                & $copyProbe '--guid-identity' (Join-Path $mount 'guid-identity-probe')
                if ($LASTEXITCODE -ne 0) { throw "GUID reparse identity test failed: $LASTEXITCODE" }
                Write-Host "PASS GUID tag and ownership checks / $Label"
                & $copyProbe $Lower $Upper 'copy-source-time'
                if ($LASTEXITCODE -ne 0) { throw "Copy-up timestamp check failed: $LASTEXITCODE" }
                Assert-Content $mount 'copy-source-time.txt' 'copy-up metadata'
                $lowerTime = [IO.File]::GetLastWriteTimeUtc((Join-Path $Lower 'copy-source-time.txt'))
                $upperTime = [IO.File]::GetLastWriteTimeUtc((Join-Path $Upper 'copy-source-time.txt'))
                if ($upperTime -ne $lowerTime) { throw "Copy-up did not preserve LastWriteTime: $lowerTime -> $upperTime" }
                Write-Host "PASS copy-up source handle metadata, safe fallback and stale link hint rejection / $Label"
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
                $stagedUpper = [IO.Directory]::CreateDirectory((Join-Path $Upper 'overwrite-probe-upper')).FullName
                try {
                    & $copyProbe $Lower $stagedUpper 'overwrite-staged'
                    if ($LASTEXITCODE -ne 0) { throw "Staged overwrite cancellation, rollback or retry failed: $LASTEXITCODE" }
                } finally {
                    Remove-Item -LiteralPath $stagedUpper -Recurse -Force
                }
                Write-Host "PASS lower overwrite defers publication and cleans failed staging / $Label"
                & $copyProbe $Lower $Upper 'overwrite-allocation'
                if ($LASTEXITCODE -ne 0) { throw "Overwrite allocation failed its checks: $LASTEXITCODE" }
                if ($Label -eq 'dwarfs-memfs-live') {
                    & $copyProbe $Lower $Upper 'overwrite-full'
                    if ($LASTEXITCODE -ne 0) { throw "Overwrite at the MemFS file limit failed its checks: $LASTEXITCODE" }
                }
                Write-Host "PASS backing overwrite handles allocation and supersede / $Label"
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
                # Only this direct backing read can race the mounted writer's deferred close.
                # Do not retry the write, change read sharing, or retry a content mismatch.
                $readback = [Diagnostics.Stopwatch]::StartNew()
                $readbackRetries = 0
                while ($true) {
                    try {
                        Assert-Content $Upper 'open-lookup\new.txt' 'new upper child'
                        break
                    } catch {
                        $failure = $_.Exception.GetBaseException()
                        if ($failure -isnot [IO.IOException] -or ($failure.HResult -band 0xffff) -ne 32 -or
                            $readback.ElapsedMilliseconds -ge 250) { throw }
                        $readbackRetries++
                        Start-Sleep -Milliseconds 10
                    }
                }
                if ($readbackRetries) {
                    Write-Host "Backing read recovered from sharing violation / $Label ($readbackRetries retries, $($readback.ElapsedMilliseconds) ms)"
                }
                Write-Host "PASS open and parent copy-up preserve backing errors / $Label"
                $readOnlyDelete = Join-Path $mount 'legacy-readonly-delete.txt'
                [IO.File]::WriteAllText($readOnlyDelete, 'read-only')
                [IO.File]::SetAttributes($readOnlyDelete, [IO.FileAttributes]'ReadOnly, Hidden, System')
                $attrs = [IO.File]::GetAttributes($readOnlyDelete)
                $denied = $false
                try { [IO.File]::Delete($readOnlyDelete) }
                catch {
                    if ($_.Exception.GetBaseException() -isnot [UnauthorizedAccessException]) { throw }
                    $denied = $true
                }
                if (!$denied -or [IO.File]::GetAttributes($readOnlyDelete) -ne $attrs) {
                    throw 'Ordinary delete did not reject a read-only file without changing attributes'
                }
                [IO.File]::SetAttributes($readOnlyDelete, [IO.FileAttributes]::Normal)
                [IO.File]::Delete($readOnlyDelete)
                Write-Host "PASS legacy delete leaves attributes unchanged on denial / $Label"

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
            if ($phase -eq 'remount') {
                Test-RecoveryBoundary $Upper $copyProbe $phase
                Write-Host "PASS stage recovery preserves foreign entries and link targets / $Label"
                Test-CopyStageRecovered $Upper $Label
                if ([IO.Directory]::Exists((Join-Path $Upper 'dir-copy-abort'))) {
                    throw 'Remount published an interrupted directory copy'
                }
                Assert-Content $mount 'dir-copy-abort\child.txt' 'lower child'
                Assert-Content $mount 'dir-copy-published\new.txt' 'upper child'
                Assert-Content $lower 'dir-copy-published\child.txt' 'lower child'
                & $copyProbe '--match-eas' (Join-Path $Lower 'dir-copy-published') (Join-Path $Upper 'dir-copy-published')
                if ($LASTEXITCODE -ne 0) { throw 'Remount changed EAs on an already-published directory' }
                Assert-CopySecurity $directorySecurity (Join-Path $Upper 'dir-copy-published') -RequireProtected
                Assert-CopySecurity $directorySecurity (Join-Path $mount 'dir-copy-published') -RequireProtected
                Write-Host "PASS directory copy-up preserves security / $Label / $phase"
                Test-CopyChildSecurity $mount $Upper $Lower $Label $phase
                Write-Host "PASS directory recovery removes only unpublished staging / $Label"
            }
            if ($phase -in @('write', 'remount')) {
                $stageDir = Join-Path $Upper (Get-CopyStageName)
                $whiteoutDir = Join-Path $Upper "$([char]0xF03A)whiteout$([char]0xF02E)"
                Assert-InternalDirectoryAttributes $stageDir
                Assert-InternalDirectoryAttributes $whiteoutDir
                Write-Host "PASS private staging and whiteout attributes / $Label / $phase"
                $staged = @(Get-ChildItem -LiteralPath $stageDir -Directory -Force -Filter '*.dir')
                if ($staged.Count -ne (2 * [int]($phase -eq 'write')) -or
                    [IO.Directory]::Exists((Join-Path $mount 'delete-staged')) -or
                    [IO.Directory]::Exists((Join-Path $mount 'delete-staged-recovered'))) {
                    throw "Unexpected staged directory state during $phase"
                }
                Assert-Content $Lower 'delete-staged\child.txt' 'hidden lower child'
                Assert-Content $Lower 'delete-staged-recovered\child.txt' 'hidden lower child'
                Write-Host "PASS staged directory removal / $Label / $phase"
            }
            if ($phase -in @('write', 'remount')) {
                Test-RecreatedDirectory $mount $Lower $phase
                Test-RelativeLinks $mount $Upper $Lower $phase
                Test-DeepAncestorVisibility $mount $Lower $phase
                Test-UpperLinkMutation $mount $copyProbe $phase
                Test-MountedLinkSecurity $mount $Upper $copyProbe $Label $phase $linkAclEdits
                Test-LowerLinkSecurity $mount $Upper $Lower $copyProbe $Label $phase $lowerLinkAclEdits
                if ($phase -eq 'write') {
                    Test-LowerLinkDaclRetry $mount $Upper $Lower $copyProbe $Label
                }
                if ($Label -eq 'ntfs-ntfs' -and $phase -eq 'remount') {
                    Test-MovedLinkMetadata $mount $Upper $Lower $copyProbe $Label $phase
                }
                Test-LowerLinkMove $mount $Lower $phase
                if ($Label -eq 'ntfs-ntfs' -and $phase -eq 'write') {
                    Test-MovedLinkMetadata $mount $Upper $Lower $copyProbe $Label $phase
                }
                Test-VolumeAbsoluteLinks $mount $Lower $copyProbe $phase
                if ($NtfsFixtures) { Test-LowerNativeJunction $mount $Lower $Upper $copyProbe $phase }
                Test-OpaqueReparseData $mount (Join-Path $root "$Label-host-targets") $Upper $copyProbe $phase
                Test-MountedStreams $mount $Lower $Upper $Label $phase
                Test-LowerOnlyCrossParentRename $mount $Upper $Lower $Label $phase
                Test-LegacyFileRenameIdentity $mount $Upper $copyProbe $Label $phase
                Test-LegacyUpperDirectoryRename $mount $Upper $copyProbe $Label $phase
                Test-LegacyMergedDirectoryRename $mount $Upper $Lower $copyProbe $Label $phase
                Test-LegacyLowerDirectoryRename $mount $Upper $Lower $copyProbe $Label $phase
                Test-LegacyCaseRename $mount $Upper $Lower $copyProbe $Label $phase
                Test-LegacyLowerFileRename $mount $Upper $Lower $copyProbe $Label $phase
                Test-PosixWhiteout $mount $Upper $Lower $copyProbe $Label $phase
                Test-PosixBoundary $mount $Upper $copyProbe $Label $phase
                Test-MountedCacheExpiry $mount $Upper $copyProbe $Label $phase $cacheTimeoutMs
                Test-MountedStreamIdentity $mount $Upper $copyProbe $Label $phase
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
                Test-MountedWriteMode $mount $Lower $Upper $copyProbe $phase
                Test-LateLowerDirectoryRename $mount $Lower $Upper $copyProbe $Label $phase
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
                if ($drive) {
                    & $copyProbe '--overlay-volume' $mount $Upper
                    if ($LASTEXITCODE -ne 0) { throw "Volume operation regression: $Label ($LASTEXITCODE)" }
                    Write-Host "PASS volume capabilities, capacity, label and cache flush / $Label"
                    & $copyProbe '--volume-label-retry' $Upper
                    if ($LASTEXITCODE -ne 0) { throw "Volume label failure/retry regression: $Label ($LASTEXITCODE)" }
                    Write-Host "PASS failed capacity query leaves the volume label unchanged / $Label"
                }
                $mode = if ($drive) { 'Drive' } else { 'Directory' }
                Write-Host "=== Official WinFsp suite: $Label / $mode ==="
                $work = Join-Path $root "$Label-$mode"
                $null = [IO.Directory]::CreateDirectory($work)
                $winfsp = @{
                    Mount = $mount; WorkDir = $work; TestExe = $winfspTestExe; Mode = $mode
                    Inventory = ($Label -eq 'ntfs-ntfs' -and !$drive)
                    CiSummary = $CiSummary; SummaryLabel = $Label
                }
                & (Join-Path $PSScriptRoot 'winfsp-tests.ps1') @winfsp
                if ($drive -and $NtfsFixtures) { Test-NtfsFixtures $mount $Upper $Lower }
                if ($phase -eq 'write') {
                    if (@([IO.Directory]::GetDirectories($stageDir, '*.dir')).Count -ne 2 -or
                        @([IO.Directory]::GetFiles($stageDir, '*.tmp')).Count -ne 1) {
                        throw 'An inline recovery probe removed crash residues before unmount'
                    }
                    Test-RecoveryBoundary $Upper $copyProbe $phase
                }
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
        $phaseReport.Status = if ($errors.Count -eq $previousErrors) { 'Passed' } else { 'Failed' }
        $phaseReport.Errors = @($errors | Select-Object -Skip $previousErrors)
    }
    if ($errors.Count) { throw ($errors -join [Environment]::NewLine) }
}

try {
    $fs = [IO.DriveInfo]::new([IO.Path]::GetPathRoot($seed)).DriveFormat
    if ($fs -ne 'NTFS') { throw "Expected NTFS runner backing volume, got $fs" }
    [IO.File]::WriteAllText((Join-Path $seed 'config.txt'), 'seed')
    [IO.File]::WriteAllText((Join-Path $seed 'overwrite-lower.txt'), 'original lower content')
    [IO.File]::WriteAllText((Join-Path $seed 'ads-live.txt'), 'ADS host main data')
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'ordinary-cross-left'))
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'ordinary-cross-right'))
    [IO.File]::WriteAllText((Join-Path $seed 'ordinary-cross-left\move.txt'), 'moved')
    [IO.File]::WriteAllText((Join-Path $seed 'ordinary-cross-right\anchor.txt'), 'anchor')
    foreach ($phase in @('write', 'remount')) {
        foreach ($layout in @('same', 'cross')) {
            $dir = Join-Path $seed "legacy-merged-dir-$Phase-$layout-left\source"
            $null = [IO.Directory]::CreateDirectory($dir)
            [IO.File]::WriteAllText((Join-Path $dir 'lower-child'), 'l')
        }
        foreach ($mode in @('no-replace', 'replace')) {
            $dir = Join-Path $seed "legacy-lower-rename-$Phase-$mode"
            $null = [IO.Directory]::CreateDirectory($dir)
            [IO.File]::WriteAllText((Join-Path $dir 'source'), 'l')
        }
    }
    foreach ($phase in @('write', 'remount')) {
        foreach ($kind in @('file', 'directory')) {
            $dir = Join-Path $seed "legacy-lower-dir-$Phase-$kind-left\source\nested"
            $null = [IO.Directory]::CreateDirectory($dir)
            [IO.File]::WriteAllText((Join-Path $dir 'child'), 'l')
        }
    }
    foreach ($phase in @('write', 'remount')) {
        $dir = Join-Path $seed "legacy-case-$Phase\source"
        $null = [IO.Directory]::CreateDirectory($dir)
        [IO.File]::WriteAllText((Join-Path $dir 'child.txt'), 'lower case child')
    }
    New-PosixSeed $seed
    New-ZipFixture (Join-Path $seed 'portable-project.zip')
    New-ZipFixture (Join-Path $root 'native-project.zip')
    Test-MountedZipPackage $root '' '' 'native-project.zip' 'write' 'native NTFS'
    New-DirectoryNotifySeed $seed 'notify-write'
    New-DirectoryNotifySeed $seed 'notify-remount'
    New-LockedSaveSeed $seed 'save-lock-write'
    New-LockedSaveSeed $seed 'save-lock-remount'
    foreach ($phase in @('write', 'remount')) {
        [IO.File]::WriteAllText((Join-Path $seed "first-copy-lock-$phase.bin"), ('0' * 64))
        [IO.File]::WriteAllText((Join-Path $seed "delete-on-close-$phase.txt"), 'factory')
        $retained = [IO.Directory]::CreateDirectory((Join-Path $seed "retained-dir-$phase-merged")).FullName
        [IO.File]::WriteAllText((Join-Path $retained 'first.txt'), 'first')
        $retainedNested = [IO.Directory]::CreateDirectory((Join-Path $seed "retained-dir-$phase-merged-parent\child")).FullName
        [IO.File]::WriteAllText((Join-Path $retainedNested 'first.txt'), 'first')
    }
    foreach ($writeMode in 0,1) {
        [IO.File]::WriteAllText((Join-Path $seed "write-mode-file-$writeMode"), 'lower mode file')
        $modeDir = [IO.Directory]::CreateDirectory((Join-Path $seed "write-mode-dir-$writeMode")).FullName
        [IO.File]::WriteAllText((Join-Path $modeDir 'child.txt'), 'lower mode child')
    }
    $lateTarget = Join-Path $seed 'rename-late-target'
    $null = [IO.Directory]::CreateDirectory($lateTarget)
    [IO.File]::WriteAllText((Join-Path $lateTarget 'from-lower.txt'), 'lower destination')
    $eaView = Join-Path $seed 'ea-directory-view'
    $null = [IO.Directory]::CreateDirectory((Join-Path $eaView 'sub'))
    [IO.File]::WriteAllText((Join-Path $eaView 'file.bin'), 'lower EA size fixture')
    [IO.File]::WriteAllText((Join-Path $eaView 'CaseNeedle.TxT'), 'case preservation fixture')
    $unicodeMerge = Join-Path $seed 'unicode-merge'
    $null = [IO.Directory]::CreateDirectory($unicodeMerge)
    [IO.File]::WriteAllText((Join-Path $unicodeMerge 'Étage.txt'), 'lower Unicode')
    # Same folded 32-bit FNV hash as collision-lge63m.txt in the upper fixture.
    [IO.File]::WriteAllText((Join-Path $unicodeMerge 'collision-o2zotx.txt'), 'lower collision')
    [IO.File]::WriteAllText((Join-Path $unicodeMerge 'Ömega.txt'), 'hidden lower Unicode')
    [IO.File]::WriteAllText((Join-Path $unicodeMerge 'Café.txt'), 'composed')
    [IO.File]::WriteAllText((Join-Path $unicodeMerge "Cafe$([char]0x0301).txt"), 'decomposed')
    [IO.File]::WriteAllText((Join-Path $seed 'id-copy-live.txt'), 'l')
    foreach ($phase in @('write', 'remount')) {
        $cacheDir = Join-Path $seed "dir-cache-$phase"
        $null = [IO.Directory]::CreateDirectory($cacheDir)
        for ($i = 1; $i -lt 12; $i += 2) {
            [IO.File]::WriteAllBytes((Join-Path $cacheDir ('cached{0:D2}.txt' -f $i)), [byte[]]::new($i + 1))
        }
    }
    foreach ($name in @('dir-copy-abort', 'dir-copy-published')) {
        $dir = Join-Path $seed $name
        $null = [IO.Directory]::CreateDirectory($dir)
        [IO.File]::WriteAllText((Join-Path $dir 'child.txt'), 'lower child')
    }
    [IO.File]::WriteAllText((Join-Path $seed 'acl-data-copy.txt'), 'lower')
    [IO.File]::WriteAllText((Join-Path $seed 'delete-on-close-upper-reader.txt'), 'masked factory')
    [IO.File]::WriteAllText((Join-Path $seed 'acl-edit.txt'), 'file data unchanged')
    $null = [IO.Directory]::CreateDirectory((Join-Path $seed 'acl-edit-dir'))
    [IO.File]::WriteAllText((Join-Path $seed 'acl-edit-dir\child.txt'), 'lower child unchanged')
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
    [IO.File]::WriteAllText((Join-Path $seed 'rename-handle-src\child.txt'), 'lower directory child')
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
    foreach ($name in @('delete-staged', 'delete-staged-recovered')) {
        $null = [IO.Directory]::CreateDirectory((Join-Path $seed $name))
        [IO.File]::WriteAllText((Join-Path $seed "$name\child.txt"), 'hidden lower child')
    }
    $data = [byte[]]::new(1MB + 17)
    $data[0] = 37
    $data[$data.Length - 1] = 99
    foreach ($scenario in @('success', 'error', 'collision', 'abort')) {
        [IO.File]::WriteAllBytes((Join-Path $seed "atomic-$scenario.bin"), $data)
    }

    $winfspZip = Join-Path $root $WinFspArchive
    $winfspSuite = Join-Path $root 'winfsp-suite'
    Get-VerifiedDownload -Uri "https://github.com/winfsp/winfsp/releases/download/$WinFspVersion/$WinFspArchive" -Path $winfspZip -Sha256 $WinFspSha256
    Expand-Archive -LiteralPath $winfspZip -DestinationPath $winfspSuite
    $env:PATH = "$bin;$env:PATH"

    & $copyProbe '--console-close-handler'
    if ($LASTEXITCODE -ne 0) { throw 'Console close handler did not wait for unmount completion' }
    Write-Host 'PASS CTRL_CLOSE handler waits for unmount completion'

    $shutdownLower = [IO.Directory]::CreateDirectory((Join-Path $root 'shutdown-lower')).FullName
    [IO.File]::WriteAllText((Join-Path $shutdownLower 'shutdown-seed.txt'), '0')
    foreach ($mount in @((Join-Path $root 'shutdown-mount'), 'O:')) {
        $mode = if ($mount -eq 'O:') { 'drive' } else { 'directory' }
        $shutdownUpper = [IO.Directory]::CreateDirectory((Join-Path $root "shutdown-upper-$mode")).FullName
        for ($cycle = 1; $cycle -le 2; $cycle++) {
            $prior = [string]($cycle - 1)
            $next = [string]$cycle
            & $copyProbe '--graceful-shutdown' $overlayExe $shutdownUpper $shutdownLower $mount $prior $next
            if ($LASTEXITCODE -ne 0) { throw "Graceful shutdown failed at $mount on cycle $cycle" }
            if ([IO.File]::ReadAllText((Join-Path $shutdownUpper 'shutdown-seed.txt')) -cne $next -or
                [IO.File]::ReadAllText((Join-Path $shutdownLower 'shutdown-seed.txt')) -cne '0') {
                throw "Mounted write did not stay in the upper at $mount on cycle $cycle"
            }
        }
        Write-Host "PASS graceful CTRL_BREAK unmount preserves upper writes across remount / $mode"

        & $copyProbe '--headless-mount' $overlayExe $shutdownUpper $shutdownLower $mount '2' '3'
        if ($LASTEXITCODE -ne 0) { throw "No-window launcher failed at $mount" }
        if ([IO.File]::ReadAllText((Join-Path $shutdownUpper 'shutdown-seed.txt')) -cne '3' -or
            [IO.File]::ReadAllText((Join-Path $shutdownLower 'shutdown-seed.txt')) -cne '0') {
            throw "No-window launcher write did not stay in the upper at $mount"
        }
        Write-Host "PASS CREATE_NO_WINDOW mount, write, and launcher stop / $mode"

        & $copyProbe '--detached-mount' $overlayExe $shutdownUpper $shutdownLower $mount '3' '4'
        if ($LASTEXITCODE -ne 0) { throw "Detached launcher or remount failed at $mount" }
        & $copyProbe '--graceful-shutdown' $overlayExe $shutdownUpper $shutdownLower $mount '4' '5'
        if ($LASTEXITCODE -ne 0) { throw "Could not reuse $mount after detached launcher stop" }
        if ([IO.File]::ReadAllText((Join-Path $shutdownUpper 'shutdown-seed.txt')) -cne '5' -or
            [IO.File]::ReadAllText((Join-Path $shutdownLower 'shutdown-seed.txt')) -cne '0') {
            throw "Detached-launcher remount write did not stay in the upper at $mount"
        }
        Write-Host "PASS DETACHED_PROCESS mount and reuse after launcher stop / $mode"
    }
    $winfspTestExe = Join-Path $winfspSuite 'winfsp-tests-x64.exe'
    function Test-DirectStreamOverwrite([string] $Mount, [string] $Label) {
        $work = Join-Path $Mount 'stream-overwrite-control'
        [IO.Directory]::CreateDirectory($work) | Out-Null
        Write-Host "Direct stream overwrite control: $Label"
        Push-Location -LiteralPath $work
        try {
            & $winfspTestExe --external --case-insensitive-cmp '+stream_create_overwrite_test'
            if ($LASTEXITCODE -ne 0) { throw "Direct stream overwrite failed on ${Label}: $LASTEXITCODE" }
        } finally { Pop-Location }
    }
    $notifyControl = Join-Path $root 'native-notify-control'
    New-DirectoryNotifySeed $notifyControl 'notify-write'
    Test-DirectoryNotify $notifyControl '' '' 'notify-write' $copyProbe 'native NTFS'
    $saveLockControl = Join-Path $root 'native-save-lock-control'
    New-LockedSaveSeed $saveLockControl 'save-lock-write'
    Test-LockedConfigSave $saveLockControl '' '' 'save-lock-write' $copyProbe 'native NTFS'
    $nativeSharedSaveStatus = Test-ConfigSharedReader $saveLockControl '' '' 'save-lock-write' $copyProbe 'native NTFS'
    [IO.File]::WriteAllText((Join-Path $saveLockControl 'first-copy-lock-write.bin'), ('0' * 64))
    Test-FirstCopyRangeLock $saveLockControl '' '' 'first-copy-lock-write.bin' $copyProbe 'native NTFS'
    [IO.File]::WriteAllText((Join-Path $saveLockControl 'delete-on-close-write.txt'), 'factory')
    Test-MountedDeleteOnClose $saveLockControl '' '' $copyProbe 'write' 'native NTFS'
    $retainedNativeParentStatus = Test-RetainedDirectoryRename $saveLockControl '' $copyProbe 'write' 'native NTFS'
    Test-DirectStreamOverwrite $root 'NTFS'
    Invoke-Memfs 'memfs-stream-control' -Body { param($Upper) Test-DirectStreamOverwrite $Upper 'MemFS' }
    Test-RestrictedUpper
    if ($Posix) { Test-NativePosixControl $root $winfspTestExe $copyProbe }

    $archive = Join-Path $root $DwarfsArchive
    Get-VerifiedDownload -Uri "https://github.com/mhx/dwarfs/releases/download/$DwarfsVersion/$DwarfsArchive" -Path $archive -Sha256 $DwarfsSha256
    $dwarfsTools = Join-Path $root 'dwarfs-tools'
    & 7z x $archive "-o$dwarfsTools" -y
    if ($LASTEXITCODE -ne 0) { throw "DwarFS archive extraction failed: $LASTEXITCODE" }
    $dwarfsExe = @(Get-ChildItem -LiteralPath $dwarfsTools -Recurse -File -Filter 'dwarfs.exe')
    $mkdwarfsExe = @(Get-ChildItem -LiteralPath $dwarfsTools -Recurse -File -Filter 'mkdwarfs.exe')
    if ($dwarfsExe.Count -ne 1 -or $mkdwarfsExe.Count -ne 1) {
        throw 'Expected one dwarfs.exe and one mkdwarfs.exe in the pinned archive'
    }

    # Shared string prefix, but a distinct sibling path, not a nested root.
    $ntfsUpper = Join-Path $root 'ntfs-lower-upper'
    $dwarfsUpper = Join-Path $root 'dwarfs-ntfs-upper'
    $null = [IO.Directory]::CreateDirectory($ntfsUpper)
    $null = [IO.Directory]::CreateDirectory($dwarfsUpper)
    $probeParents = [IO.Directory]::CreateDirectory((Join-Path $seed 'batch-parent\a\b\c\d')).FullName
    [IO.File]::WriteAllText((Join-Path $probeParents 'entry.txt'), 'batch parent fixture')
    $ntfsLower = Join-Path $root 'ntfs-lower'
    Copy-Item -LiteralPath $seed -Destination $ntfsLower -Recurse
    New-RelativeLinkFixture $ntfsLower
    New-LowerNativeJunctionFixture $ntfsLower $copyProbe
    New-LowerLinkSecurityFixture $ntfsLower $copyProbe
    New-NtfsLinkMetadataFixture $ntfsLower $copyProbe
    New-PosixNtfsFixture $ntfsLower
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
    & $copyProbe --handle-metadata (Join-Path $ntfsLower 'ea-copy-probe.bin') short
    if ($LASTEXITCODE -ne 0) { throw "Held metadata fast path / fallback failed: $LASTEXITCODE" }
    $metadataDir = Join-Path $root 'handle-metadata-long'
    foreach ($index in 1..6) {
        $metadataDir = Join-Path $metadataDir ("$index" + ('x' * 180))
    }
    $null = [IO.Directory]::CreateDirectory($metadataDir)
    $metadataFile = Join-Path $metadataDir 'sample.bin'
    [IO.File]::WriteAllText($metadataFile, 'metadata')
    & $copyProbe --handle-metadata $metadataFile long
    if ($LASTEXITCODE -ne 0) { throw "Held metadata long-name fallback failed: $LASTEXITCODE" }
    Write-Host 'PASS held metadata fast path and unsupported, short, and long-name fallback'
    Assert-NativeEa 'set' (Join-Path $ntfsLower 'ea-directory-view\file.bin')
    Assert-NativeEa 'set' (Join-Path $ntfsLower 'ea-directory-view\sub')
    $eaDirProbe = [IO.Directory]::CreateDirectory((Join-Path $ntfsLower 'ea-copy-dir-probe')).FullName
    Assert-NativeEa 'set' $eaDirProbe
    foreach ($name in @('directory-ads', 'dir-copy-abort', 'dir-copy-published', 'acl-edit-dir')) {
        Assert-NativeEa 'set' (Join-Path $ntfsLower $name)
    }
    # An explicit inheritable deny, distinct from the runner's inherited ACL.
    $aclFixture = Join-Path $ntfsLower 'dir-copy-published'
    $fixtureAcl = Get-Acl -LiteralPath $aclFixture
    $guests = [Security.Principal.SecurityIdentifier]::new('S-1-5-32-546')
    $rule = [Security.AccessControl.FileSystemAccessRule]::new(
        $guests, 'CreateFiles', 'ContainerInherit,ObjectInherit', 'None', 'Deny')
    $fixtureAcl.AddAccessRule($rule)
    Set-Acl -LiteralPath $aclFixture -AclObject $fixtureAcl
    [IO.File]::WriteAllText((Join-Path $aclFixture 'acl-lower-control-file'), 'native lower control')
    $null = [IO.Directory]::CreateDirectory((Join-Path $aclFixture 'acl-lower-control-directory'))
    & $copyProbe --whiteout-path-layout
    if ($LASTEXITCODE -ne 0) { throw "Whiteout path span/long buffer spelling changed: $LASTEXITCODE" }
    Write-Host 'PASS whiteout path layout for rooted paths, ancestor spans, and long paths'
    & $copyProbe $ntfsLower $ntfsUpper 'copy-short-read-grow'
    if ($LASTEXITCODE -ne 0) { throw "Dense copy-up short-read/growth check failed: $LASTEXITCODE" }
    Write-Host 'PASS dense copy-up preserves bytes after a short read and source growth'
    & $copyProbe $ntfsLower $ntfsUpper 'copy-ea-failure-retry'
    if ($LASTEXITCODE -ne 0) { throw "NTFS EA failure/retry check failed: $LASTEXITCODE" }
    Write-Host 'PASS File and directory EA errors leave no upper entry; retry preserves EA on NTFS'
    $failures = [Collections.Generic.List[string]]::new()
    try { Invoke-LayerCase $ntfsLower $ntfsUpper 'ntfs-ntfs' -NtfsFixtures }
    catch { $failures.Add("NTFS / NTFS: $($_.Exception.GetBaseException().Message)") }

    try { Test-CompressedSparseUpper $root $overlayExe $ntfsLower $copyProbe }
    catch { $failures.Add("NTFS compressed upper: $($_.Exception.GetBaseException().Message)") }

    # The Windows mkdwarfs default owner can map to no usable Windows SID.
    # Preserve this restrictive case separately; never loosen the runtime ACL.
    $restrictiveImage = Join-Path $root 'restrictive.dwarfs'
    & $mkdwarfsExe[0].FullName -i $seed -o $restrictiveImage
    if ($LASTEXITCODE -ne 0) { throw 'Could not pack restrictive DwarFS fixture' }
    $restrictiveHash = (Get-FileHash -LiteralPath $restrictiveImage).Hash
    $restrictiveMount = Join-Path $root 'restrictive-lower'
    $restrictiveUpper = Join-Path $root 'restrictive-upper'
    $null = [IO.Directory]::CreateDirectory($restrictiveUpper)
    $dwarfs = Start-Filesystem $dwarfsExe[0].FullName @($restrictiveImage, 'restrictive-lower', '-o', 'case_insensitive')
    try {
        Wait-Path (Join-Path $restrictiveMount 'config.txt') $dwarfs
        Invoke-LayerCase $restrictiveMount $restrictiveUpper 'dwarfs-restrictive-ntfs' -DeniedOnly -BatchLowerParents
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

    Test-DwarfsLargeFile $root $overlayExe $dwarfsExe[0].FullName $mkdwarfsExe[0].FullName $copyProbe $owner $group
    Test-PackagedDwarfsApp $root $overlayExe $dwarfsExe[0].FullName $mkdwarfsExe[0].FullName $owner $group $copyProbe

    New-RelativeLinkFixture $seed
    New-LowerLinkSecurityFixture $seed
    $image = Join-Path $root 'fixture.dwarfs'
    & $mkdwarfsExe[0].FullName -i $seed -o $image "--set-owner=$owner" "--set-group=$group" '--chmod=u+w'
    if ($LASTEXITCODE -ne 0) { throw 'mkdwarfs failed' }
    $hash = (Get-FileHash -LiteralPath $image).Hash
    $dwarfsMount = Join-Path $root 'dwarfs-lower'
    $dwarfsReady = Join-Path $dwarfsMount 'config.txt'
    $dwarfs = Start-Filesystem $dwarfsExe[0].FullName @($image, 'dwarfs-lower', '-o', 'case_insensitive')
    try {
        Wait-Path $dwarfsReady $dwarfs
        & $copyProbe --parent-batch $dwarfsMount $dwarfsUpper '\batch-parent\a\b\c\d\entry.txt' lower-only
        if ($LASTEXITCODE -ne 0) { throw "DwarFS native parent batching query failed: $LASTEXITCODE" }
        $batchProbeUpper = Join-Path $dwarfsUpper 'batch-parent'
        $null = [IO.Directory]::CreateDirectory((Join-Path $batchProbeUpper 'a'))
        try {
            & $copyProbe --parent-batch $dwarfsMount $dwarfsUpper '\batch-parent\a\b\c\d\entry.txt' mixed
            if ($LASTEXITCODE -ne 0) { throw "DwarFS native mixed-parent batching query failed: $LASTEXITCODE" }
        } finally {
            [IO.Directory]::Delete($batchProbeUpper, $true)
        }
        Write-Host 'PASS DwarFS native ancestor-chain query on lower-only and mixed paths'
        Assert-Pristine $dwarfsMount
        Test-DeepAncestorModePair $overlayExe $root $dwarfsMount
        try { Invoke-LayerCase $dwarfsMount $dwarfsUpper 'dwarfs-ntfs' -BatchLowerParents }
        catch { $failures.Add("DwarFS / NTFS: $($_.Exception.GetBaseException().Message)") }

        foreach ($session in @('live', 'restarted')) {
            try {
                Invoke-Memfs 'memfs-upper' -Body {
                    param($Upper)
                    Invoke-LayerCase $dwarfsMount $Upper "dwarfs-memfs-$session" -BatchLowerParents -FreshOnly:($session -eq 'restarted')
                    if ($session -eq 'live') {
                        & $copyProbe $ntfsLower $Upper 'copy-stream-success'
                        if ($LASTEXITCODE -ne 0) { throw "Could not preserve NTFS streams on MemFS upper: $LASTEXITCODE" }
                        Assert-BackingStreams $Upper
                        Write-Host 'PASS NTFS named streams copied into MemFS backing upper'
                        Test-MemfsSparseFallback $root $overlayExe $ntfsLower $Upper $copyProbe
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
    $benchWatch = [Diagnostics.Stopwatch]::StartNew()
    $portable = @{
        OverlayPath = $overlayExe
        Dwarfs = $dwarfsExe[0].FullName
        MkDwarfs = $mkdwarfsExe[0].FullName
        FixtureOwner = $owner
        FixtureGroup = $group
        WorkDir = (Join-Path $root 'portable-app')
    }
    if ($BenchmarkScope -in @('core', 'full')) {
        $portable.Sdk = $sdk
        $portable.ExtendedTrace = ($BenchmarkScope -eq 'full')
        $portable.ResultPath = Join-Path $env:GITHUB_WORKSPACE 'windows-mount-bench.profile-portable-app.csv'
    }
    if ($BenchmarkScope -in @('full', 'copy-up')) {
        $portable.Sdk = $sdk
        $portable.LazyTracePath = Join-Path $env:GITHUB_WORKSPACE 'windows-mount-bench.profile-portable-lazy-save.csv'
    }
    if ($CiSummary) { $portable.CheckReport = $CiSummary.Portable }
    & (Join-Path $PSScriptRoot 'overlay/portable-app.ps1') @portable

    if ($BenchmarkScope -in @('core', 'full')) {
        & (Join-Path $PSScriptRoot 'benchmark/mount.ps1') -Extended:($BenchmarkScope -eq 'full') -OverlayPath $overlayExe -BenchmarkSummary $CiSummary.Benchmark `
            -Dwarfs $dwarfsExe[0].FullName -MkDwarfs $mkdwarfsExe[0].FullName -Sdk $sdk -FixtureOwner $owner `
            -WorkDir (Join-Path $root 'benchmark') -ResultPath (Join-Path $env:GITHUB_WORKSPACE 'windows-mount-bench.csv')
    }
    if ($BenchmarkScope -eq 'full') {
        & (Join-Path $PSScriptRoot 'benchmark/copy-buffer.ps1') -OverlayPath $overlayExe `
            -Dwarfs $dwarfsExe[0].FullName -MkDwarfs $mkdwarfsExe[0].FullName -Sdk $sdk -FixtureOwner $owner `
            -WorkDir (Join-Path $root 'buffer-benchmark') `
            -ResultPath (Join-Path $env:GITHUB_WORKSPACE 'windows-mount-bench.profile-buffer-sweep.csv')
        & (Join-Path $PSScriptRoot 'benchmark/upper-parent-query.ps1') -Probe $copyProbe `
            -WorkDir (Join-Path $root 'upper-parent-benchmark') `
            -ResultPath (Join-Path $env:GITHUB_WORKSPACE 'windows-mount-bench.profile-upper-parent-query.csv')
    }
    if ($BenchmarkScope -in @('full', 'copy-up')) {
        & (Join-Path $PSScriptRoot 'benchmark/copy-up-open.ps1') -Sdk $sdk -OverlayPath $overlayExe -Probe $copyProbe -Dwarfs $portable.Dwarfs `
            -MkDwarfs $portable.MkDwarfs -FixtureOwner $owner -FixtureGroup $group `
            -WorkDir (Join-Path $root 'copy-up-open') `
            -ResultPath (Join-Path $env:GITHUB_WORKSPACE 'windows-mount-bench.profile-copy-up-open.csv')
    }
    if ($BenchmarkScope -in @('full', 'small-io')) {
        & (Join-Path $PSScriptRoot 'benchmark/small-io.ps1') -Sdk $sdk -Dwarfs $portable.Dwarfs `
            -MkDwarfs $portable.MkDwarfs -FixtureOwner $owner -FixtureGroup $group `
            -WorkDir (Join-Path $root 'small-io') `
            -ResultPath (Join-Path $env:GITHUB_WORKSPACE 'windows-mount-bench.profile-small-io.csv')
    }
    if ($BenchmarkScope -in @('full', 'large-directory', 'dwarfs-directory-hash')) {
        $compareHash = $BenchmarkScope -eq 'dwarfs-directory-hash'
        $resultName = if ($compareHash) { 'dwarfs-directory-hash' } else { 'large-directory' }
        & (Join-Path $PSScriptRoot 'benchmark/large-directory.ps1') -OverlayPath $overlayExe -Dwarfs $portable.Dwarfs -Sdk $sdk -CompareHash:$compareHash `
            -MkDwarfs $portable.MkDwarfs -FixtureOwner $owner -FixtureGroup $group `
            -WorkDir (Join-Path $root 'large-directory') `
            -ResultPath (Join-Path $env:GITHUB_WORKSPACE "windows-mount-bench.profile-$resultName.csv")
    }
    if ($BenchmarkScope -in @('directory-names', 'directory-entry-init')) {
        $entryInit = $BenchmarkScope -eq 'directory-entry-init'
        & (Join-Path $PSScriptRoot 'benchmark/directory-names.ps1') -Sdk $sdk -EntryInit:$entryInit `
            -WorkDir (Join-Path $root 'directory-names') `
            -ResultPath (Join-Path $env:GITHUB_WORKSPACE "windows-mount-bench.profile-$BenchmarkScope.csv")
    }
    if ($BenchmarkScope -ne 'none' -and $CiSummary) {
        $CiSummary.Benchmark.PortableAndBenchmarkSeconds = $benchWatch.Elapsed.TotalSeconds
    }
} finally {
    Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
}
