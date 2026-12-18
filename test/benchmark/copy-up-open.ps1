# Run inside mount-matrix.ps1 so WinFsp, DwarFS and fixture ownership match CI.
param(
    [Parameter(Mandatory)] [string] $Sdk,
    [Parameter(Mandatory)] [string] $OverlayPath,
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

$rounds = 5
$layouts = [ordered]@{
    'flow-shrink-write' = @{ Mode = 'Open'; Access = 'ReadWrite'; Length = 8MB; Resize = $true; Offset = 8MB - 64 }
    'flow-extend-write' = @{ Mode = 'Open'; Access = 'ReadWrite'; Length = 17MB; Resize = $true; Offset = 17MB - 64 }
    'flow-partial-write' = @{ Mode = 'Open'; Access = 'ReadWrite'; Length = 16MB; Resize = $false; Offset = 4MB }
    'flow-read-close' = @{ Mode = 'Open'; Access = 'ReadWrite'; Length = 16MB; Resize = $false; Offset = $null }
    'flow-lazy-truncate-write' = @{ Mode = 'Truncate'; Access = 'Write'; Length = 0; Resize = $false; Offset = 0; Lazy = $true }
    'flow-lazy-write-close' = @{ Mode = 'Open'; Access = 'Write'; Length = 16MB; Resize = $false; Offset = $null; Lazy = $true; NoIo = $true }
    'flow-lazy-partial-write' = @{ Mode = 'Open'; Access = 'Write'; Length = 16MB; Resize = $false; Offset = 4MB; Lazy = $true }
    'flow-lazy-two-writers' = @{ Mode = 'Open'; Access = 'Write'; Length = 16MB; Resize = $false; Offset = 4MB; OtherOffset = 8MB; Lazy = $true }
    'flow-lazy-racing-writers' = @{ Length = 16MB; Offset = 4MB; OtherOffset = 8MB; Lazy = $true }
    'flow-lazy-shrink-write' = @{ Mode = 'Open'; Access = 'Write'; Length = 8MB; Resize = $true; Offset = 8MB - 64; Lazy = $true }
    'flow-lazy-delete-share' = @{ Mode = 'Open'; Access = 'Write'; Share = 'ReadWrite, Delete'; Length = 16MB; Resize = $false; Offset = $null; Lazy = $true; Eager = $true; NoIo = $true }
    'flow-lazy-readable' = @{ Mode = 'Open'; Access = 'ReadWrite'; Length = 16MB; Resize = $false; Offset = $null; Lazy = $true; Eager = $true }
    'flow-lazy-retained-reader' = @{ Length = 16MB; Retained = $true; Lazy = $true }
}
$cases = @('read-only', 'read-write-close', 'timestamp', 'truncate-existing', 'native-overwrite') + @($layouts.Keys)
$patch = [Text.Encoding]::ASCII.GetBytes('OverlayFS retained write')
$seed = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'seed')).FullName
$template = Join-Path $WorkDir 'payload.bin'
$data = [byte[]]::new(16MB)
[Random]::new(265).NextBytes($data)
[IO.File]::WriteAllBytes($template, $data)
$expectedFlowHash = @{}
foreach ($operation in $layouts.Keys) {
    $layout = $layouts[$operation]
    $want = [byte[]]::new([Math]::Max($layout.Length, ($layout.Offset + $patch.Length)))
    [Buffer]::BlockCopy($data, 0, $want, 0, [Math]::Min($layout.Length, $data.Length))
    if ($null -ne $layout.Offset) { [Buffer]::BlockCopy($patch, 0, $want, $layout.Offset, $patch.Length) }
    if ($layout.OtherOffset) { [Buffer]::BlockCopy($patch, 0, $want, $layout.OtherOffset, $patch.Length) }
    if ($layout.Retained) { $want[0] = $want[0] -bxor 255 }
    $expectedFlowHash[$operation] = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($want))
}
$firstBytes = [Convert]::ToHexString($data, 0, 64)
$data = $want = $null
$digest = (Get-FileHash -LiteralPath $template).Hash
$targetTime = [datetime]::new(2021, 5, 4, 3, 2, 0, [DateTimeKind]::Utc)
[IO.File]::WriteAllText((Join-Path $seed 'ready.txt'), 'ready')
[IO.File]::Copy($template, (Join-Path $seed 'lazy-failure.bin'))
foreach ($operation in $cases) {
    $caseRounds = if ($layouts.Contains($operation)) { 1 } else { $rounds }
    foreach ($round in 1..$caseRounds) {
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
        $caseRounds = if ($layouts.Contains($operation)) { 1 } else { $rounds }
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
            $options = @('-l', $Lower, '-u', $backing, '-m', $tag)
            $process = Start-Filesystem $profile ($options + @($beginName, $ackName, $csv))
            Wait-Path $ready $process
            $null = $command.Set()
            if (!$ack.WaitOne(5000)) { throw "$tag profiler did not start" }
            foreach ($round in 1..$caseRounds) {
                $name = "$operation-$round.bin"
                $mounted = Join-Path $path $name
                if ([IO.File]::Exists((Join-Path $backing $name))) { throw "$tag did not start on lower" }
                $clock = [Diagnostics.Stopwatch]::StartNew()
                switch ($operation) {
                    'read-only' { [IO.File]::OpenRead($mounted).Dispose() }
                    'read-write-close' { [IO.File]::Open($mounted, 'Open', 'ReadWrite', 'ReadWrite').Dispose() }
                    'timestamp' { [IO.File]::SetLastWriteTimeUtc($mounted, $targetTime) }
                    'truncate-existing' { [IO.File]::Open($mounted, 'Truncate', 'Write', 'ReadWrite').Dispose() }
                    'flow-lazy-racing-writers' {
                        & $Probe '--mounted-lazy-writers' $mounted
                        if ($LASTEXITCODE -ne 0) { throw "$tag overlapping writers failed: $LASTEXITCODE" }
                    }
                    { $layouts[$_].Retained } {
                        & $Probe '--lazy-retained-reader' $mounted
                        if ($LASTEXITCODE -ne 0) { throw "$tag old/new reader visibility did not match: $LASTEXITCODE" }
                    }
                    { $_ -ne 'flow-lazy-racing-writers' -and $layouts.Contains($_) -and !$layouts[$_].Retained } {
                        $layout = $layouts[$operation]
                        $share = if ($layout.Share) { $layout.Share } else { 'ReadWrite' }
                        $file = [IO.File]::Open($mounted, $layout.Mode, $layout.Access, $share)
                        $other = $null
                        try {
                            if ($layout.OtherOffset) { $other = [IO.File]::Open($mounted, 'Open', 'Write', 'ReadWrite') }
                            if ($layout.Lazy -and !$layout.Eager -and $layout.Mode -eq 'Open' -and
                                [IO.File]::Exists((Join-Path $backing $name))) { throw "$tag copied during open" }
                            if ($layout.Resize) { $file.SetLength($layout.Length) }
                            if ($null -ne $layout.Offset) {
                                $file.Position = $layout.Offset
                                $file.Write($patch, 0, $patch.Length)
                                $file.Flush($true)
                                if ($other) {
                                    $other.Position = $layout.OtherOffset
                                    $other.Write($patch, 0, $patch.Length)
                                    $other.Flush($true)
                                }
                            } elseif (!$layout.NoIo) {
                                $read = [byte[]]::new(64)
                                if ($file.Read($read, 0, $read.Length) -ne $read.Length -or
                                    [Convert]::ToHexString($read) -cne $firstBytes) {
                                    throw "$tag did not return the original bytes"
                                }
                            }
                        } finally {
                            try { if ($other) { $other.Dispose() } }
                            finally { $file.Dispose() }
                        }
                    }
                    'native-overwrite' {
                        $elapsedUs = & $Probe '--measure-native-overwrite' $mounted
                        if ($LASTEXITCODE -ne 0 -or "$elapsedUs" -notmatch '^\d+$') { throw "$tag native overwrite probe failed" }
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
        if ($operation -in @('read-only', 'native-overwrite', 'truncate-existing', 'flow-lazy-truncate-write', 'flow-lazy-write-close') -and
            ($bytes -or $writes)) {
            throw "$tag copied old data: $bytes bytes in $writes writes"
        }
        if ($operation -eq 'flow-lazy-racing-writers' -and $bytes -notin @(16MB, 32MB)) {
            throw "$tag unexpected copy traffic from overlapping writers: $bytes"
        }
        if ($operation -in @('flow-lazy-partial-write', 'flow-lazy-two-writers', 'flow-lazy-shrink-write',
                            'flow-lazy-delete-share', 'flow-lazy-readable',
                            'flow-lazy-retained-reader') -and $bytes -ne 16MB) {
            throw "$tag expected one full copy, got $bytes bytes"
        }
        foreach ($round in 1..$caseRounds) {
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
                'flow-lazy-write-close' {
                    if ($exists) { throw "$tag published an upper file without a mutation" }
                    break
                }
                { $layouts.Contains($_) } {
                    if ((!$exists -and $operation -ne 'flow-read-close') -or
                        ($exists -and (Get-FileHash -LiteralPath $upperFile).Hash -ne $expectedFlowHash[$operation])) {
                        throw "$tag unexpected bytes in the upper after the flow"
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
                mean_copy_mib = $bytes / $caseRounds / 1MB
                mean_copy_writes = $writes / $caseRounds
            })
        }
        Write-Host "COPY-OPEN $Pair $operation operations=$caseRounds copied_bytes=$bytes backing_writes=$writes"
    }
}

function Assert-MountedWriteOpenError([string] $Path, [int] $Expected) {
    $opened = $null
    $code = 0
    try {
        $opened = [IO.File]::Open($Path, 'Open', 'Write', 'ReadWrite')
    } catch {
        $code = $_.Exception.GetBaseException().HResult -band 0xffff
    } finally {
        if ($opened) { $opened.Dispose() }
    }
    if ($code -ne $Expected) { throw "Expected write-open error $Expected, got $code for $Path" }
}

function Test-LazyLowCapacity([string] $Lower, [string] $Upper) {
    $tag = 'lazy-capacity-check'
    $mount = Join-Path $root $tag
    $mounted = Join-Path $mount 'lazy-failure.bin'
    $backing = Join-Path $Upper 'lazy-failure.bin'
    $server = Start-Filesystem $OverlayPath @('-l', $Lower, '-u', $Upper, '-m', $tag)
    try {
        Wait-Path $mounted $server
        $handle = [IO.FileStream]::new($mounted, 'Open', 'Write', 'ReadWrite', 1)
        $code = 0
        try {
            if ([IO.File]::Exists($backing)) { throw 'Low-capacity lazy open published data' }
            try {
                $handle.Position = 64
                $handle.Write($patch, 0, $patch.Length)
                $handle.Flush($true)
            } catch { $code = $_.Exception.GetBaseException().HResult -band 0xffff }
        } finally { $handle.Dispose() }
        if ($code -notin @(39, 112) -or [IO.File]::Exists($backing)) {
            throw "Lazy partial write did not fail cleanly on a 1 MiB upper: Win32 $code"
        }
        if (@(Get-ChildItem -LiteralPath $Upper -Force -File -Recurse |
                Where-Object Name -ne '.ready').Count) { throw 'Failed lazy copy left files in upper staging' }
        $handle = [IO.File]::Open($mounted, 'Truncate', 'Write', 'ReadWrite')
        try {
            $handle.Write($patch, 0, $patch.Length)
            $handle.Flush($true)
        } finally { $handle.Dispose() }
    } finally { Stop-Filesystem $server }
    Wait-Path $mounted $null -Unmounted
    if ((Get-FileHash -LiteralPath (Join-Path $Lower 'lazy-failure.bin')).Hash -ne $digest -or
        (Get-FileHash -LiteralPath $backing).Hash -ne [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($patch))) {
        throw 'Low-capacity truncate retry changed lower data or lost the new upper content'
    }
    Write-Host "PASS lazy full-copy disk-full rollback and truncate retry / DwarFS-MemFS / Win32 $code"
}

$disk = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'disk-upper')).FullName
$diskDwarfs = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'dwarfs-upper')).FullName
Measure-CopyOpen 'ntfs-ntfs' $seed $disk

# A deny ACE on an otherwise ordinary lower file must still fail at Open.
$deniedLower = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'denied-lower')).FullName
$deniedUpper = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'denied-upper')).FullName
$deniedFile = Join-Path $deniedLower 'denied.bin'
[IO.File]::WriteAllText((Join-Path $deniedLower 'ready.txt'), 'ready')
[IO.File]::WriteAllText($deniedFile, 'lower data')
$identity = [Security.Principal.WindowsIdentity]::GetCurrent()
try {
    $acl = Get-Acl -LiteralPath $deniedFile
    $acl.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new($identity.User, 'WriteData', 'Deny'))
    Set-Acl -LiteralPath $deniedFile -AclObject $acl
} finally { $identity.Dispose() }
Assert-MountedWriteOpenError $deniedFile 5
$deniedTag = 'copy-open-acl'
$deniedMount = Join-Path $root $deniedTag
$deniedProcess = Start-Filesystem $OverlayPath @('-l', $deniedLower, '-u', $deniedUpper, '-m', $deniedTag)
try {
    Wait-Path (Join-Path $deniedMount 'ready.txt') $deniedProcess
    Assert-MountedWriteOpenError (Join-Path $deniedMount 'denied.bin') 5
    if ([IO.File]::Exists((Join-Path $deniedUpper 'denied.bin'))) {
        throw 'An ACL-denied write open published an upper file'
    }
} finally { Stop-Filesystem $deniedProcess }
Wait-Path (Join-Path $deniedMount 'ready.txt') $null -Unmounted
Write-Host 'PASS default lazy path: write denied at Open by the lower DACL / NTFS-NTFS'

# Size-zero materialization must retain named streams and EAs.
$metadataName = 'lazy-metadata.bin'
$metadataLower = Join-Path $seed $metadataName
$metadataUpper = [IO.Directory]::CreateDirectory((Join-Path $disk 'lazy-metadata')).FullName
[IO.File]::Copy($template, $metadataLower)
Set-Content -LiteralPath $metadataLower -Stream 'keep' -Value 'retained ADS' -NoNewline
& $Probe '--native-ea' 'set' $metadataLower
if ($LASTEXITCODE -ne 0) { throw 'Could not seed lazy overwrite EAs' }
$metadataTag = 'copy-open-lazy-metadata'
$metadataPath = Join-Path (Join-Path $root $metadataTag) $metadataName
$metadataProcess = Start-Filesystem $OverlayPath @('-l', $seed, '-u', $metadataUpper, '-m', $metadataTag)
try {
    Wait-Path $metadataPath $metadataProcess
    $reader = [IO.File]::Open($metadataPath, 'Open', 'Read', 'Read')
    try { Assert-MountedWriteOpenError $metadataPath 32 }
    finally { $reader.Dispose() }
    if ([IO.File]::Exists((Join-Path $metadataUpper $metadataName))) {
        throw 'A sharing-denied write open published an upper file'
    }
    [IO.File]::Open($metadataPath, 'Truncate', 'Write', 'ReadWrite').Dispose()
} finally { Stop-Filesystem $metadataProcess }
Wait-Path $metadataPath $null -Unmounted
$metadataBacking = Join-Path $metadataUpper $metadataName
& $Probe '--match-eas' $metadataLower $metadataBacking
if ($LASTEXITCODE -ne 0 -or [IO.FileInfo]::new($metadataBacking).Length -ne 0 -or
    (Get-Content -LiteralPath $metadataBacking -Stream 'keep' -Raw) -cne 'retained ADS' -or
    (Get-FileHash -LiteralPath $metadataLower).Hash -ne $digest) {
    throw 'Lazy zero-size materialization changed ADS, EAs or original data'
}
Write-Host 'PASS default lazy path: sharing denied at Open, size-zero preserves ADS and EAs / NTFS-NTFS'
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
    Invoke-Memfs 'copy-open-low-capacity' -MaxFileBytes 1MB -Body {
        param($Memory)
        Test-LazyLowCapacity $lower $Memory
    }
} finally {
    Stop-Filesystem $process
}
Wait-Path $lowerReady $null -Unmounted
if ((Get-FileHash -LiteralPath $image).Hash -ne $imageHash) { throw 'Copy-open DwarFS image changed' }
if ($rows.Count -ne (3 * (($cases.Count - $layouts.Count) * $rounds + $layouts.Count))) { throw 'Incomplete copy-open matrix' }
$rows | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
