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
    Write-Host "PASS CLI help, invalid arguments, and compiled version: $Version (4 cases)"
} finally {
    $env:PATH = $originalPath
}
