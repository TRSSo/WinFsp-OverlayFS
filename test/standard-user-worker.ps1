[CmdletBinding()]
param([Parameter(Mandatory)] [string] $ExpectedSid)

$ErrorActionPreference = 'Stop'
$root = $PSScriptRoot
. (Join-Path $root 'mount-process.ps1')
. (Join-Path $root 'packaged-app.ps1')
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
try {
    if ($identity.User.Value -ne $ExpectedSid -or
        $identity.Groups.Value -contains 'S-1-5-32-544' -or
        [Security.Principal.WindowsPrincipal]::new($identity).IsInRole('Administrator')) {
        throw 'The worker must run as the temporary local standard user, not an administrator'
    }
} finally {
    $identity.Dispose()
}
Write-Host 'PASS Windows worker has the temporary user SID and no Administrators membership'

$results = [Collections.Generic.List[object]]::new()
$staged = Join-Path $root 'factory-seed'
$factory = Join-Path $root 'factory'
$overlay = Join-Path $root 'ovlfs.exe'
$passthrough = Join-Path $root 'passthrough-x64.exe'
$driverBin = Join-Path ([Environment]::GetEnvironmentVariable('ProgramFiles(x86)')) 'WinFsp\bin'
$leaf = 'packaged-app\ovl-fixture.exe'
$used = [IO.DriveInfo]::GetDrives().Name
$available = @([char[]]'QRSUVWXYZ' | ForEach-Object { ([string]$_ + ':') } |
    Where-Object { "$_\" -notin $used })
if ($available.Count -lt 2) { throw 'Need two unused drive letters in the standard-user session' }
$testDrive = $available[0]
$imageDrive = $available[1]

function Invoke-UserCase($Backend, $Phase, [scriptblock] $Body) {
    $row = [pscustomobject]@{ Backend = "Standard user: $Backend"; Phase = $Phase; Status = 'Passed'; Errors = @() }
    try {
        & $Body
        Write-Host "PASS standard-user $Backend / $Phase"
    } catch {
        $row.Status = 'Failed'
        $row.Errors = @($_.Exception.GetBaseException().Message)
        Write-Host "FAIL standard-user $Backend / $Phase : $($row.Errors -join '; ')"
    } finally {
        $results.Add($row)
    }
}

function Copy-UserOwnedFixture($Destination) {
    # Write fresh files as this user rather than carrying the elevated seed's owner/DACL.
    foreach ($source in Get-ChildItem -LiteralPath $staged -Recurse -File) {
        $relative = [IO.Path]::GetRelativePath($staged, $source.FullName)
        $target = [IO.Path]::Combine($Destination, $relative)
        $null = [IO.Directory]::CreateDirectory([IO.Path]::GetDirectoryName($target))
        [IO.File]::WriteAllBytes($target, [IO.File]::ReadAllBytes($source.FullName))
    }
    $config = [IO.Path]::Combine($Destination, 'packaged-app', 'settings.ini')
    $owner = (Get-Acl -LiteralPath $config).GetOwner([Security.Principal.SecurityIdentifier])
    if ($owner.Value -ne $ExpectedSid) { throw 'The standard-user data fixture is not owned by the worker account' }
}

Add-Type -Namespace OverlayStandardUser -Name RenameNative -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode, SetLastError = true)]
public static extern bool MoveFileEx(string source, string target, uint flags);
'@

Add-Type -Namespace OverlayStandardUser -Name VolumeNative -MemberDefinition @'
[System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode, SetLastError = true)]
public static extern Microsoft.Win32.SafeHandles.SafeFileHandle CreateFile(string name,
    uint access, uint share, System.IntPtr security, uint disposition, uint flags, System.IntPtr template);
[System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode, SetLastError = true)]
public static extern uint GetFinalPathNameByHandle(Microsoft.Win32.SafeHandles.SafeFileHandle file,
    System.Text.StringBuilder name, uint capacity, uint flags);
[System.Runtime.InteropServices.DllImport("kernel32.dll")]
public static extern uint GetLogicalDrives();
'@

function Test-UserMemfsDeviceRoot {
    $memMount = Join-Path $root 'memfs-device-mount'
    $view = Join-Path $root 'memfs-device-view'
    $lower = [IO.Directory]::CreateDirectory((Join-Path $root 'memfs-device-lower')).FullName
    $lowerFile = Join-Path $lower 'seed.txt'
    $viewFile = Join-Path $view 'seed.txt'
    [IO.File]::WriteAllText($lowerFile, 'seed')
    $drives = [OverlayStandardUser.VolumeNative]::GetLogicalDrives()
    $memfs = Start-Filesystem (Join-Path $driverBin 'memfs-x64.exe') @('-i', '-m', $memMount)
    try {
        # Publication of a directory mount does not imply the dispatcher is ready.
        $timer = [Diagnostics.Stopwatch]::StartNew()
        do {
            try {
                $entries = [IO.Directory]::EnumerateFileSystemEntries($memMount).GetEnumerator()
                try { $null = $entries.MoveNext() } finally { $entries.Dispose() }
                break
            } catch [IO.IOException] {
                if ($memfs.HasExited -or $timer.ElapsedMilliseconds -ge 15000) { throw }
                Start-Sleep -Milliseconds 25
            }
        } while ($true)
        $h = [OverlayStandardUser.VolumeNative]::CreateFile($memMount, 0x80, 7,
            [IntPtr]::Zero, 3, 0x02000000, [IntPtr]::Zero)
        try {
            if ($h.IsInvalid) { throw 'Could not open the MemFS directory mount.' }
            $name = [Text.StringBuilder]::new(512)
            $length = [OverlayStandardUser.VolumeNative]::GetFinalPathNameByHandle($h, $name, $name.Capacity, 2)
            if ($length -eq 0 -or $length -ge $name.Capacity) { throw 'Could not resolve the MemFS NT volume name.' }
        } finally { $h.Dispose() }
        $device = $name.ToString().TrimEnd('\')
        if ($device -notmatch '^\\Device\\Volume\{[0-9a-f-]+\}$') { throw 'Expected a WinFsp disk volume root.' }
        $upper = '\\?\GLOBALROOT' + $device + '\'

        $process = Start-Filesystem $overlay @('-l', $lower, '-u', $upper, '-m', $view)
        try {
            Wait-Path $viewFile $process
            [IO.File]::AppendAllText($viewFile, '-upper')
            $renamed = Join-Path $view 'renamed.txt'
            [IO.File]::Move($viewFile, $renamed)
            $upperFile = Join-Path $memMount 'renamed.txt'
            if ([IO.File]::ReadAllText($renamed) -cne 'seed-upper' -or
                [IO.File]::ReadAllText($upperFile) -cne 'seed-upper' -or
                [IO.File]::ReadAllText($lowerFile) -cne 'seed' -or [IO.File]::Exists($viewFile)) {
                throw 'Device-root upper did not preserve lower data and copy-up semantics.'
            }
            [IO.File]::Delete($renamed)
            if ([IO.File]::Exists($renamed) -or [IO.File]::Exists($upperFile) -or
                [OverlayStandardUser.VolumeNative]::GetLogicalDrives() -ne $drives) {
                throw 'Delete failed or mounting unexpectedly allocated a drive letter.'
            }
        } finally { Stop-Filesystem $process }
        Wait-Path $view $null -Unmounted -Directory

        # The directory mount and the device path are aliases of the same volume.
        $alias = Join-Path $root 'memfs-device-alias-check'
        $process = Start-Filesystem $overlay @('-l', $memMount, '-u', $upper, '-m', $alias) -CaptureError
        try {
            if (!$process.WaitForExit(5000) -or $process.ExitCode -ne 1 -or
                $process.StandardError.ReadToEnd() -notmatch '\b87\b' -or [IO.Directory]::Exists($alias)) {
                throw 'OverlayFS did not reject the two aliases of one backing root.'
            }
        } finally { Stop-Filesystem $process }
    } finally { Stop-Filesystem $memfs }
    Wait-Path $memMount $null -Unmounted -Directory
}

function Test-UserOverlay($Lower, $Mode, $Label) {
    $upper = [IO.Directory]::CreateDirectory((Join-Path $root "$Label-$Mode-upper")).FullName
    $point = if ($Mode -eq 'Drive') { $testDrive } else { Join-Path $root "$Label-user-view" }
    $view = if ($Mode -eq 'Drive') { "$point\" } else { $point }
    $ready = [IO.Path]::Combine($view, $leaf)
    $source = 'packaged-app\owner-rename.txt'
    $target = 'packaged-app\owner-renamed.txt'
    if ($Label -eq 'dwarfs') {
        $owner = (Get-Acl -LiteralPath ([IO.Path]::Combine($Lower, $source))).GetOwner([Security.Principal.SecurityIdentifier])
        if ($owner.Value -ne $ExpectedSid) { throw "DwarFS did not expose the mounting user's owner SID: $($owner.Value)" }
    }
    foreach ($pass in @('save', 'remount')) {
        $process = Start-Filesystem $overlay @('-l', $Lower, '-u', $upper, '-m', $point)
        try {
            Wait-Path $ready $process
            if ($pass -eq 'save') {
                Invoke-PackagedApp $view @('factory', 'standard-user-saved') "$Label / $Mode / $pass" -CaptureError
                if ($Label -eq 'dwarfs' -and
                    ![OverlayStandardUser.RenameNative]::MoveFileEx(
                        [IO.Path]::Combine($view, $source), [IO.Path]::Combine($view, $target), 0)) {
                    $errorCode = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
                    throw "DwarFS mapped-owner lower rename failed: $errorCode"
                }
            } else {
                Invoke-PackagedApp $view @('standard-user-saved', '-') "$Label / $Mode / $pass" -CaptureError
            }
            if ($Label -eq 'dwarfs') {
                if ((Test-Path -LiteralPath ([IO.Path]::Combine($view, $source))) -or
                    [IO.File]::ReadAllText([IO.Path]::Combine($view, $target)) -cne 'mapped-owner fixture') {
                    throw "DwarFS mapped-owner rename was not visible during $pass"
                }
            }
        } finally {
            Stop-Filesystem $process
        }
        Wait-Path $ready $null -Unmounted
    }
    if ($Label -eq 'dwarfs') {
        $published = Join-Path $upper $target
        $owner = (Get-Acl -LiteralPath $published).GetOwner([Security.Principal.SecurityIdentifier])
        if ($owner.Value -ne $ExpectedSid -or
            [IO.File]::ReadAllText([IO.Path]::Combine($Lower, $source)) -cne 'mapped-owner fixture' -or
            (Test-Path -LiteralPath ([IO.Path]::Combine($Lower, $target)))) {
            throw 'DwarFS rename did not preserve the lower name and mapped owner'
        }
        Write-Host "PASS mapped-owner DwarFS lower rename and remount / $Mode"
    }
    foreach ($name in @('settings.ini', 'settings-atomic.ini', 'settings-replaced.ini')) {
        $file = "packaged-app\$name"
        if ([IO.File]::ReadAllText((Join-Path $upper $file)) -cne 'standard-user-saved' -or
            [IO.File]::ReadAllText(([IO.Path]::Combine($Lower, $file))) -cne 'factory') {
            throw "Config did not stay in its writable layer: $name"
        }
    }
    if (Test-Path -LiteralPath (Join-Path $upper $leaf)) { throw 'App launch copied up the executable' }
}

function Test-ForeignOwnerRename {
    $lower = Join-Path $root 'foreign-owner-lower'
    $upper = [IO.Directory]::CreateDirectory((Join-Path $root 'foreign-owner-upper')).FullName
    $source = 'foreign-owner.txt'
    $target = 'foreign-renamed.txt'
    $original = Join-Path $lower $source
    $security = Get-Acl -LiteralPath $original
    $owner = $security.GetOwner([Security.Principal.SecurityIdentifier]).Value
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    try {
        if ($owner -eq $ExpectedSid -or $owner -in $identity.Groups.Value) {
            throw "The foreign-owner fixture must be outside the worker token: $owner"
        }
    } finally { $identity.Dispose() }
    $hash = (Get-FileHash -LiteralPath $original).Hash

    $control = 'owned-control.txt'
    [IO.File]::WriteAllText((Join-Path $lower $control), 'worker-owned')
    $view = "$testDrive\"
    $ready = [IO.Path]::Combine($view, $source)
    $newPath = [IO.Path]::Combine($view, $target)
    $process = Start-Filesystem $overlay @('-l', $lower, '-u', $upper, '-m', $testDrive)
    try {
        Wait-Path $ready $process
        $moved = [OverlayStandardUser.RenameNative]::MoveFileEx($ready, $newPath, 0)
        $errorCode = [Runtime.InteropServices.Marshal]::GetLastWin32Error()
        if ($moved -or $errorCode -ne 1307) {
            throw "Expected ERROR_INVALID_OWNER (1307), got $errorCode, moved=$moved"
        }
        if ((Get-FileHash -LiteralPath $ready).Hash -ne $hash -or (Test-Path -LiteralPath $newPath)) {
            throw 'The failed rename changed the merged namespace'
        }
        $whiteout = "$([char]0xF03A)whiteout$([char]0xF02E)"
        $stage = Join-Path $upper "$([char]0xF03A)copy-up$([char]0xF02E)"
        foreach ($path in @($source, $target, (Join-Path $whiteout $source), (Join-Path $whiteout $target))) {
            if (Test-Path -LiteralPath (Join-Path $upper $path)) {
                throw "The failed rename left upper data or a whiteout: $path"
            }
        }
        if ([IO.Directory]::Exists($stage) -and [IO.Directory]::GetFileSystemEntries($stage).Length) {
            throw 'The failed rename left a staging entry'
        }
        if ((Get-FileHash -LiteralPath $original).Hash -ne $hash -or
            (Get-Acl -LiteralPath $original).Sddl -ne $security.Sddl) {
            throw 'The failed rename changed lower data or security'
        }

        $controlTarget = [IO.Path]::Combine($view, 'owned-renamed.txt')
        if (![OverlayStandardUser.RenameNative]::MoveFileEx([IO.Path]::Combine($view, $control), $controlTarget, 0) -or
            [IO.File]::ReadAllText($controlTarget) -cne 'worker-owned') {
            throw 'Renaming a worker-owned lower file on the same mount failed'
        }
    } finally { Stop-Filesystem $process }
    Wait-Path $ready $null -Unmounted
}

function Test-UserWinFspControl($Mode) {
    $point = if ($Mode -eq 'Drive') { $testDrive } else { Join-Path $root 'user-control-view' }
    $view = if ($Mode -eq 'Drive') { "$point\" } else { $point }
    if ([IO.File]::Exists($passthrough)) {
        $backing = Join-Path $root "passthrough-$Mode"
        Copy-UserOwnedFixture $backing
        $ready = [IO.Path]::Combine($view, $leaf)
        $process = Start-Filesystem $passthrough @('-p', $backing, '-m', $point)
        try {
            Wait-Path $ready $process
            Invoke-PackagedApp $view @('factory', 'standard-user-control') "WinFsp passthrough / $Mode" -CaptureError
        } finally {
            Stop-Filesystem $process
        }
    } else {
        Write-Host 'WinFsp passthrough executable unavailable; using the MemFS mount control'
        $process = Start-Filesystem (Join-Path $driverBin 'memfs-x64.exe') @('-i', '-m', $point)
        $ready = [IO.Path]::Combine($view, 'standard-user-control.txt')
        try {
            $deadline = (Get-Date).AddSeconds(15)
            while (![IO.Directory]::Exists($view)) {
                if ($process.HasExited -or (Get-Date) -ge $deadline) { throw "WinFsp MemFS could not mount $Mode" }
                Start-Sleep -Milliseconds 150
            }
            [IO.File]::WriteAllText($ready, 'control')
            if ([IO.File]::ReadAllText($ready) -cne 'control') { throw 'WinFsp control read-back failed' }
        } finally {
            Stop-Filesystem $process
        }
    }
    Wait-Path $ready $null -Unmounted
}

try {
    Copy-UserOwnedFixture $factory
    Invoke-UserCase 'native NTFS' 'app control' {
        $direct = Join-Path $root 'native-control'
        Copy-UserOwnedFixture $direct
        Invoke-PackagedApp $direct @('factory', 'standard-user-native') 'native NTFS' -CaptureError
        Invoke-PackagedApp $direct @('standard-user-native', '-') 'native NTFS reopen' -CaptureError
    }
    foreach ($mode in @('Directory', 'Drive')) {
        $control = if ([IO.File]::Exists($passthrough)) { 'WinFsp passthrough' } else { 'WinFsp MemFS control' }
        Invoke-UserCase $control $mode { Test-UserWinFspControl $mode }
        Invoke-UserCase 'NTFS to NTFS' $mode { Test-UserOverlay $factory $mode 'ntfs' }
    }

    Invoke-UserCase 'NTFS to NTFS' 'foreign owner rename rollback' { Test-ForeignOwnerRename }
    Invoke-UserCase 'NTFS to MemFS' 'direct device root without a drive letter' { Test-UserMemfsDeviceRoot }

    $lower = "$imageDrive\"
    $lowerReady = [IO.Path]::Combine($lower, $leaf)
    $imageProcess = $null
    try {
        Invoke-UserCase 'DwarFS' 'direct image' {
            $script:imageProcess = Start-Filesystem (Join-Path $root 'dwarfs-bin\dwarfs.exe') @(
                (Join-Path $root 'application.dwarfs'), $imageDrive, '-o', 'case_insensitive,uid=-1,gid=-1'
            )
            Wait-Path $lowerReady $imageProcess
            Invoke-PackagedApp $lower @('factory', '-') 'DwarFS direct' -CaptureError
        }
        if ([IO.File]::Exists($lowerReady)) {
            foreach ($mode in @('Directory', 'Drive')) {
                Invoke-UserCase 'DwarFS to NTFS' $mode { Test-UserOverlay $lower $mode 'dwarfs' }
            }
        } else {
            foreach ($mode in @('Directory', 'Drive')) {
                $results.Add([pscustomobject]@{
                    Backend = 'Standard user: DwarFS to NTFS'; Phase = $mode; Status = 'Not run';
                    Errors = @('Direct DwarFS fixture was not available')
                })
            }
        }
    } finally {
        if ($imageProcess) { Stop-Filesystem $imageProcess }
    }
    Wait-Path $lowerReady $null -Unmounted
} finally {
    ConvertTo-Json -InputObject @($results.ToArray()) -Depth 4 |
        Set-Content -LiteralPath (Join-Path $root 'results.json') -Encoding utf8NoBOM
}
if ($results.Status -contains 'Failed') {
    $diagnostics = foreach ($row in $results | Where-Object Status -eq 'Failed') {
        "$($row.Backend) / $($row.Phase): $($row.Errors -join '; ')"
    }
    throw ($diagnostics -join [Environment]::NewLine)
}
