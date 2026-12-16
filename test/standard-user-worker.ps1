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

function Test-UserOverlay($Lower, $Mode, $Label) {
    $upper = [IO.Directory]::CreateDirectory((Join-Path $root "$Label-$Mode-upper")).FullName
    $point = if ($Mode -eq 'Drive') { $testDrive } else { Join-Path $root "$Label-user-view" }
    $view = if ($Mode -eq 'Drive') { "$point\" } else { $point }
    $ready = [IO.Path]::Combine($view, $leaf)
    foreach ($pass in @('save', 'remount')) {
        $process = Start-Filesystem $overlay @('-l', $Lower, '-u', $upper, '-m', $point)
        try {
            Wait-Path $ready $process
            if ($pass -eq 'save') {
                Invoke-PackagedApp $view @('factory', 'standard-user-saved') "$Label / $Mode / $pass" -CaptureError
            } else {
                Invoke-PackagedApp $view @('standard-user-saved', '-') "$Label / $Mode / $pass" -CaptureError
            }
        } finally {
            Stop-Filesystem $process
        }
        Wait-Path $ready $null -Unmounted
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
