[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $TargetDir,
    [Parameter(Mandatory)] [string] $OverlaySource
)

$ErrorActionPreference = 'Stop'
$target = (Resolve-Path -LiteralPath $TargetDir).Path
$overlaySourceFile = (Resolve-Path -LiteralPath $OverlaySource).Path
$root = Join-Path $env:RUNNER_TEMP ("win-appimg-e2e " + [guid]::NewGuid())
$sdk = Join-Path ([Environment]::GetEnvironmentVariable('ProgramFiles(x86)')) 'WinFsp'
$bin = Join-Path $sdk 'bin'
$launcherCli = Join-Path $target 'release\win-appimg-cli.exe'
$msi = Join-Path $target 'winfsp.msi'
$zip = Join-Path $target 'dwarfs.7z'
$probe = Join-Path $root 'probe.exe'
$overlayHead = Join-Path $root 'ovlfs-head.exe'
$seed = Join-Path $root 'fixture'
[IO.Directory]::CreateDirectory($seed) | Out-Null

function Start-TestProcess([string] $Exe, [string[]] $Arguments, [string] $Directory) {
    $info = [Diagnostics.ProcessStartInfo]::new($Exe)
    $info.UseShellExecute = $false
    $info.WorkingDirectory = $Directory
    foreach ($argument in $Arguments) { $info.ArgumentList.Add($argument) }
    [Diagnostics.Process]::Start($info)
}

function Stop-TestProcess($Process) {
    if ($Process -and !$Process.HasExited) {
        $Process.Kill($true)
        $null = $Process.WaitForExit(5000)
    }
}

function Wait-Mount($Process, [string] $Path) {
    $deadline = (Get-Date).AddSeconds(15)
    $ready = [IO.Path]::Combine($Path, 'config.txt')
    while (![IO.File]::Exists($ready)) {
        if ($Process.HasExited) { throw "Mount process exited $($Process.ExitCode): $Path" }
        if ((Get-Date) -ge $deadline) { throw "Mount not ready: $Path" }
        Start-Sleep -Milliseconds 200
    }
}

function Invoke-Probe([string] $Exe, [string] $Directory, [string] $Phase, [string] $Label, [switch] $Launcher) {
    $log = Join-Path $root "$Label-$Phase.txt"
    $process = Start-TestProcess $Exe @($Phase, $log) $Directory
    try {
        if (!$process.WaitForExit(25000)) { throw "$Label/$Phase hung before completing" }
        if (!(Test-Path -LiteralPath $log -PathType Leaf)) {
            throw "$Label/$Phase did not launch the fixture (exit $($process.ExitCode))"
        }
        $lines = Get-Content -LiteralPath $log
        Write-Host "=== $Label / $Phase ==="
        $lines | Write-Host
        if ($process.ExitCode -ne 0 -or "$($lines -join ' ')" -notmatch 'result=ok') {
            throw "$Label/$Phase failed (exit $($process.ExitCode))"
        }
        if ($Launcher) {
            $mounted = @($lines | Where-Object { $_.StartsWith('root=') })[0].Substring(5)
            $deadline = (Get-Date).AddSeconds(5)
            while ([IO.Directory]::Exists($mounted) -and (Get-Date) -lt $deadline) {
                Start-Sleep -Milliseconds 100
            }
            if ([IO.Directory]::Exists($mounted)) { throw "Launcher left its mounted directory behind: $mounted" }
        }
    } finally {
        Stop-TestProcess $process
        $process.Dispose()
    }
}

function Assert-Lower([string] $Path) {
    if ([IO.File]::ReadAllText((Join-Path $Path 'config.txt')) -ne 'seed' -or
        [IO.File]::ReadAllText((Join-Path $Path 'remove-me.txt')) -ne 'lower' -or
        [IO.File]::Exists((Join-Path $Path 'upper-only.txt'))) {
        throw "Writable layer modified the lower layer: $Path"
    }
}

function Invoke-DirectOverlay([string] $Lower, [string] $Label) {
    $upper = Join-Path $root "$Label-upper"
    $mount = Join-Path $root "$Label-mount"
    [IO.Directory]::CreateDirectory($upper) | Out-Null
    foreach ($phase in @('write', 'persist')) {
        $overlay = Start-TestProcess $overlayHead @('-l', $Lower, '-u', $upper, '-m', $mount) $root
        try {
            Wait-Mount $overlay $mount
            Invoke-Probe (Join-Path $mount 'probe.exe') $mount $phase $Label
            Assert-Lower $Lower
        } finally {
            Stop-TestProcess $overlay
            $overlay.Dispose()
        }
        $deadline = (Get-Date).AddSeconds(5)
        while ([IO.File]::Exists((Join-Path $mount 'config.txt')) -and (Get-Date) -lt $deadline) {
            Start-Sleep -Milliseconds 100
        }
        if ([IO.File]::Exists((Join-Path $mount 'config.txt'))) { throw "OverlayFS did not unmount: $mount" }
    }
}

try {
    $installer = Start-Process -FilePath msiexec.exe -ArgumentList ('/qn /norestart /i "{0}" ADDLOCAL=F.Developer /l*v "{1}"' -f $msi, (Join-Path $root 'winfsp-msi.log')) -Wait -PassThru
    if ($installer.ExitCode -ne 0) {
        Get-Content -LiteralPath (Join-Path $root 'winfsp-msi.log') -Tail 50 | Write-Host
        throw "WinFsp install failed: $($installer.ExitCode)"
    }
    $env:PATH = "$bin;$env:PATH"
    & 7z e $zip dwarfs.exe mkdwarfs.exe "-o$bin" -y
    if ($LASTEXITCODE -ne 0) { throw "DwarFS archive extraction failed: $LASTEXITCODE" }
    Copy-Item -LiteralPath (Join-Path $target 'ovlfs.exe') -Destination $bin
    foreach ($dependency in @('dwarfs.exe', 'mkdwarfs.exe', 'ovlfs.exe', 'memfs-x64.exe', 'winfsp-x64.dll')) {
        if (!(Test-Path -LiteralPath (Join-Path $bin $dependency) -PathType Leaf)) { throw "Missing $dependency" }
    }

    Push-Location $root
    try {
        & cl.exe /nologo /O2 /W3 (Join-Path $PSScriptRoot 'win-appimg-fixture.c') "/Fe:$probe"
        if ($LASTEXITCODE -ne 0) { throw 'Could not build the fixture executable' }
        & cl.exe /nologo /utf-8 /O2 /W3 /I (Join-Path $sdk 'inc') $overlaySourceFile /link "/LIBPATH:$(Join-Path $sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$overlayHead"
        if ($LASTEXITCODE -ne 0) { throw 'Could not build the pinned OverlayFS source' }
    } finally {
        Pop-Location
    }
    Copy-Item -LiteralPath $probe -Destination $seed
    [IO.File]::WriteAllText((Join-Path $seed 'config.txt'), 'seed')
    [IO.File]::WriteAllText((Join-Path $seed 'remove-me.txt'), 'lower')

    $fs = [IO.DriveInfo]::new([IO.Path]::GetPathRoot($seed)).DriveFormat
    if ($fs -ne 'NTFS') { throw "Expected NTFS for the native control and persisted uppers, got $fs" }
    Invoke-DirectOverlay $seed 'ntfs-lower'

    $image = Join-Path $root 'fixture.dwarfs'
    & (Join-Path $bin 'mkdwarfs.exe') -i $seed -o $image
    if ($LASTEXITCODE -ne 0) { throw 'mkdwarfs failed' }
    $imageMount = Join-Path $root 'dwarfs-mount'
    $dwarfs = Start-TestProcess (Join-Path $bin 'dwarfs.exe') @($image, 'dwarfs-mount') $root
    try {
        Wait-Mount $dwarfs $imageMount
        $imageHash = (Get-FileHash -LiteralPath $image).Hash
        Invoke-DirectOverlay $imageMount 'dwarfs-lower'
        if ((Get-FileHash -LiteralPath $image).Hash -ne $imageHash) { throw 'DwarFS image changed' }
    } finally {
        Stop-TestProcess $dwarfs
        $dwarfs.Dispose()
    }

    # Use the production dependency bundled by post_build for the actual launcher.
    foreach ($mode in @('readonly', 'save', 'temp', 'memory')) {
        $imageExe = Join-Path $root "app-$mode.exe"
        $packFlags = @(switch ($mode) {
            'save' { '--write' }
            'temp' { '--write-temp' }
            'memory' { '--write-memory' }
        })
        & $launcherCli $seed $imageExe --no-depend --compress-level 1 --workdir . @packFlags -- probe.exe
        if ($LASTEXITCODE -ne 0 -or ![IO.File]::Exists($imageExe)) { throw "Packaging failed: $mode" }
        $hash = (Get-FileHash -LiteralPath $imageExe).Hash
        if ($mode -eq 'readonly') {
            Invoke-Probe $imageExe $root 'readonly' $mode -Launcher
        } else {
            Invoke-Probe $imageExe $root 'write' $mode -Launcher
            $second = if ($mode -eq 'save') { 'persist' } else { 'fresh' }
            Invoke-Probe $imageExe $root $second $mode -Launcher
        }
        $saved = [IO.Path]::ChangeExtension($imageExe, '.data')
        if ($mode -eq 'save') {
            if ([IO.File]::ReadAllText((Join-Path $saved 'config.txt')) -ne 'changed') { throw 'Save did not write to .data' }
        } elseif ([IO.Directory]::Exists($saved)) {
            throw "Unexpected retained .data directory: $mode"
        }
        if ((Get-FileHash -LiteralPath $imageExe).Hash -ne $hash) { throw "Packed EXE changed: $mode" }
        Assert-Lower $seed
    }
} finally {
    Remove-Item -LiteralPath $root -Recurse -Force -ErrorAction SilentlyContinue
}
