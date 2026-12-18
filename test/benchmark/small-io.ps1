param([string] $Sdk, [string] $Dwarfs, [string] $MkDwarfs, [uint16] $FixtureOwner,
      [uint16] $FixtureGroup, [string] $WorkDir, [string] $ResultPath)
$ErrorActionPreference = 'Stop'
$null = [IO.Directory]::CreateDirectory($WorkDir)
$srcDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../src')).Path
$profile = Join-Path $WorkDir 'profile.exe'
$client = Join-Path $WorkDir 'small-io.exe'
$include = Join-Path $Sdk 'inc'
& cl.exe /nologo /utf-8 /O2 /W3 /DOVL_PROFILE_SMALL_IO /I $include /I $srcDir (Join-Path $PSScriptRoot 'native/profile-open.c') "/Fo:$(Join-Path $WorkDir 'profile.obj')" /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$profile"
if ($LASTEXITCODE -ne 0) { throw 'Could not build small I/O profiler' }
& cl.exe /nologo /utf-8 /O2 /W3 /I $include (Join-Path $PSScriptRoot 'native/small-io.c') "/Fo:$(Join-Path $WorkDir 'small-io.obj')" "/Fe:$client"
if ($LASTEXITCODE -ne 0) { throw 'Could not build small I/O client' }
$seed = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'seed')).FullName
$data = Join-Path $seed 'read.bin'
[IO.File]::WriteAllBytes($data, [byte[]]::new(4MB))
[IO.File]::WriteAllText((Join-Path $seed 'ready.txt'), 'ready')
$digest = (Get-FileHash -LiteralPath $data).Hash
$image = Join-Path $WorkDir 'small-io.dwarfs'
& $MkDwarfs -i $seed -o $image "--set-owner=$FixtureOwner" "--set-group=$FixtureGroup" '--chmod=u+w'
if ($LASTEXITCODE -ne 0) { throw 'Could not build small I/O DwarFS fixture' }
$imageHash = (Get-FileHash -LiteralPath $image).Hash
$rows = [Collections.Generic.List[object]]::new()
function Get-IoCounts($Buckets, [string[]] $Keys) {
    $sum = 0L
    foreach ($key in $Keys) { $sum += [long]$Buckets[$key].calls }
    $sum
}
function Get-IoAverage($Buckets, [string[]] $Keys, [long] $Operations) {
    $sum = 0.0
    foreach ($key in $Keys) { $sum += 1e6 * [long]$Buckets[$key].ticks / [long]$Buckets[$key].frequency }
    $sum / $Operations
}
function Measure-SmallIo([string] $Pair, [string] $Lower, [string] $Upper) {
    foreach ($operation in @('read', 'write')) {
        foreach ($mode in @('sync', 'async')) {
            $tag = "small-io-$Pair-$operation-$mode"
            $path = Join-Path $root $tag
            $ready = Join-Path $path 'ready.txt'
            $backing = [IO.Directory]::CreateDirectory((Join-Path $Upper "$operation-$mode")).FullName
            $file = "$operation.bin"
            $upperFile = Join-Path $backing $file
            if ($operation -eq 'write') { [IO.File]::Copy($data, $upperFile) }
            $csv = Join-Path $WorkDir "$tag-raw.csv"
            $token = [guid]::NewGuid().ToString('N')
            $cmd = "ovl-small-io-command-$token"
            $reply = "ovl-small-io-ack-$token"
            $command = [Threading.EventWaitHandle]::new($false, 'AutoReset', $cmd)
            $ack = [Threading.EventWaitHandle]::new($false, 'AutoReset', $reply)
            $process = $null
            try {
                $process = Start-Filesystem $profile @('-l', $Lower, '-u', $backing, '-m', $tag, $cmd, $reply, $csv)
                Wait-Path $ready $process
                $null = $command.Set()
                if (!$ack.WaitOne(5000)) { throw "$tag profiler did not start" }
                $clientOutput = & $client (Join-Path $path $file) $operation $mode
                if ($LASTEXITCODE -ne 0) { throw "$tag client failed: $LASTEXITCODE" }
                $sample = $clientOutput | ConvertFrom-Csv
                $null = $command.Set()
                if (!$ack.WaitOne(5000)) { throw "$tag profiler did not finish" }
            } finally {
                try { Stop-Filesystem $process }
                finally { $command.Dispose(); $ack.Dispose() }
            }
            Wait-Path $ready $null -Unmounted
            if ($operation -eq 'write') {
                $actual = [IO.File]::ReadAllBytes($upperFile)
                if ($actual.Length -ne 4MB -or $actual[19 * 4096] -ne 0xA7 -or
                    $actual[((257 * 767 + 19) % 1024) * 4096 + 4095] -ne 0xA7 -or
                    $actual[((257 * 1023 + 19) % 1024) * 4096] -ne 0) {
                    throw "$tag wrote unexpected bytes"
                }
            } elseif ([IO.File]::Exists($upperFile)) { throw "$tag copied a read-only file" }
            $buckets = @{}
            Import-Csv -LiteralPath $csv | ForEach-Object { $buckets[$_.category] = $_ }
            $callback = "Callback.$operation" + '_inclusive'
            $n = Get-IoCounts $buckets $callback
            $created = Get-IoCounts $buckets 'Io.create_event'
            $closed = Get-IoCounts $buckets 'Io.close_event'
            if ($n -ne [long]$sample.operations -or $n -ne 768 -or $created -ne $closed -or $created -gt $n) {
                throw "$tag mismatched requests or events: operations=$($sample.operations) callbacks=$n created=$created closed=$closed"
            }
            $infoKeys = @('Io.write_all_info', 'Io.write_other_native_info', 'Io.write_legacy_info', 'Io.write_extended_info')
            $infoCalls = Get-IoCounts $buckets $infoKeys
            $all = Get-IoCounts $buckets 'Io.write_all_info'
            $legacy = Get-IoCounts $buckets 'Io.write_legacy_info'
            if (($operation -eq 'write' -and ($infoCalls -lt $n -or $all -ne $n -or $legacy -gt $n)) -or
                ($operation -eq 'read' -and $infoCalls)) {
                throw "$tag mismatched metadata counters: all=$all legacy=$legacy calls=$infoCalls"
            }
            $cb = Get-IoAverage $buckets $callback $n
            $eventCost = Get-IoAverage $buckets @('Io.create_event', 'Io.close_event') $n
            $info = Get-IoAverage $buckets $infoKeys $n
            $wait = Get-IoAverage $buckets 'Io.await_completion' $n
            $row = [pscustomobject]@{
                pair = $Pair; operation = $operation; handle = $mode; operations = $n
                p50_us = $sample.p50_us; p95_us = $sample.p95_us
                callback_avg_us = $cb; event_avg_us = $eventCost; event_share_pct = 100.0 * $eventCost / $cb
                event_count = $created; await_count = Get-IoCounts $buckets 'Io.await_completion'
                await_avg_us = $wait; info_avg_us = $info; info_share_pct = 100.0 * $info / $cb
                info_calls = $infoCalls; all_info_calls = $all; legacy_calls = $legacy
                all_info_nonzero_status = Get-IoCounts $buckets 'Io.write_all_info_nonzero_status'
            }
            $rows.Add($row)
            Write-Host ('SMALL-IO {0} {1} {2} n={3} p50_us={4} p95_us={5} callback_us={6:F3} events={7} event_us={8:F3} wait_us={9:F3} info_us={10:F3} all={11} legacy={12}' -f
                $Pair, $operation, $mode, $n, $row.p50_us, $row.p95_us, $cb, $created, $eventCost, $wait, $info, $all, $legacy)
        }
    }
}
$disk = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'disk-upper')).FullName
$diskDwarfs = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'dwarfs-upper')).FullName
Measure-SmallIo 'ntfs-ntfs' $seed $disk
$lower = Join-Path $root 'small-io-lower'
$lowerReady = Join-Path $lower 'ready.txt'
$process = Start-Filesystem $Dwarfs @($image, 'small-io-lower', '-o', 'case_insensitive')
try {
    Wait-Path $lowerReady $process
    Measure-SmallIo 'dwarfs-ntfs' $lower $diskDwarfs
    Invoke-Memfs 'small-io-memory' -Body {
        param($Memory)
        Measure-SmallIo 'dwarfs-memfs' $lower $Memory
    }
} finally {
    Stop-Filesystem $process
}
Wait-Path $lowerReady $null -Unmounted
if ((Get-FileHash -LiteralPath $image).Hash -ne $imageHash -or (Get-FileHash -LiteralPath $data).Hash -ne $digest) {
    throw 'Small I/O changed a lower fixture'
}
if ($rows.Count -ne 12) { throw 'Incomplete small I/O matrix' }
$rows | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
