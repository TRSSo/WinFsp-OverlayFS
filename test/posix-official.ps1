[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Mount,
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $TestExe,
    [Parameter(Mandatory)] [string] $Probe,
    [Parameter(Mandatory)] [ValidateSet('Overlay', 'NTFS')] [string] $Mode
)

$ErrorActionPreference = 'Stop'
$drive = [IO.Path]::GetPathRoot($Mount)
if ($Mode -eq 'Overlay' -and $drive -ne $Mount) {
    throw 'The official POSIX tests query the drive root, not a directory mount'
}
# Upstream can print OK without entering the test body if either capability
# check fails. Require both the reference C: drive and the actual test volume.
& $Probe '--require-posix-volume' 'C:\' $drive
if ($LASTEXITCODE -ne 0) { throw "POSIX capability probe failed: $LASTEXITCODE" }
$flags = @('--external', '--resilient', '--case-insensitive-cmp')
$failures = @()
foreach ($name in @('delete_ex_test', 'rename_ex_test')) {
    $caseDir = Join-Path $Mount ("official-posix-" + $name)
    $null = [IO.Directory]::CreateDirectory($caseDir)
    $stdout = Join-Path $WorkDir "$name.stdout.log"
    $stderr = Join-Path $WorkDir "$name.stderr.log"
    $test = Start-Process -FilePath $TestExe -WorkingDirectory $caseDir -ArgumentList ($flags + "+$name") -RedirectStandardOutput $stdout -RedirectStandardError $stderr -Wait -PassThru
    $output = (Get-Content -LiteralPath $stdout, $stderr -Raw) -join [Environment]::NewLine
    Write-Host "Official POSIX $Mode / $name / exit $($test.ExitCode)"
    Write-Host $output
    if ($test.ExitCode -eq 0 -and $output -match "(?m)^\s*$name\.{2,}\s+OK\b") {
        Write-Host "PASS official POSIX $Mode / $name"
        continue
    }
    $failures += "$name ($($test.ExitCode))"
}
if ($failures.Count) { throw "Official POSIX $Mode failures: $($failures -join ', ')" }
