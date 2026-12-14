[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Mount,
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $TestExe,
    [Parameter(Mandatory)] [ValidateSet('Drive', 'Directory')] [string] $Mode
)

$ErrorActionPreference = 'Stop'
if (($Mode -eq 'Drive') -ne ($Mount -match '^[A-Za-z]:\\

# Batch the normal suite. Isolate the known failures because the
# test executable stops on the first failing assertion.
$testFlags = @('--external', '--resilient', '--case-insensitive-cmp')
$patterns = @(
  'create*', '-create_notraverse_test', '-create_backup_test', '-create_restore_test'
  'delete*', '-delete_access_test', '-delete_ex_test'
  'rename*', '-rename_ex_test'
  'querydir*', '-querydir_expire_cache_test'
  'rdwr*', 'lock*', 'exec*', 'getfile*'
  'getvolinfo_test', 'setfileinfo_test', 'flush_test'
  'getsecurity_test', 'setsecurity_test', 'dirnotify_test', '+oplock*'
  '+security_stress_meta_test', '+querydir_nodup_test', '+querydir_single_test'
)
$listArgs = $testFlags + '--list' + $patterns
$listed = & $testExe @listArgs
if ($LASTEXITCODE -ne 0) { throw "WinFsp --list failed: $LASTEXITCODE" }
$cases = @($listed | ForEach-Object { $_.Trim() } | Where-Object { $_ -match '^\w+_test$' })
Write-Host "Selected WinFsp cases ($($cases.Count)): $($cases -join ', ')"
if ($cases.Count -ne 62 -or @($cases | Sort-Object -Unique).Count -ne 62) {
  throw 'Unexpected test selection for pinned WinFsp v2.2B4'
}

# These are differences in the upstream tests, not skipped functionality:
# - create_test expects Win32's drive-root trailing-backslash behavior.
# - getfileinfo[_name] expects the drive-relative name to equal the
#   overlay volume's relative name; a directory mount introduces a prefix.
# - create_namelen/getvolinfo obtain the root volume from the drive letter.
#   On a directory mount these would query the host NTFS volume instead.
$driveOnly = @('create_test', 'getfileinfo_test', 'getfileinfo_name_test',
               'create_namelen_test', 'getvolinfo_test')
if (@($driveOnly | Where-Object { $_ -notin $cases }).Count) {
  throw 'A drive-only case is missing from the pinned WinFsp list'
}
$cases = @($cases | Where-Object { ($_ -in $driveOnly) -eq ($Mode -eq 'Drive') })
Write-Host "$Mode group ($($cases.Count)): $($cases -join ', ')"

# Stock WinFsp passthrough reproduces these exact assertions:
# https://github.com/TRSSo/WinFsp-OverlayFS/actions/runs/49406075777
$known = @{
  getfileattr_test    = 'info-test.c:94:getfileattr_dotest'
  rename_flipflop_test = 'info-test.c:1561:rename_flipflop_dotest'
  rename_mmap_test     = 'info-test.c:1672:rename_mmap_dotest'
  exec_rename_dir_test = 'exec-test.c:336:exec_rename_dir_dotest'
}
$failures = @()
$expectedWarnings = @($cases | Where-Object { $known.ContainsKey($_) })
$normal = @($cases | Where-Object { !$known.ContainsKey($_) })

$batchDir = Join-Path $Mount 'winfsp-tests'
[IO.Directory]::CreateDirectory($batchDir) | Out-Null
$batchArgs = $testFlags + @($normal | ForEach-Object { "+$_" })
$stdout = Join-Path $WorkDir 'batch.stdout.log'
$stderr = Join-Path $WorkDir 'batch.stderr.log'
$test = Start-Process -FilePath $testExe -WorkingDirectory $batchDir -ArgumentList $batchArgs -RedirectStandardOutput $stdout -RedirectStandardError $stderr -Wait -PassThru
$output = (Get-Content -LiteralPath $stdout, $stderr -Raw) -join [Environment]::NewLine
Write-Host $output
$passed = @([regex]::Matches($output, '(?m)^\s*(\w+_test)\.{2,}\s+OK\b') | ForEach-Object { $_.Groups[1].Value })
if ($test.ExitCode -ne 0 -or (Compare-Object $normal $passed)) {
  $failures += "regular suite ($($test.ExitCode); $($passed.Count)/$($normal.Count) passed)"
}

foreach ($name in $expectedWarnings) {
  $testDir = Join-Path $mount $name
  [IO.Directory]::CreateDirectory($testDir) | Out-Null
  $stdout = Join-Path $WorkDir "$name.stdout.log"
  $stderr = Join-Path $WorkDir "$name.stderr.log"
  $test = Start-Process -FilePath $testExe -WorkingDirectory $testDir -ArgumentList ($testFlags + $name) -RedirectStandardOutput $stdout -RedirectStandardError $stderr -Wait -PassThru
  $output = (Get-Content -LiteralPath $stdout, $stderr -Raw) -join [Environment]::NewLine
  Write-Host $output
  if ($test.ExitCode -eq 0 -and $output -match "(?m)^\s*$name\.{2,}\s+OK\b") {
    continue
  }
  if ($test.ExitCode -eq -1073740791 -and $known.ContainsKey($name) -and
      $output -match "(?m)^\s*$name\.{2,}\s+KO\b" -and
      $output -match ('(?m)^\s*ASSERT\(.+\) failed at ' + [regex]::Escape($known[$name]) + ' \(err=c0000022:5\)\r?$')) {
    Write-Host "::warning::Known WinFsp passthrough assertion: $name at $($known[$name])"
    continue
  }
  $failures += "$name ($($test.ExitCode))"
}

if ($failures.Count) { throw "WinFsp external tests failed: $($failures -join ', ')" }
)) {
  throw "Wrong mount type for the $Mode test group: $Mount"
}

# Batch the normal suite. Isolate the known failures because the
# test executable stops on the first failing assertion.
$testFlags = @('--external', '--resilient', '--case-insensitive-cmp')
$patterns = @(
  'create*', '-create_notraverse_test', '-create_backup_test', '-create_restore_test'
  'delete*', '-delete_access_test', '-delete_ex_test'
  'rename*', '-rename_ex_test'
  'querydir*', '-querydir_expire_cache_test'
  'rdwr*', 'lock*', 'exec*', 'getfile*'
  'getvolinfo_test', 'setfileinfo_test', 'flush_test'
  'getsecurity_test', 'setsecurity_test', 'dirnotify_test', '+oplock*'
  '+security_stress_meta_test', '+querydir_nodup_test', '+querydir_single_test'
)
$listArgs = $testFlags + '--list' + $patterns
$listed = & $testExe @listArgs
if ($LASTEXITCODE -ne 0) { throw "WinFsp --list failed: $LASTEXITCODE" }
$cases = @($listed | ForEach-Object { $_.Trim() } | Where-Object { $_ -match '^\w+_test$' })
Write-Host "Selected WinFsp cases ($($cases.Count)): $($cases -join ', ')"
if ($cases.Count -ne 62 -or @($cases | Sort-Object -Unique).Count -ne 62) {
  throw 'Unexpected test selection for pinned WinFsp v2.2B4'
}

# These are differences in the upstream tests, not skipped functionality:
# - create_test expects Win32's drive-root trailing-backslash behavior.
# - getfileinfo[_name] expects the drive-relative name to equal the
#   overlay volume's relative name; a directory mount introduces a prefix.
# - create_namelen/getvolinfo obtain the root volume from the drive letter.
#   On a directory mount these would query the host NTFS volume instead.
$driveOnly = @('create_test', 'getfileinfo_test', 'getfileinfo_name_test',
               'create_namelen_test', 'getvolinfo_test')
if (@($driveOnly | Where-Object { $_ -notin $cases }).Count) {
  throw 'A drive-only case is missing from the pinned WinFsp list'
}
$cases = @($cases | Where-Object { ($_ -in $driveOnly) -eq ($Mode -eq 'Drive') })
Write-Host "$Mode group ($($cases.Count)): $($cases -join ', ')"

# Stock WinFsp passthrough reproduces these exact assertions:
# https://github.com/TRSSo/WinFsp-OverlayFS/actions/runs/49406075777
$known = @{
  getfileattr_test    = 'info-test.c:94:getfileattr_dotest'
  rename_flipflop_test = 'info-test.c:1561:rename_flipflop_dotest'
  rename_mmap_test     = 'info-test.c:1672:rename_mmap_dotest'
  exec_rename_dir_test = 'exec-test.c:336:exec_rename_dir_dotest'
}
$failures = @()
$expectedWarnings = @($cases | Where-Object { $known.ContainsKey($_) })
$normal = @($cases | Where-Object { !$known.ContainsKey($_) })

$batchDir = Join-Path $Mount 'winfsp-tests'
[IO.Directory]::CreateDirectory($batchDir) | Out-Null
$batchArgs = $testFlags + @($normal | ForEach-Object { "+$_" })
$stdout = Join-Path $WorkDir 'batch.stdout.log'
$stderr = Join-Path $WorkDir 'batch.stderr.log'
$test = Start-Process -FilePath $testExe -WorkingDirectory $batchDir -ArgumentList $batchArgs -RedirectStandardOutput $stdout -RedirectStandardError $stderr -Wait -PassThru
$output = (Get-Content -LiteralPath $stdout, $stderr -Raw) -join [Environment]::NewLine
Write-Host $output
$passed = @([regex]::Matches($output, '(?m)^\s*(\w+_test)\.{2,}\s+OK\b') | ForEach-Object { $_.Groups[1].Value })
if ($test.ExitCode -ne 0 -or (Compare-Object $normal $passed)) {
  $failures += "regular suite ($($test.ExitCode); $($passed.Count)/$($normal.Count) passed)"
}

foreach ($name in $expectedWarnings) {
  $testDir = Join-Path $mount $name
  [IO.Directory]::CreateDirectory($testDir) | Out-Null
  $stdout = Join-Path $WorkDir "$name.stdout.log"
  $stderr = Join-Path $WorkDir "$name.stderr.log"
  $test = Start-Process -FilePath $testExe -WorkingDirectory $testDir -ArgumentList ($testFlags + $name) -RedirectStandardOutput $stdout -RedirectStandardError $stderr -Wait -PassThru
  $output = (Get-Content -LiteralPath $stdout, $stderr -Raw) -join [Environment]::NewLine
  Write-Host $output
  if ($test.ExitCode -eq 0 -and $output -match "(?m)^\s*$name\.{2,}\s+OK\b") {
    continue
  }
  if ($test.ExitCode -eq -1073740791 -and $known.ContainsKey($name) -and
      $output -match "(?m)^\s*$name\.{2,}\s+KO\b" -and
      $output -match ('(?m)^\s*ASSERT\(.+\) failed at ' + [regex]::Escape($known[$name]) + ' \(err=c0000022:5\)\r?$')) {
    Write-Host "::warning::Known WinFsp passthrough assertion: $name at $($known[$name])"
    continue
  }
  $failures += "$name ($($test.ExitCode))"
}

if ($failures.Count) { throw "WinFsp external tests failed: $($failures -join ', ')" }
