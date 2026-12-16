# Native observation only. These fixtures never replace the main benchmark mount.
[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Dwarfs,
    [Parameter(Mandatory)] [string] $MkDwarfs,
    [Parameter(Mandatory)] [string] $WorkDir
)
$ErrorActionPreference = 'Stop'
$null = [IO.Directory]::CreateDirectory($WorkDir)
$probeExe = Join-Path $WorkDir 'root-change.exe'
$object = Join-Path $WorkDir 'root-change.obj'
& cl.exe /nologo /utf-8 /O2 /W3 (Join-Path $PSScriptRoot 'native/parent-root-change.c') "/Fo:$object" "/Fe:$probeExe"
if ($LASTEXITCODE -ne 0) { throw 'Root-change probe build failed' }

function Stop-RootProbeProcess($Process) {
    if (!$Process) { return }
    try {
        if (!$Process.HasExited) {
            $Process.Kill($true)
            if (!$Process.WaitForExit(5000)) { throw 'Root-change process did not stop' }
        }
    } finally { $Process.Dispose() }
}

function Start-RootChangeProbe([string] $Root, [string] $Mode) {
    $info = [Diagnostics.ProcessStartInfo]::new($probeExe)
    $info.UseShellExecute = $false
    $info.RedirectStandardInput = $true
    $info.RedirectStandardOutput = $true
    $info.ArgumentList.Add($Root)
    $info.ArgumentList.Add($Mode)
    $process = [Diagnostics.Process]::Start($info)
    try {
        $read = $process.StandardOutput.ReadLineAsync()
        if (!$read.Wait(10000) -or $read.Result -cne 'READY') {
            throw "Root-change probe did not open the initial directory: $Mode"
        }
        return $process
    } catch {
        Stop-RootProbeProcess $process
        throw
    }
}

function Complete-RootChangeProbe($Process, [string] $Mode) {
    $Process.StandardInput.WriteLine('continue')
    $Process.StandardInput.Close()
    if (!$Process.WaitForExit(10000)) { throw "Root-change probe timed out: $Mode" }
    $answer = $Process.StandardOutput.ReadToEnd().Trim()
    Write-Host "ROOT-CHANGE $Mode $answer"
    if ($Process.ExitCode -ne 0) { throw "Root-change check failed: $Mode ($($Process.ExitCode))" }
}

$direct = Join-Path $WorkDir 'native-lower'
$null = [IO.Directory]::CreateDirectory((Join-Path $direct 'entry'))
$client = Start-RootChangeProbe $direct 'rename'
try {
    [IO.Directory]::Move($direct, (Join-Path $WorkDir 'native-retired'))
    $null = [IO.Directory]::CreateDirectory($direct)
    [IO.File]::WriteAllText((Join-Path $direct 'entry'), 'replacement')
    Complete-RootChangeProbe $client 'rename'
} finally { Stop-RootProbeProcess $client }

$before = Join-Path $WorkDir 'image-before'
$after = Join-Path $WorkDir 'image-after'
$initial = [IO.Directory]::CreateDirectory((Join-Path $before 'entry')).FullName
[IO.File]::WriteAllText((Join-Path $initial 'seed.txt'), 'original')
$null = [IO.Directory]::CreateDirectory($after)
[IO.File]::WriteAllText((Join-Path $after 'entry'), 'replacement')
$alias = Join-Path $WorkDir 'junction-lower'
$null = New-Item -Path $alias -ItemType Junction -Target $before
$client = Start-RootChangeProbe $alias 'junction'
try {
    [IO.Directory]::Delete($alias)
    $null = New-Item -Path $alias -ItemType Junction -Target $after
    Complete-RootChangeProbe $client 'junction'
} finally {
    Stop-RootProbeProcess $client
    if (Test-Path -LiteralPath $alias) { [IO.Directory]::Delete($alias) }
}

$first = Join-Path $WorkDir 'before.dwarfs'
$second = Join-Path $WorkDir 'after.dwarfs'
& $MkDwarfs -i $before -o $first
if ($LASTEXITCODE -ne 0) { throw 'Could not create initial DwarFS image' }
& $MkDwarfs -i $after -o $second
if ($LASTEXITCODE -ne 0) { throw 'Could not create replacement DwarFS image' }
$mount = Join-Path $WorkDir 'dwarfs-root'
$entry = Join-Path $mount 'entry'
$server = $client = $null
try {
    $server = Start-BenchProcess $Dwarfs @($first, 'dwarfs-root', '-o', 'case_insensitive') $WorkDir
    $until = [DateTime]::UtcNow.AddSeconds(15)
    while (![IO.Directory]::Exists($entry)) {
        if ($server.HasExited -or [DateTime]::UtcNow -ge $until) { throw 'Initial DwarFS root did not mount' }
        Start-Sleep -Milliseconds 100
    }
    $client = Start-RootChangeProbe $mount 'remount'

    $stopped = $server
    $server = $null
    Stop-RootProbeProcess $stopped
    $until = [DateTime]::UtcNow.AddSeconds(15)
    while (Test-Path -LiteralPath $mount) {
        if ([DateTime]::UtcNow -ge $until) { throw 'Old DwarFS mount point did not disappear' }
        Start-Sleep -Milliseconds 100
    }

    $server = Start-BenchProcess $Dwarfs @($second, 'dwarfs-root', '-o', 'case_insensitive') $WorkDir
    $until = [DateTime]::UtcNow.AddSeconds(15)
    while (![IO.File]::Exists($entry)) {
        if ($server.HasExited -or [DateTime]::UtcNow -ge $until) { throw 'Replacement DwarFS root did not mount' }
        Start-Sleep -Milliseconds 100
    }
    Complete-RootChangeProbe $client 'dwarfs-remount'
} finally {
    Stop-RootProbeProcess $client
    Stop-RootProbeProcess $server
}
