[CmdletBinding()]
param()

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
. (Join-Path $PSScriptRoot 'windows-test-summary.ps1')
$report = @{
    Matrix = [Collections.Generic.List[object]]::new()
    WinFsp = [Collections.Generic.List[object]]::new()
    Inventory = $null
}
$stage = 'WinFsp installation'
$failure = $null
Push-Location $repo
try {
    $installer = Join-Path $env:RUNNER_TEMP 'winfsp.msi'
    $installLog = Join-Path $env:RUNNER_TEMP 'winfsp-install.log'
    Invoke-WebRequest -Uri "https://github.com/winfsp/winfsp/releases/download/$env:WINFSP_VER/$env:WINFSP_NAME" -OutFile $installer
    $hash = (Get-FileHash -LiteralPath $installer -Algorithm SHA256).Hash
    if ($hash -ne $env:WINFSP_SHA256) { throw "WinFsp MSI SHA256 mismatch: $hash" }
    $proc = Start-Process msiexec.exe -ArgumentList @(
        '/qn', '/norestart', '/i', ('"{0}"' -f $installer),
        'ADDLOCAL=F.Developer', '/l*v', ('"{0}"' -f $installLog)
    ) -Wait -PassThru
    if ($proc.ExitCode -ne 0) {
        Get-Content -LiteralPath $installLog -Tail 200 -ErrorAction SilentlyContinue
        throw "WinFsp install failed: $($proc.ExitCode)"
    }

    $stage = 'Build'
    $version = if ($env:GITHUB_REF_TYPE -eq 'tag') { $env:GITHUB_REF_NAME } else { $env:GITHUB_SHA.Substring(0, 7) }
    $output = "ovlfs-$($env:GITHUB_REF_NAME.Replace('/', '-')).exe"
    $probe = Join-Path $env:RUNNER_TEMP 'copy-up-probe.exe'
    & (Join-Path $PSScriptRoot 'build.ps1') -OutputPath $output -ProbePath $probe -Version $version
    $stage = 'CLI checks'
    & (Join-Path $repo 'test/cli.ps1') -OverlayPath $output -Version $version
    Add-Content -LiteralPath $env:GITHUB_ENV -Value "OUTPUT_NAME=$output" -Encoding utf8NoBOM
    Get-FileHash -LiteralPath $output -Algorithm SHA256 | Format-List Hash, Path

    $stage = 'Filesystem matrix'
    $matrix = @{
        CiSummary = $report
        OverlayPath = $output
        CopyProbePath = $probe
        Posix = $true
        StandardUser = ($env:RUNNER_ENVIRONMENT -eq 'github-hosted')
        Benchmark = ($env:RUN_MOUNT_BENCHMARK -eq 'true')
    }
    & (Join-Path $repo 'test/mount-matrix.ps1') @matrix
} catch {
    $failure = $_.Exception.GetBaseException().Message
    throw
} finally {
    if ($env:GITHUB_STEP_SUMMARY) {
        try {
            Write-WindowsTestSummary $env:GITHUB_STEP_SUMMARY $report $stage $failure
        } catch {
            Write-Warning "Could not write the Windows test summary: $($_.Exception.Message)"
        }
    }
    Pop-Location
}
