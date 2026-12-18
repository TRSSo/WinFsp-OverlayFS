# Run inside mount-matrix.ps1 so WinFsp, DwarFS and fixture ownership match CI.
param(
    [Parameter(Mandatory)] [string] $Sdk,
    [Parameter(Mandatory)] [string] $Probe,
    [Parameter(Mandatory)] [string] $Dwarfs,
    [Parameter(Mandatory)] [string] $MkDwarfs,
    [Parameter(Mandatory)] [uint16] $FixtureOwner,
    [Parameter(Mandatory)] [uint16] $FixtureGroup,
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory)] [string] $ResultPath
)

$ErrorActionPreference = 'Stop'
$null = [IO.Directory]::CreateDirectory($WorkDir)
$source = Join-Path $PSScriptRoot 'native/profile-open.c'
$srcDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../src')).Path
$profile = Join-Path $WorkDir 'profile.exe'
& cl.exe /nologo /utf-8 /O2 /W3 /DOVL_PROFILE_OVERWRITE_OPTIONS /I (Join-Path $Sdk 'inc') /I $srcDir $source "/Fo:$(Join-Path $WorkDir 'profile.obj')" /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$profile"
if ($LASTEXITCODE -ne 0) { throw 'Could not build the copy-up profiler' }

$cases = @('read-only', 'read-write-close', 'timestamp', 'truncate-existing', 'native-overwrite')
$rounds = 5
$seed = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'seed')).FullName
$template = Join-Path $WorkDir 'payload.bin'
$data = [byte[]]::new(16MB)
[Random]::new(265).NextBytes($data)
[IO.File]::WriteAllBytes($template, $data)
$data = $null
$digest = (Get-FileHash -LiteralPath $template).Hash
$targetTime = [datetime]::new(2021, 5, 4, 3, 2, 0, [DateTimeKind]::Utc)
[IO.File]::WriteAllText((Join-Path $seed 'ready.txt'), 'ready')
foreach ($operation in $cases) {
    foreach ($round in 1..$rounds) {
        [IO.File]::Copy($template, (Join-Path $seed "$operation-$round.bin"))
    }
}
$image = Join-Path $WorkDir 'copy-open.dwarfs'
& $MkDwarfs -i $seed -o $image "--set-owner=$FixtureOwner" "--set-group=$FixtureGroup" '--chmod=u+w'
if ($LASTEXITCODE -ne 0) { throw 'Could not build copy-open DwarFS fixture' }
$imageHash = (Get-FileHash -LiteralPath $image).Hash
$rows = [Collections.Generic.List[object]]::new()

function Measure-CopyOpen([string] $Pair, [string] $Lower, [string] $Upper) {
    foreach ($operation in $cases) {
        $tag = "copy-open-$Pair-$operation"
        $path = Join-Path $root $tag
        $ready = Join-Path $path 'ready.txt'
        $backing = [IO.Directory]::CreateDirectory((Join-Path $Upper $operation)).FullName
        $csv = Join-Path $WorkDir "$tag-counters.csv"
        $token = [guid]::NewGuid().ToString('N')
        $beginName = "ovl-copy-open-command-$token"
        $ackName = "ovl-copy-open-ack-$token"
        $command = [Threading.EventWaitHandle]::new($false, 'AutoReset', $beginName)
        $ack = [Threading.EventWaitHandle]::new($false, 'AutoReset', $ackName)
        $process = $null
        $times = [Collections.Generic.List[double]]::new()
        try {
            $process = Start-Filesystem $profile @('-l', $Lower, '-u', $backing, '-m', $tag, $beginName, $ackName, $csv)
            Wait-Path $ready $process
            $null = $command.Set()
            if (!$ack.WaitOne(5000)) { throw "$tag profiler did not start" }
            foreach ($round in 1..$rounds) {
                $name = "$operation-$round.bin"
                $mounted = Join-Path $path $name
                if ([IO.File]::Exists((Join-Path $backing $name))) { throw "$tag did not start on lower" }
                $clock = [Diagnostics.Stopwatch]::StartNew()
                switch ($operation) {
                    'read-only' { [IO.File]::OpenRead($mounted).Dispose() }
                    'read-write-close' { [IO.File]::Open($mounted, 'Open', 'ReadWrite', 'ReadWrite').Dispose() }
                    'timestamp' { [IO.File]::SetLastWriteTimeUtc($mounted, $targetTime) }
                    'truncate-existing' { [IO.File]::Open($mounted, 'Truncate', 'Write', 'ReadWrite').Dispose() }
                    'native-overwrite' {
                        $elapsedUs = & $Probe '--measure-native-overwrite' $mounted
                        if ($LASTEXITCODE -ne 0 -or "$elapsedUs" -notmatch '^\d+
            }
            $null = $command.Set()
            if (!$ack.WaitOne(5000)) { throw "$tag profiler did not finish" }
        } finally {
            try { Stop-Filesystem $process }
            finally { $command.Dispose(); $ack.Dispose() }
        }
        Wait-Path $ready $null -Unmounted
        $copy = Import-Csv -LiteralPath $csv | Where-Object category -eq 'Copy.write_data'
        if (!$copy -or 'bytes' -notin $copy.PSObject.Properties.Name) { throw "$tag missing copy counters" }
        $bytes = [long]$copy.bytes
        $writes = [long]$copy.calls
        if ($operation -in @('read-only', 'native-overwrite') -and ($bytes -or $writes)) {
            throw "$tag copied old data: $bytes bytes in $writes writes"
        }
        foreach ($round in 1..$rounds) {
            $name = "$operation-$round.bin"
            $original = Join-Path $Lower $name
            $upperFile = Join-Path $backing $name
            if ((Get-FileHash -LiteralPath $original).Hash -ne $digest -or
                [IO.File]::GetLastWriteTimeUtc($original) -eq $targetTime) {
                throw "$tag modified the lower file"
            }
            $exists = [IO.File]::Exists($upperFile)
            switch ($operation) {
                'read-only' {
                    if ($exists) { throw "$tag published an upper file on a read-only open" }
                }
                'read-write-close' {
                    if ($exists -and (Get-FileHash -LiteralPath $upperFile).Hash -ne $digest) {
                        throw "$tag changed contents while opening for write"
                    }
                }
                'timestamp' {
                    if (!$exists -or [IO.File]::GetLastWriteTimeUtc($upperFile) -ne $targetTime -or
                        (Get-FileHash -LiteralPath $upperFile).Hash -ne $digest) {
                        throw "$tag did not preserve contents and update the timestamp"
                    }
                }
                { $_ -in @('truncate-existing', 'native-overwrite') } {
                    if (!$exists -or [IO.FileInfo]::new($upperFile).Length -ne 0) { throw "$tag did not truncate the upper file" }
                }
            }
            $rows.Add([pscustomobject]@{
                pair = $Pair
                operation = $operation
                round = $round
                milliseconds = $times[$round - 1]
                group_copy_bytes = $bytes
                group_copy_writes = $writes
                mean_copy_mib = $bytes / $rounds / 1MB
                mean_copy_writes = $writes / $rounds
            })
        }
        Write-Host "COPY-OPEN $Pair $operation operations=$rounds copied_bytes=$bytes backing_writes=$writes"
    }
}

$disk = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'disk-upper')).FullName
$diskDwarfs = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'dwarfs-upper')).FullName
Measure-CopyOpen 'ntfs-ntfs' $seed $disk
$lower = Join-Path $root 'copy-open-lower'
$lowerReady = Join-Path $lower 'ready.txt'
$process = Start-Filesystem $Dwarfs @($image, 'copy-open-lower', '-o', 'case_insensitive')
try {
    Wait-Path $lowerReady $process
    Measure-CopyOpen 'dwarfs-ntfs' $lower $diskDwarfs
    Invoke-Memfs 'copy-open-memory' -Body {
        param($Memory)
        Measure-CopyOpen 'dwarfs-memfs' $lower $Memory
    }
} finally {
    Stop-Filesystem $process
}
Wait-Path $lowerReady $null -Unmounted
if ((Get-FileHash -LiteralPath $image).Hash -ne $imageHash) { throw 'Copy-open DwarFS image changed' }
if ($rows.Count -ne (3 * $cases.Count * $rounds)) { throw 'Incomplete copy-open matrix' }
$rows | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
) { throw "$tag native overwrite probe failed" }
                    }
                }
                $elapsed = if ($operation -eq 'native-overwrite') { [long]$elapsedUs / 1000.0 }
                           else { $clock.Elapsed.TotalMilliseconds }
                $times.Add($elapsed)
            }
            $null = $command.Set()
            if (!$ack.WaitOne(5000)) { throw "$tag profiler did not finish" }
        } finally {
            try { Stop-Filesystem $process }
            finally { $command.Dispose(); $ack.Dispose() }
        }
        Wait-Path $ready $null -Unmounted
        $copy = Import-Csv -LiteralPath $csv | Where-Object category -eq 'Copy.write_data'
        if (!$copy -or 'bytes' -notin $copy.PSObject.Properties.Name) { throw "$tag missing copy counters" }
        $bytes = [long]$copy.bytes
        $writes = [long]$copy.calls
        if ($operation -eq 'read-only' -and ($bytes -or $writes)) { throw "$tag copied on a read-only open" }
        foreach ($round in 1..$rounds) {
            $name = "$operation-$round.bin"
            $original = Join-Path $Lower $name
            $upperFile = Join-Path $backing $name
            if ((Get-FileHash -LiteralPath $original).Hash -ne $digest -or
                [IO.File]::GetLastWriteTimeUtc($original) -eq $targetTime) {
                throw "$tag modified the lower file"
            }
            $exists = [IO.File]::Exists($upperFile)
            switch ($operation) {
                'read-only' {
                    if ($exists) { throw "$tag published an upper file on a read-only open" }
                }
                'read-write-close' {
                    if ($exists -and (Get-FileHash -LiteralPath $upperFile).Hash -ne $digest) {
                        throw "$tag changed contents while opening for write"
                    }
                }
                'timestamp' {
                    if (!$exists -or [IO.File]::GetLastWriteTimeUtc($upperFile) -ne $targetTime -or
                        (Get-FileHash -LiteralPath $upperFile).Hash -ne $digest) {
                        throw "$tag did not preserve contents and update the timestamp"
                    }
                }
                'truncate-existing' {
                    if (!$exists -or [IO.FileInfo]::new($upperFile).Length -ne 0) { throw "$tag did not truncate the upper file" }
                }
            }
            $rows.Add([pscustomobject]@{
                pair = $Pair
                operation = $operation
                round = $round
                milliseconds = $times[$round - 1]
                group_copy_bytes = $bytes
                group_copy_writes = $writes
                mean_copy_mib = $bytes / $rounds / 1MB
                mean_copy_writes = $writes / $rounds
            })
        }
        Write-Host "COPY-OPEN $Pair $operation operations=$rounds copied_bytes=$bytes backing_writes=$writes"
    }
}

$disk = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'disk-upper')).FullName
$diskDwarfs = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'dwarfs-upper')).FullName
Measure-CopyOpen 'ntfs-ntfs' $seed $disk
$lower = Join-Path $root 'copy-open-lower'
$lowerReady = Join-Path $lower 'ready.txt'
$process = Start-Filesystem $Dwarfs @($image, 'copy-open-lower', '-o', 'case_insensitive')
try {
    Wait-Path $lowerReady $process
    Measure-CopyOpen 'dwarfs-ntfs' $lower $diskDwarfs
    Invoke-Memfs 'copy-open-memory' -Body {
        param($Memory)
        Measure-CopyOpen 'dwarfs-memfs' $lower $Memory
    }
} finally {
    Stop-Filesystem $process
}
Wait-Path $lowerReady $null -Unmounted
if ((Get-FileHash -LiteralPath $image).Hash -ne $imageHash) { throw 'Copy-open DwarFS image changed' }
if ($rows.Count -ne (3 * $cases.Count * $rounds)) { throw 'Incomplete copy-open matrix' }
$rows | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
