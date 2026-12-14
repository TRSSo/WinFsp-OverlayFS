[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $OverlayPath,
    [string] $WinFspVersion = $env:WINFSP_VER,
    [string] $WinFspArchive = $env:WINFSP_TESTS_NAME,
    [string] $WinFspSha256 = $env:WINFSP_TESTS_SHA256,
    [string] $DwarfsVersion = $env:DWARFS_VER,
    [string] $DwarfsArchive = $env:DWARFS_NAME,
    [string] $DwarfsSha256 = $env:DWARFS_SHA256
)

$ErrorActionPreference = 'Stop'
if (!$WinFspVersion -or !$WinFspArchive -or !$WinFspSha256 -or
    !$DwarfsVersion -or !$DwarfsArchive -or !$DwarfsSha256) {
    throw 'The pinned WinFsp test and DwarFS release inputs are required'
}
$overlayExe = (Resolve-Path -LiteralPath $OverlayPath).Path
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

function Invoke-OverlayChecks([string] $Mount, [string] $Upper, [string] $Lower) {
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

    # Both short and maximum-length lower names must use one physical directory.
    $leaves = @('short.txt', ('x' * 255))
    $internal = ([string][char]0xF03A) + ([string][char]0xF02E)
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

function Invoke-LayerCase([string] $Lower, [string] $Upper, [string] $Label, [switch] $FreshOnly, [switch] $DeniedOnly, [switch] $DriveSuite) {
    $phases = if ($DeniedOnly) { @('denied') } elseif ($FreshOnly) { @('fresh') } else { @('write', 'remount') }
    foreach ($phase in $phases) {
        # Start the NTFS control on O: for the official suite, then remount
        # the same upper as a directory to check both mount styles.
        $runSuite = $DriveSuite -and $phase -eq 'write'
        $mountPoint = "$Label-mount"
        $mount = Join-Path $root $mountPoint
        if ($runSuite) {
            $mountPoint = 'O:'
            $mount = 'O:\'
            if ([IO.DriveInfo]::GetDrives().Name -contains $mount) { throw 'Test drive O: is already occupied' }
        }
        $visible = [IO.Path]::Combine($mount, 'config.txt')
        $deleted = [IO.Path]::Combine($mount, 'remove-me.txt')
        $added = [IO.Path]::Combine($mount, 'upper-only.txt')
        $trace = Join-Path $root "$Label-$phase.trace"
        $overlay = Start-Filesystem $overlayExe @('-l', $Lower, '-u', $Upper, '-m', $mountPoint, '-d', '-1', '-D', $trace)
        try {
            Wait-Path $visible $overlay
            if ($phase -ne 'remount') { Assert-Pristine $mount }
            if ($phase -eq 'write') {
                [IO.File]::WriteAllText($visible, 'changed')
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
                    throw "Lower ACL did not prevent copy-up: $Label"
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
                    throw "Whiteout did not hide the lower file: $Label / $phase"
                }
            }
            Assert-Pristine $Lower
            Write-Host "PASS $Label / $phase (lower preserved)"
            if ($runSuite) {
                Invoke-OverlayChecks $mount $Upper $Lower
                & (Join-Path $PSScriptRoot 'winfsp-tests.ps1') -Mount $mount -WorkDir $root -Version $WinFspVersion -ArchiveName $WinFspArchive -Sha256 $WinFspSha256
            }
        } catch {
            Write-Host "FAIL $Label / ${phase}: $($_.Exception.GetBaseException().Message)"
            foreach ($file in @($Lower, $Upper, (Join-Path $Lower 'config.txt'), (Join-Path $Upper 'config.txt'), $mount, $visible)) {
                try {
                    $attributes = [IO.File]::GetAttributes($file)
                    $sddl = (Get-Acl -LiteralPath $file).Sddl
                    Write-Host "Metadata [$file] attributes=$attributes ACL=$sddl"
                } catch {
                    Write-Host "Metadata [$file]: $($_.Exception.GetBaseException().Message)"
                }
            }
            if (Test-Path -LiteralPath $trace) { Get-Content -LiteralPath $trace -Tail 45 | Write-Host }
            throw
        } finally {
            Stop-Filesystem $overlay
        }
        Wait-Path $visible $null -Unmounted
    }
}

try {
    $fs = [IO.DriveInfo]::new([IO.Path]::GetPathRoot($seed)).DriveFormat
    if ($fs -ne 'NTFS') { throw "Expected NTFS runner backing volume, got $fs" }
    [IO.File]::WriteAllText((Join-Path $seed 'config.txt'), 'seed')
    [IO.File]::WriteAllText((Join-Path $seed 'remove-me.txt'), 'lower')

    $archive = Join-Path $root $DwarfsArchive
    Get-PinnedFile "https://github.com/mhx/dwarfs/releases/download/$DwarfsVersion/$DwarfsArchive" $archive $DwarfsSha256
    $env:PATH = "$bin;$env:PATH"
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
    $failures = [Collections.Generic.List[string]]::new()
    try { Invoke-LayerCase $ntfsLower $ntfsUpper 'ntfs-ntfs' -DriveSuite }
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

        $memUpper = Join-Path $root 'memfs-upper'
        $memReady = Join-Path $memUpper '.ready'
        foreach ($session in @('live', 'restarted')) {
            $memfs = Start-Filesystem (Join-Path $bin 'memfs-x64.exe') @('-m', 'memfs-upper')
            try {
                $deadline = (Get-Date).AddSeconds(15)
                while (![IO.Directory]::Exists($memUpper)) {
                    if ($memfs.HasExited -or (Get-Date) -ge $deadline) { throw "MemFS mount failed: $session" }
                    Start-Sleep -Milliseconds 150
                }
                if ([IO.File]::Exists((Join-Path $memUpper 'config.txt'))) { throw 'MemFS retained data after restart' }
                [IO.File]::WriteAllText($memReady, 'ready')
                Invoke-LayerCase $dwarfsMount $memUpper "dwarfs-memfs-$session" -FreshOnly:($session -eq 'restarted')
            } catch {
                $failures.Add("DwarFS / MemFS (${session}): $($_.Exception.GetBaseException().Message)")
            } finally {
                Stop-Filesystem $memfs
            }
            Wait-Path $memReady $null -Unmounted
        }
    } finally {
        Stop-Filesystem $dwarfs
    }
    Wait-Path $dwarfsReady $null -Unmounted
    if ((Get-FileHash -LiteralPath $image).Hash -ne $hash) { throw 'DwarFS image changed' }
    Assert-Pristine $seed
    if ($failures.Count) { throw "Mount matrix failures:`n$($failures -join [Environment]::NewLine)" }
} finally {
    Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
}
