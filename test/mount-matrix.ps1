[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$source = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../ovlfs.c')).Path
$root = Join-Path $env:RUNNER_TEMP ("overlay matrix " + [guid]::NewGuid())
$sdk = Join-Path ([Environment]::GetEnvironmentVariable('ProgramFiles(x86)')) 'WinFsp'
$bin = Join-Path $sdk 'bin'
$overlayExe = Join-Path $root 'ovlfs.exe'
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

function Invoke-LayerCase([string] $Lower, [string] $Upper, [string] $Label, [switch] $FreshOnly) {
    $name = "$Label-mount"
    $mount = Join-Path $root $name
    $visible = Join-Path $mount 'config.txt'
    $deleted = Join-Path $mount 'remove-me.txt'
    $added = Join-Path $mount 'upper-only.txt'
    $phases = if ($FreshOnly) { @('fresh') } else { @('write', 'remount') }
    foreach ($phase in $phases) {
        $trace = Join-Path $root "$Label-$phase.trace"
        $overlay = Start-Filesystem $overlayExe @('-l', $Lower, '-u', $Upper, '-m', $name, '-d', '-1', '-D', $trace)
        try {
            Wait-Path $visible $overlay
            if ($phase -ne 'remount') { Assert-Pristine $mount }
            if ($phase -eq 'write') {
                [IO.File]::WriteAllText($visible, 'changed')
                [IO.File]::Delete($deleted)
                [IO.File]::WriteAllText($added, 'new')
            }
            if ($phase -ne 'fresh') {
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

    $msi = Join-Path $root 'winfsp.msi'
    $archive = Join-Path $root 'dwarfs.7z'
    Get-PinnedFile 'https://github.com/winfsp/winfsp/releases/download/v2.2B4/winfsp-2.2.26215.msi' $msi '2ecb5c89405488a95bbd8a01875e02c48534fd37bbdfd84488f7590464d65944'
    Get-PinnedFile 'https://github.com/mhx/dwarfs/releases/download/v0.15.7/dwarfs-0.15.7-Windows-AMD64.7z' $archive '42a22273df41026bf6eb6fd6001797213388430cae5a4b1b08dfaebacf5b1d61'
    $msiLog = Join-Path $root 'winfsp.log'
    $installer = Start-Process msiexec.exe -ArgumentList ('/qn /norestart /i "{0}" ADDLOCAL=F.Developer /l*v "{1}"' -f $msi, $msiLog) -Wait -PassThru
    if ($installer.ExitCode -ne 0) {
        Get-Content -LiteralPath $msiLog -Tail 50 | Write-Host
        throw "WinFsp install failed: $($installer.ExitCode)"
    }
    $env:PATH = "$bin;$env:PATH"
    $dwarfsTools = Join-Path $root 'dwarfs-tools'
    & 7z x $archive "-o$dwarfsTools" -y
    if ($LASTEXITCODE -ne 0) { throw "DwarFS archive extraction failed: $LASTEXITCODE" }
    $dwarfsExe = @(Get-ChildItem -LiteralPath $dwarfsTools -Recurse -File -Filter 'dwarfs.exe')
    $mkdwarfsExe = @(Get-ChildItem -LiteralPath $dwarfsTools -Recurse -File -Filter 'mkdwarfs.exe')
    if ($dwarfsExe.Count -ne 1 -or $mkdwarfsExe.Count -ne 1) {
        throw 'Expected one dwarfs.exe and one mkdwarfs.exe in the pinned archive'
    }
    Push-Location $root
    try {
        & cl.exe /nologo /utf-8 /O2 /W3 /I (Join-Path $sdk 'inc') $source /link "/LIBPATH:$(Join-Path $sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$overlayExe"
        if ($LASTEXITCODE -ne 0) { throw 'OverlayFS build failed' }
    } finally {
        Pop-Location
    }

    $ntfsUpper = Join-Path $root 'ntfs-upper'
    $dwarfsUpper = Join-Path $root 'dwarfs-ntfs-upper'
    $null = [IO.Directory]::CreateDirectory($ntfsUpper)
    $null = [IO.Directory]::CreateDirectory($dwarfsUpper)
    $failures = [Collections.Generic.List[string]]::new()
    try { Invoke-LayerCase $seed $ntfsUpper 'ntfs-ntfs' }
    catch { $failures.Add("NTFS / NTFS: $($_.Exception.GetBaseException().Message)") }

    $image = Join-Path $root 'fixture.dwarfs'
    & $mkdwarfsExe[0].FullName -i $seed -o $image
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
