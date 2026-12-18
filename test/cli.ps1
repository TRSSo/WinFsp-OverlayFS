[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $OverlayPath,
    [Parameter(Mandatory)] [string] $Version
)

$ErrorActionPreference = 'Stop'
# Nonzero exit codes are part of the CLI contract tested below.
$PSNativeCommandUseErrorActionPreference = $false
$overlay = (Resolve-Path -LiteralPath $OverlayPath).ProviderPath
$expectedBanner = "WinFsp OverlayFS $Version"

function Assert-OverlayUsage([int] $ExpectedExitCode, [string[]] $Arguments) {
    $output = @(& $overlay @Arguments 2>&1)
    $code = $LASTEXITCODE
    if ($code -ne $ExpectedExitCode -or $output.Count -eq 0 -or
        $output[0].ToString() -cne $expectedBanner) {
        throw "Unexpected CLI result for [${Arguments}]: exit $code (expected $ExpectedExitCode), output: $($output -join ' | ')"
    }
}

function Get-OverlayStartupFailure([string] $Upper, [string] $Lower, [string] $Mount, [string] $DebugLog) {
    $info = [Diagnostics.ProcessStartInfo]::new($overlay)
    $info.UseShellExecute = $false
    $info.RedirectStandardError = $true
    $mountArgs = @('-u', $Upper, '-l', $Lower, '-m', $Mount)
    if ($DebugLog) { $mountArgs += @('-D', $DebugLog) }
    foreach ($arg in $mountArgs) {
        $info.ArgumentList.Add($arg)
    }
    $child = [Diagnostics.Process]::Start($info)
    try {
        $stderr = $child.StandardError.ReadToEndAsync()
        if (!$child.WaitForExit(10000)) {
            throw "OverlayFS did not reject startup: $Upper / $Lower / $Mount"
        }
        $diagnostic = $stderr.GetAwaiter().GetResult().TrimEnd()
        if ($child.ExitCode -ne 1) {
            throw "Expected startup to fail; exit $($child.ExitCode): $diagnostic"
        }
        $diagnostic
    } finally {
        if (!$child.HasExited) {
            $child.Kill()
            $child.WaitForExit()
        }
        $child.Dispose()
    }
}

function Assert-OverlayRootRejected([string] $Upper, [string] $Lower, [string] $Mount, [int] $ErrorCode, [string] $DebugLog) {
    $diagnostic = Get-OverlayStartupFailure -Upper $Upper -Lower $Lower -Mount $Mount -DebugLog $DebugLog
    if (!$diagnostic.EndsWith(": $ErrorCode)") -or (Test-Path -LiteralPath $Mount)) {
        throw "Expected Win32 error $ErrorCode without a mount: $diagnostic"
    }
}

$winfsp = Join-Path ([Environment]::GetEnvironmentVariable('ProgramFiles(x86)')) 'WinFsp/bin'
$originalPath = $env:PATH
try {
    $env:PATH = "$winfsp;$originalPath"
    Assert-OverlayUsage -ExpectedExitCode 0 -Arguments @('-h')
    Assert-OverlayUsage -ExpectedExitCode 2 -Arguments @()
    Assert-OverlayUsage -ExpectedExitCode 2 -Arguments @('-u')
    Assert-OverlayUsage -ExpectedExitCode 2 -Arguments @('--not-an-option', 'unused')
    Assert-OverlayUsage -ExpectedExitCode 2 -Arguments @('--lazy-write-copy-up', '-h')
    $cases = 5
    foreach ($option in @('-i', '-t', '-d')) {
        Assert-OverlayUsage -ExpectedExitCode 2 -Arguments @($option)
        $sentinelExit = if ($option -eq '-t') { 2 } else { 0 }
        Assert-OverlayUsage -ExpectedExitCode $sentinelExit -Arguments @($option, '-1', '-h')
        $cases += 2
        # With -h after the value, a parser rejection exits before help.
        foreach ($valid in @('0', '1000', '4294967295')) {
            Assert-OverlayUsage -ExpectedExitCode 0 -Arguments @($option, $valid, '-h')
            $cases++
        }
        foreach ($invalid in @('', '-2', '+1', '1junk', 'abc', '4294967296')) {
            Assert-OverlayUsage -ExpectedExitCode 2 -Arguments @($option, $invalid, '-h')
            $cases++
        }
    }
    foreach ($option in @('-u', '-l', '-m', '-D')) {
        Assert-OverlayUsage -ExpectedExitCode 2 -Arguments @($option, '', '-h')
        Assert-OverlayUsage -ExpectedExitCode 2 -Arguments @($option, '--posix', '-h')
        Assert-OverlayUsage -ExpectedExitCode 0 -Arguments @($option, '.\-data', '-h')
        $cases += 3
    }
    Assert-OverlayUsage -ExpectedExitCode 0 -Arguments @('-D', '-', '-h')
    $cases++
    Write-Host "PASS CLI help, argument validation, and compiled version: $Version ($cases cases)"
    $root = Join-Path ([IO.Path]::GetTempPath()) ("overlay root test " + [guid]::NewGuid())
    $directory = Join-Path $root 'directory'
    $null = [IO.Directory]::CreateDirectory($directory)
    try {
        $file = Join-Path $root 'file.txt'
        $mount = Join-Path $root 'mount'
        [IO.File]::WriteAllText($file, 'unchanged')
        Assert-OverlayRootRejected -Upper $file -Lower $directory -Mount $mount -ErrorCode 267
        Assert-OverlayRootRejected -Upper $directory -Lower $file -Mount $mount -ErrorCode 267
        if ([IO.File]::ReadAllText($file) -cne 'unchanged') { throw 'Backing-root file changed' }
        Write-Host 'PASS startup rejects regular files used as either backing root (2 cases)'

        Assert-OverlayRootRejected -Upper $directory -Lower $directory -Mount $mount -ErrorCode 87
        $junction = Join-Path $root 'directory-alias'
        $null = New-Item -ItemType Junction -Path $junction -Target $directory
        try {
            Assert-OverlayRootRejected -Upper $directory -Lower $junction -Mount $mount -ErrorCode 87
            Assert-OverlayRootRejected -Upper $junction -Lower $directory -Mount $mount -ErrorCode 87
        } finally {
            [IO.Directory]::Delete($junction)
        }
        Write-Host 'PASS startup rejects identical backing roots and NTFS junction aliases (3 cases)'

        $nested = Join-Path $directory 'nested'
        $null = [IO.Directory]::CreateDirectory($nested)
        Assert-OverlayRootRejected -Upper $directory -Lower $nested -Mount $mount -ErrorCode 87
        Assert-OverlayRootRejected -Upper $nested -Lower $directory -Mount $mount -ErrorCode 87
        $null = New-Item -ItemType Junction -Path $junction -Target $nested
        try {
            Assert-OverlayRootRejected -Upper $junction -Lower $directory -Mount $mount -ErrorCode 87
        } finally {
            [IO.Directory]::Delete($junction)
        }
        Write-Host 'PASS startup rejects nested backing roots and a nested NTFS junction target (3 cases)'

        $debugLog = Join-Path $root 'debug.log'
        [IO.File]::WriteAllText($debugLog, 'previous run')
        Assert-OverlayRootRejected -Upper $directory -Lower $file -Mount $mount -ErrorCode 267 -DebugLog $debugLog
        if ([IO.File]::ReadAllText($debugLog) -cne 'previous run') { throw 'Invalid backing root truncated the debug log' }
        Write-Host 'PASS startup leaves the existing debug log intact on invalid backing roots'

        $upper = Join-Path $root 'separate-upper'
        $stage = Join-Path $upper ([string][char]0xF03A + 'copy-up' + [char]0xF02E)
        $null = [IO.Directory]::CreateDirectory($stage)
        $closedStage = Join-Path $stage '00000000-0000000000000000-00000002.tmp'
        [IO.File]::WriteAllText($closedStage, 'closed stage')
        $failure = Get-OverlayStartupFailure -Upper $upper -Lower $directory -Mount $file -DebugLog $debugLog
        if (!$failure.EndsWith('C0000035')) { throw "Expected a mount collision: $failure" }
        if ([IO.File]::ReadAllText($debugLog) -cne 'previous run' -or
            [IO.File]::ReadAllText($closedStage) -cne 'closed stage' -or
            [IO.File]::ReadAllText($file) -cne 'unchanged') {
            throw 'Failed mount preflight changed the log, staging, or mount target'
        }
        Write-Host 'PASS occupied mount target leaves the debug log and closed copy-up stage intact'
    } finally {
        Remove-Item -LiteralPath $root -Recurse -Force
    }
} finally {
    $env:PATH = $originalPath
}
