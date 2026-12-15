[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Mount,
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $TestExe,
    [Parameter(Mandatory)] [ValidateSet('Drive', 'Directory')] [string] $Mode,
    [switch] $Inventory
)

$ErrorActionPreference = 'Stop'
if (($Mode -eq 'Drive') -ne ([IO.Path]::GetPathRoot($Mount) -eq $Mount)) {
  throw "Wrong mount type for the $Mode test group: $Mount"
}

# Batch the normal suite. Isolate the known failures because the
# test executable stops on the first failing assertion.
$testFlags = @('--external', '--resilient', '--case-insensitive-cmp')
$patterns = @(
  'create*', '-create_backup_test', '-create_restore_test'
  # Extended POSIX semantics are not advertised. The mount matrix checks
  # rejection on OverlayFS separately from the native NTFS/MemFS controls.
  'delete*', '-delete_ex_test'
  'rename*', '-rename_ex_test'
  # The upstream expiry case has no external-mount body. The mount matrix
  # verifies expiry with a live cursor and entries on both backing layers.
  'querydir*', '-querydir_expire_cache_test'
  'rdwr*', 'lock*', 'exec*', 'getfile*'
  'getvolinfo_test', 'setfileinfo_test', 'flush_test'
  'getsecurity_test', 'setsecurity_test', 'dirnotify_test', '+oplock*'
  '+security_stress_meta_test', '+querydir_nodup_test', '+querydir_single_test'
  'reparse*', '+ea*'
  # Base overwrite preserves streams. The upstream expire-cache case has no
  # external body; Test-MountedStreamCache covers actual mounts instead.
  'stream*', '-stream_create_overwrite_test', '-stream_getstreaminfo_expire_cache_test'
)
$listArgs = $testFlags + '--list' + $patterns
$listed = & $testExe @listArgs
if ($LASTEXITCODE -ne 0) { throw "WinFsp --list failed: $LASTEXITCODE" }
$cases = @($listed | ForEach-Object { $_.Trim() } | Where-Object { $_ -match '^\w+_test$' })
Write-Host "Selected WinFsp cases ($($cases.Count)): $($cases -join ', ')"
if ($cases.Count -ne 84 -or @($cases | Sort-Object -Unique).Count -ne 84) {
  throw 'Unexpected test selection for pinned WinFsp v2.2'
}

if ($Inventory) {
  # External mode still registers some cases whose test bodies only use embedded MemFS.
  $allArgs = $testFlags + '--list' + '+*'
  $allOutput = & $testExe @allArgs
  if ($LASTEXITCODE -ne 0) { throw "WinFsp inventory failed: $LASTEXITCODE" }
  $all = @($allOutput | ForEach-Object { $_.Trim() } | Where-Object { $_ -match '^\w+_test$' })
  if (@($cases | Where-Object { $_ -notin $all }).Count) { throw 'Incomplete external WinFsp inventory' }

  $posix = @('delete_ex_test', 'rename_ex_test')
  $internalBodies = @('flush_volume_test', 'setvolinfo_test', 'querydir_expire_cache_test',
                      'stream_getstreaminfo_expire_cache_test')
  $remaining = @($all | Where-Object { $_ -notin $cases -and $_ -notin $posix -and $_ -notin $internalBodies })
  Write-Host "WinFsp external inventory: $($all.Count) registered; $($cases.Count) in the default mount suite"
  Write-Host "Separate POSIX suite: $($posix -join ', ')"
  Write-Host "No external assertions: $($internalBodies -join ', ')"
  Write-Host "Not enabled in either suite: $($remaining -join ', ')"
}

# These are differences in the upstream tests, not skipped functionality:
# - create_test expects Win32's drive-root trailing-backslash behavior.
# - getfileinfo[_name] and stream_getfileinfo expect the drive-relative name to equal the
#   overlay volume's relative name; a directory mount introduces a prefix.
# - reparse_symlink* also assert drive-relative names without a directory mount prefix.
# - create_namelen/getvolinfo obtain the root volume from the drive letter.
#   On a directory mount these would query the host NTFS volume instead.
$driveOnly = @('create_test', 'getfileinfo_test', 'getfileinfo_name_test',
               'create_namelen_test', 'getvolinfo_test',
               'reparse_symlink_test', 'reparse_symlink_relative_test',
               'stream_getfileinfo_test')
if (@($driveOnly | Where-Object { $_ -notin $cases }).Count) {
  throw 'A drive-only case is missing from the pinned WinFsp list'
}
$cases = @($cases | Where-Object { ($_ -in $driveOnly) -eq ($Mode -eq 'Drive') })
Write-Host "$Mode group ($($cases.Count)): $($cases -join ', ')"

# WinFsp passthrough controls reproduce these exact assertions:
# https://github.com/TRSSo/WinFsp-OverlayFS/actions/runs/49406075777
$known = @{
  # delete_access_test reproduces only without automatically enabled backup/restore privileges.
  # https://github.com/TRSSo/WinFsp-OverlayFS/actions/runs/49441167574
  delete_access_test   = 'info-test.c:594:delete_access_dotest'
  getfileattr_test    = 'info-test.c:94:getfileattr_dotest'
  rename_flipflop_test = 'info-test.c:1561:rename_flipflop_dotest'
  rename_mmap_test     = 'info-test.c:1672:rename_mmap_dotest'
  exec_rename_dir_test = 'exec-test.c:336:exec_rename_dir_dotest'
  # OverlayFS limitation, not an official passthrough failure. Direct NTFS
  # and MemFS pass; backing MoveFileExW rejects the retained mapped handles.
  # https://github.com/TRSSo/WinFsp-OverlayFS/actions/runs/49551756755/job/152567596325
  stream_rename_flipflop_test = 'stream-tests.c:1563:stream_rename_flipflop_dotest'
}
$failures = @()
$expectedWarnings = @($cases | Where-Object { $known.ContainsKey($_) })
$normal = @($cases | Where-Object { !$known.ContainsKey($_) })

# Do not reuse the directory group's work files on the drive remount.
$batchDir = Join-Path $Mount "winfsp-tests-$Mode"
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
    $control = if ($name -eq 'delete_access_test') {
      'WinFsp passthrough without backup/restore privileges'
    } elseif ($name -eq 'stream_rename_flipflop_test') {
      'OverlayFS mapped ADS directory rename'
    } else { 'WinFsp passthrough' }
    Write-Host "::warning::Known ${control} assertion: $name at $($known[$name])"
    continue
  }
  $failures += "$name ($($test.ExitCode))"
}

if ($failures.Count) { throw "WinFsp external tests failed: $($failures -join ', ')" }
