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

$winfsp = Join-Path ([Environment]::GetEnvironmentVariable('ProgramFiles(x86)')) 'WinFsp/bin'
$originalPath = $env:PATH
try {
    $env:PATH = "$winfsp;$originalPath"
    Assert-OverlayUsage -ExpectedExitCode 0 -Arguments @('-h')
    Assert-OverlayUsage -ExpectedExitCode 2 -Arguments @()
    Assert-OverlayUsage -ExpectedExitCode 2 -Arguments @('-u')
    Assert-OverlayUsage -ExpectedExitCode 2 -Arguments @('--not-an-option', 'unused')
    $cases = 4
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
    Write-Host "PASS CLI help, argument validation, and compiled version: $Version ($cases cases)"
} finally {
    $env:PATH = $originalPath
}
