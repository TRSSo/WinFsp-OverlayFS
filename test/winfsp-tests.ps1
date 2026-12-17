[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Mount,
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $TestExe,
    [Parameter(Mandatory)] [ValidateSet('Drive', 'Directory')] [string] $Mode,
    [switch] $Inventory,
    [hashtable] $CiSummary,
    [string] $SummaryLabel
)

$ErrorActionPreference = 'Stop'
if (($Mode -eq 'Drive') -ne ([IO.Path]::GetPathRoot($Mount) -eq $Mount)) {
  throw "Wrong mount type for the $Mode test group: $Mount"
}

$testFlags = @('--external', '--resilient', '--case-insensitive-cmp')
$excludedByReason = [ordered]@{
  'separate POSIX suite' = @('delete_ex_test', 'rename_ex_test')
  'no external assertions in WinFsp v2.2' = @(
    'flush_volume_test', 'setvolinfo_test' # Real O: cases run in native/volume-probe.h.
    'querydir_expire_cache_test', 'stream_getstreaminfo_expire_cache_test' # Real mounts use the cache probes.
  )
  'backup/restore privileges are outside the unprivileged mount contract' = @(
    'create_backup_test', 'create_restore_test'
  )
}
$excluded = @($excludedByReason.Values | ForEach-Object { $_ })
$listArgs = $testFlags + '--list' + '+*' # Include optional tests, too.
$listed = & $testExe @listArgs
if ($LASTEXITCODE -ne 0) { throw "WinFsp --list failed: $LASTEXITCODE" }
$all = @($listed | ForEach-Object { $_.Trim() } | Where-Object { $_ -match '^\w+_test$' })
if (!$all.Count -or @($all | Sort-Object -Unique).Count -ne $all.Count) {
  throw 'Empty or duplicate WinFsp test inventory'
}
$cases = @($all | Where-Object { $_ -notin $excluded })
if ($CiSummary -and ($Inventory -or !$CiSummary.Inventory)) {
  $CiSummary.Inventory = @{
    Registered = $all.Count
    Default = $cases.Count
    Exclusions = $excludedByReason
  }
}
if ($Inventory) {
  Write-Host "WinFsp external inventory: $($all.Count) registered; $($cases.Count) in the default mount suite"
  foreach ($reason in $excludedByReason.Keys) {
    Write-Host "Excluded from default suite ($reason): $($excludedByReason[$reason] -join ', ')"
  }
}

# These are differences in the upstream tests, not skipped functionality:
# - create_test expects Win32's drive-root trailing-backslash behavior.
# - getfileinfo[_name] and stream_getfileinfo expect the drive-relative name to equal the
#   overlay volume's relative name; a directory mount introduces a prefix.
# - reparse_symlink* also assert drive-relative names without a directory mount prefix.
# - create_namelen/getvolinfo obtain the root volume from the drive letter.
#   On a directory mount these would query the host NTFS volume instead.
#   External getvolinfo checks API success; native/volume-probe.h also checks the actual values.
$driveOnly = @('create_test', 'getfileinfo_test', 'getfileinfo_name_test',
               'create_namelen_test', 'getvolinfo_test',
               'reparse_symlink_test', 'reparse_symlink_relative_test',
               'stream_getfileinfo_test')
if (@($driveOnly | Where-Object { $_ -notin $cases }).Count) {
  throw 'A drive-only case is missing from the pinned WinFsp list'
}
$cases = @($cases | Where-Object { ($_ -in $driveOnly) -eq ($Mode -eq 'Drive') })
Write-Host "WinFsp $Mode group: $($cases.Count) cases"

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
  # WslFeatures is disabled on OverlayFS and stock passthrough. WinFsp v2.2
  # returns STATUS_INVALID_PARAMETER for stat classes 68/70; the upstream
  # fallback assertion only accepts INVALID_INFO_CLASS or NOT_IMPLEMENTED.
  # Native NTFS, MemFS, and an OverlayFS diagnostic build with WslFeatures pass:
  # https://github.com/TRSSo/WinFsp-OverlayFS/actions/runs/49673533463/job/153003725089
  wsl_stat_test = 'wsl-test.c:161:wsl_stat_dotest'
}
$failures = @()
$passedCount = 0
$matchedWarnings = [Collections.Generic.List[object]]::new()
$expectedWarnings = @($cases | Where-Object { $known.ContainsKey($_) })
$normal = @($cases | Where-Object { !$known.ContainsKey($_) })

function Start-WinFspCaseSet([string] $Id, [string[]] $Names) {
  $testDir = Join-Path $Mount "winfsp-$Mode-$Id"
  $null = [IO.Directory]::CreateDirectory($testDir)
  $outputFile = Join-Path $WorkDir "$Id.stdout.log"
  $errorFile = Join-Path $WorkDir "$Id.stderr.log"
  $start = @{
    FilePath = $TestExe
    WorkingDirectory = $testDir
    ArgumentList = $testFlags + @($Names | ForEach-Object { "+$_" })
    RedirectStandardOutput = $outputFile
    RedirectStandardError = $errorFile
    PassThru = $true
  }
  $child = Start-Process @start
  [pscustomobject]@{ Id = $Id; Names = $Names; Child = $child; Out = $outputFile; Err = $errorFile }
}

function Read-WinFspCaseSet($Run) {
  if (!$Run.Child.WaitForExit(90000)) { throw "WinFsp $($Run.Id) timed out" }
  $output = (Get-Content -LiteralPath $Run.Out, $Run.Err -Raw) -join [Environment]::NewLine
  Write-Host $output
  Write-Host ('WinFsp {0} {1} process elapsed: {2:F2}s' -f
    $Mode, $Run.Id, ($Run.Child.ExitTime - $Run.Child.StartTime).TotalSeconds)
  $output
}

# Separate working directories let the regular directory cases run in parallel.
# Known assertions still get their own processes and exact signature checks.
$watch = [Diagnostics.Stopwatch]::StartNew()
$shardCount = if ($Mode -eq 'Directory') { 3 } else { 1 }
$runs = [Collections.Generic.List[object]]::new()
try {
  for ($shard = 0; $shard -lt $shardCount; $shard++) {
    $names = @(for ($i = $shard; $i -lt $normal.Count; $i += $shardCount) { $normal[$i] })
    if ($names.Count) { $runs.Add((Start-WinFspCaseSet "batch-$shard" $names)) }
  }

  # Run separate warning processes in bounded waves. Every process still
  # has its own work directory and must match its own exit/assertion signature.
  $warningParallelism = 3
  for ($offset = 0; $offset -lt $expectedWarnings.Count; $offset += $warningParallelism) {
    $wave = @(for ($i = $offset; $i -lt [Math]::Min($offset + $warningParallelism, $expectedWarnings.Count); $i++) {
      $name = $expectedWarnings[$i]
      $run = Start-WinFspCaseSet $name @($name)
      $runs.Add($run)
      $run
    })
    foreach ($run in $wave) {
      $name = $run.Id
      $output = Read-WinFspCaseSet $run
      $test = $run.Child
      if ($test.ExitCode -eq 0 -and $output -match "(?m)^\s*$name\.{2,}\s+OK\b") {
        $passedCount++
        continue
      }
      $assertion = if ($name -eq 'wsl_stat_test') {
        'STATUS_INVALID_INFO_CLASS == Result \|\| STATUS_NOT_IMPLEMENTED == Result'
      } else { '.+' }
      # WSL uses NtQueryInformationFile; the printed last-error pair is not its NTSTATUS return value.
      $errorPair = if ($name -eq 'wsl_stat_test') { '[0-9a-fA-F]+:\d+' } else { 'c0000022:5' }
      $expected = '(?m)^\s*ASSERT\(' + $assertion + '\) failed at ' +
                  [regex]::Escape($known[$name]) + ' \(err=' + $errorPair + '\)\r?$'
      if ($test.ExitCode -eq -1073740791 -and $output -match "(?m)^\s*$name\.{2,}\s+KO\b" -and
          $output -match $expected) {
        $control = if ($name -eq 'delete_access_test') {
          'WinFsp passthrough without backup/restore privileges'
        } elseif ($name -eq 'stream_rename_flipflop_test') {
          'OverlayFS mapped ADS directory rename'
        } elseif ($name -eq 'wsl_stat_test') {
          'WinFsp passthrough without WslFeatures'
        } else { 'WinFsp passthrough' }
        Write-Host "::warning::Known ${control} assertion: $name at $($known[$name])"
        $matchedWarnings.Add(@{ Name = $name; Control = $control; Assertion = $known[$name] })
        continue
      }
      $failures += "$name ($($test.ExitCode))"
    }
  }

  foreach ($run in $runs | Where-Object { $_.Id -like 'batch-*' }) {
    $output = Read-WinFspCaseSet $run
    $passed = @([regex]::Matches($output, '(?m)^\s*(\w+_test)\.{2,}\s+OK\b') |
      ForEach-Object { $_.Groups[1].Value })
    $missing = @($run.Names | Where-Object { $_ -notin $passed })
    $passedCount += $run.Names.Count - $missing.Count
    if ($run.Child.ExitCode -ne 0 -or $passed.Count -ne $run.Names.Count -or
        (Compare-Object $run.Names $passed)) {
      $detail = "$($run.Id) ($($run.Child.ExitCode)); $($passed.Count)/$($run.Names.Count) passed"
      if ($missing.Count) { $detail += "; no PASS: $($missing -join ', ')" }
      $failures += $detail
    }
  }
} catch {
  $failures += $_.Exception.GetBaseException().Message
  throw
} finally {
  if ($CiSummary) {
    $CiSummary.WinFsp.Add([pscustomobject]@{
      Backend = $SummaryLabel
      Mode = $Mode
      Cases = $cases.Count
      Passed = $passedCount
      Warnings = $matchedWarnings
      Errors = $failures
    })
  }
  foreach ($run in $runs) {
    if (!$run.Child.HasExited) {
      $run.Child.Kill($true)
      $run.Child.WaitForExit()
    }
    $run.Child.Dispose()
  }
}
Write-Host ('WinFsp {0} suite elapsed: {1:F2}s ({2} regular batches, {3} separate warning cases)' -f
            $Mode, $watch.Elapsed.TotalSeconds, $shardCount, $expectedWarnings.Count)

if ($failures.Count) { throw "WinFsp external tests failed: $($failures -join ', ')" }
