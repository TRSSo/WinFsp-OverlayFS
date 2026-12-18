# Optional diagnostic runs, separate from the uninstrumented save benchmark.
param([Parameter(Mandatory)] [string] $Sdk, [Parameter(Mandatory)] [string] $ResultPath,
      [switch] $LazyOnly)

$traceRoot = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'save-trace')).FullName
$source = Join-Path $PSScriptRoot 'native/profile-open.c'
$srcDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../src')).Path
$profile = Join-Path $traceRoot 'profile.exe'
& cl.exe /nologo /utf-8 /O2 /W3 /DOVL_PROFILE_SAVE_APIS /I (Join-Path $Sdk 'inc') /I $srcDir $source "/Fo:$(Join-Path $traceRoot 'profile.obj')" /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$profile"
if ($LASTEXITCODE -ne 0) { throw 'Could not build the Notepad++ save callback profiler' }

$settings = [IO.Directory]::CreateDirectory((Join-Path $traceRoot 'settings')).FullName
Copy-Item -LiteralPath (Join-Path $fixture "$relative\config.xml") -Destination $settings
$payload = $saveBenchPayloads['1 MiB']
$traceDocument = Get-SaveBenchDocument $payload.Length 1
$rows = [Collections.Generic.List[object]]::new()
$named = [Collections.Generic.List[object]]::new()
$byRole = [Collections.Generic.List[object]]::new()
$parentRows = [Collections.Generic.List[object]]::new()
$lazyRows = [Collections.Generic.List[object]]::new()
$documentPath = "\$relative\$traceDocument"
$editorDirectory = "\$relative\"
$caseMode = [StringComparison]::OrdinalIgnoreCase
$roles = @('document', 'ancestors', 'volume root', 'other editor paths', 'outside editor directory')
$namedCallbacks = @('Callback.open_inclusive', 'Callback.security_by_name_inclusive')

function Get-SavePathRole([string] $Path) {
    if ($Path.Equals($documentPath, $caseMode) -or $Path.StartsWith($documentPath + ':', $caseMode)) { return 'document' }
    if ($Path -eq '\') { return 'volume root' }
    if ($documentPath.StartsWith($Path.TrimEnd('\') + '\', $caseMode)) { return 'ancestors' }
    if ($Path.StartsWith($editorDirectory, $caseMode)) { return 'other editor paths' }
    return 'outside editor directory'
}


function Set-SaveTraceMark($App, [char] $Mark) {
    # Exactly one edit; do not resend a character when its acknowledgment is lost.
    if ([OvlPortableEditor]::SendWithTimeout($App.Editor, 2318, 0, 3000) -eq -1 -or
        [OvlPortableEditor]::SendWithTimeout($App.Editor, 0x102, [int]$Mark, 3000) -eq -1) {
        throw 'Could not edit the trace document'
    }
}

function Trace-Save([string] $Arm, [string] $Phase, [int] $Round, [string] $Upper = '') {
    $tag = "trace-$Arm-$Phase-$Round"
    $token = [guid]::NewGuid().ToString('N')
    $cmd = "overlay-save-trace-command-$token"
    $ackName = "overlay-save-trace-ack-$token"
    $capture = Join-Path $traceRoot "$tag.csv"
    $nameCapture = Join-Path $traceRoot "$tag-paths.csv"
    $signal = [Threading.EventWaitHandle]::new($false, 'AutoReset', $cmd)
    $ack = [Threading.EventWaitHandle]::new($false, 'AutoReset', $ackName)
    $state = $app = $null
    try {
        $mode = if ($Arm -like '*-lazy') { 'lazy-write' }
                elseif ($Arm -eq 'memfs-batch-upper') { 'batch-upper' } else { 'default' }
        $profileArgs = if ($LazyOnly) { @("--profile-document=$documentPath", $cmd, $ackName, $capture) }
                       else { @("--profile-names=$nameCapture", $cmd, $ackName, $capture) }
        $state = New-PortableMount $mode $tag -UpperPath $Upper -ProfileExe $profile -ProfileArgs $profileArgs
        $file = Join-Path $relative $traceDocument
        $backing = Join-Path $state.Upper $file
        $app = Open-PortableEditor $state.Mount $settings -Name $traceDocument -Length $payload.Length
        if ([IO.File]::Exists($backing)) { throw "$tag unexpectedly copied up before saving" }
        $expected = $payload
        if ($Phase -eq 'overwrite') {
            Set-SaveTraceMark $app '!'
            $expected += '!'
            $null = Assert-PortableSave $app $backing $expected -Measure
            # Do not attribute work from the untraced setup save to the overwrite.
            Start-Sleep -Milliseconds 50
        }
        Set-SaveTraceMark $app '?'
        $expected += '?'
        $null = $signal.Set()
        if (!$ack.WaitOne(5000)) { throw "Could not start $tag" }
        $elapsed = Assert-PortableSave $app $backing $expected -Measure
        # Capture nearby asynchronous cleanups, but do not count this tail in save latency.
        Start-Sleep -Milliseconds 30
        $null = $signal.Set()
        if (!$ack.WaitOne(5000)) { throw "Could not finish $tag" }

        $profileRows = @(Import-Csv -LiteralPath $capture)
        $buckets = @($profileRows | Where-Object category -like 'Callback.*_inclusive')
        $opens = ($buckets | Where-Object { $_.category -in @('Callback.open_inclusive', 'Callback.create_inclusive') } |
            Measure-Object -Property calls -Sum).Sum
        if (!$opens -or ![long]($buckets | Where-Object category -eq 'Callback.write_inclusive').calls) {
            throw "$tag did not capture the expected open/create and write callbacks"
        }
        if ([IO.File]::ReadAllText((Join-Path $state.Lower $file)) -cne $payload) {
            throw "$tag changed the original image document"
        }
        if ($LazyOnly) {
            $row = [pscustomobject]@{
                arm = $Arm; round = $Round; save_ms = $elapsed
                write_opens = [long]($profileRows | Where-Object category -eq 'Open.document_write').calls
                read_write_opens = [long]($profileRows | Where-Object category -eq 'Open.document_read_write').calls
                lazy_opens = [long]($profileRows | Where-Object category -eq 'Open.document_lazy').calls
                copied_bytes = [long]($profileRows | Where-Object category -eq 'Copy.document_data').bytes
            }
            if ($row.lazy_opens -gt $row.write_opens -or ($mode -eq 'default' -and $row.lazy_opens)) {
                throw "$tag inconsistent document open counters"
            }
            $lazyRows.Add($row)
            Write-Host ('PORTABLE-LAZY-SAVE {0} round={1} save_ms={2:F3} write_opens={3} read_write_opens={4} lazy_opens={5} copied_bytes={6}' -f
                $Arm, $Round, $elapsed, $row.write_opens, $row.read_write_opens, $row.lazy_opens, $row.copied_bytes)
            Close-PortableEditor $app
            $app = $null
            return
        }
        foreach ($row in $buckets) {
            $ms = 1000.0 * [long]$row.ticks / [long]$row.frequency
            $rows.Add([pscustomobject]@{
                arm = $Arm
                phase = $Phase
                round = $Round
                callback = $row.category
                calls = [long]$row.calls
                callback_ms = $ms
                save_ms = $elapsed
            })
        }
        $paths = @(Import-Csv -LiteralPath $nameCapture)
        if (!$paths.Count -or ($paths | Where-Object { [int]$_.overflow -ne 0 })) {
            throw "$tag did not capture a complete named callback trace"
        }
        $sampleNames = @(foreach ($entry in $paths) {
            [pscustomobject]@{
                arm = $Arm
                phase = $Phase
                round = $Round
                path = $entry.path
                role = Get-SavePathRole $entry.path
                callback = $entry.callback
                api = $entry.api
                status = $entry.status
                calls = [long]$entry.calls
                callback_ms = 1000.0 * [long]$entry.ticks / [long]$entry.frequency
            }
        })
        foreach ($callback in $namedCallbacks) {
            $subset = @($sampleNames | Where-Object { $_.callback -eq $callback -and !$_.api })
            if (($subset | Measure-Object -Property calls -Sum).Sum -ne
                [long]($buckets | Where-Object category -eq $callback).calls) {
                throw "$tag $callback path counts differ from the callback total"
            }
            foreach ($role in $roles) {
                $group = @($subset | Where-Object role -eq $role)
                $byRole.Add([pscustomobject]@{
                    arm = $Arm
                    phase = $Phase
                    round = $Round
                    role = $role
                    callback = $callback
                    calls = [long]($group | Measure-Object -Property calls -Sum).Sum
                    callback_ms = [double]($group | Measure-Object -Property callback_ms -Sum).Sum
                })
            }
        }
        if (!($sampleNames | Where-Object api -eq 'open upper')) {
            throw "$tag did not capture backing opens"
        }
        if ($Arm -ne 'ntfs') {
            foreach ($callback in $namedCallbacks) {
                $doc = @($sampleNames | Where-Object { $_.callback -eq $callback -and $_.role -eq 'document' })
                $roots = @($doc | Where-Object api -eq 'open upper chain root')
                $hits = @($doc | Where-Object api -eq 'upper chain hit')
                $fallbacks = @($doc | Where-Object api -eq 'upper chain fallback')
                $walk = @($doc | Where-Object api -eq 'upper ancestor attributes')
                $rootCalls = [long]($roots | Measure-Object -Property calls -Sum).Sum
                $hitCalls = [long]($hits | Measure-Object -Property calls -Sum).Sum
                $fallbackCalls = [long]($fallbacks | Measure-Object -Property calls -Sum).Sum
                if (($mode -eq 'default' -and ($rootCalls + $hitCalls + $fallbackCalls) -gt 0) -or
                    $rootCalls -lt ($hitCalls + $fallbackCalls)) {
                    throw "$tag $callback reported inconsistent upper-chain counters"
                }
                $result = [pscustomobject]@{
                    arm = $Arm
                    phase = $Phase
                    callback = $callback
                    round = $Round
                    root_opens = $rootCalls
                    hits = $hitCalls
                    query_fallbacks = $fallbackCalls
                    ancestor_checks = [long]($walk | Measure-Object -Property calls -Sum).Sum
                    root_ms = [double]($roots | Measure-Object -Property callback_ms -Sum).Sum
                    query_ms = [double](($hits + $fallbacks) | Measure-Object -Property callback_ms -Sum).Sum
                    walk_ms = [double]($walk | Measure-Object -Property callback_ms -Sum).Sum
                }
                $parentRows.Add($result)
                Write-Host ('PORTABLE-UPPER-CHAIN {0} {1} round={2} {3} root={4} hit={5} query_fallback={6} walk={7} root_ms={8:F3} query_ms={9:F3} walk_ms={10:F3}' -f
                    $Arm, $Phase, $Round, $callback, $rootCalls, $hitCalls, $fallbackCalls,
                    $result.ancestor_checks, $result.root_ms, $result.query_ms, $result.walk_ms)
            }
        }
        foreach ($entry in $sampleNames) {
            $named.Add($entry)
            if ($Round -eq 1 -and !$entry.api) {
                Write-Host ('PORTABLE-SAVE-NAME {0} {1} {2} {3} calls={4} ms={5:F3} {6}' -f
                    $Arm, $Phase, $entry.callback, $entry.status, $entry.calls, $entry.callback_ms, $entry.path)
            }
        }
        Write-Host ('PORTABLE-SAVE-TRACE {0} {1} round={2} save_ms={3:F3}' -f $Arm, $Phase, $Round, $elapsed)
        Close-PortableEditor $app
        $app = $null
    } finally {
        try { if ($app) { Stop-Filesystem $app.Process } }
        finally {
            try { Remove-PortableMount $state }
            finally { $signal.Dispose(); $ack.Dispose() }
        }
    }
}

if ($LazyOnly) {
    $arms = @('ntfs-default', 'ntfs-lazy', 'memfs-default', 'memfs-lazy')
    foreach ($round in 1..3) {
        for ($slot = 0; $slot -lt $arms.Count; ++$slot) {
            $arm = $arms[($round - 1 + $slot) % $arms.Count]
            if ($arm -like 'ntfs-*') { Trace-Save $arm 'first' $round }
            else {
                Invoke-Memfs "trace-$arm-$round" -Body {
                    param($Memory)
                    Trace-Save $arm 'first' $round $Memory
                }
            }
        }
    }
    if ($lazyRows.Count -ne 12) { throw 'Incomplete portable lazy Save comparison' }
    $lazyRows | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
    return
}

foreach ($round in 1..3) {
    foreach ($phase in @('first', 'overwrite')) {
        $cases = @('ntfs', 'memfs', 'memfs-batch-upper')
        foreach ($slot in 0..2) {
            $case = $cases[($round - 1 + $slot) % $cases.Count]
            if ($case -eq 'ntfs') { Trace-Save $case $phase $round }
            else {
                Invoke-Memfs "trace-$case-$phase-$round" -Body {
                    param($Memory)
                    Trace-Save $case $phase $round $Memory
                }
            }
        }
    }
}

# Keep zeros for quiet rounds, but omit entire callback groups never observed.
$reported = @(foreach ($bucket in ($rows | Group-Object -Property arm, phase, callback)) {
    if ($bucket.Group | Where-Object { $_.calls -gt 0 }) { $bucket.Group }
})
$reported | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
foreach ($row in $reported) {
    Write-Host ('PORTABLE-SAVE-CALLBACK {0} {1} round={2} {3} calls={4} ms={5:F3}' -f
        $row.arm, $row.phase, $row.round, $row.callback, $row.calls, $row.callback_ms)
}

$exportDir = Split-Path -Parent $ResultPath
$stem = [IO.Path]::GetFileNameWithoutExtension($ResultPath)
if ($parentRows.Count -ne 24) { throw "Expected 24 upper-chain trace rows, got $($parentRows.Count)" }
$parentRows | Export-Csv -LiteralPath (Join-Path $exportDir "$stem-upper-chain.csv") -NoTypeInformation
$named | Export-Csv -LiteralPath (Join-Path $exportDir "$stem-paths.csv") -NoTypeInformation
$roleRows = @(foreach ($roleGroup in ($byRole | Group-Object -Property arm, phase, role, callback)) {
    if ($roleGroup.Group | Where-Object { $_.calls -gt 0 }) { $roleGroup.Group }
})
$roleRows | Export-Csv -LiteralPath (Join-Path $exportDir "$stem-roles.csv") -NoTypeInformation
foreach ($row in $roleRows) {
    Write-Host ('PORTABLE-SAVE-ROLE {0} {1} round={2} {3} calls={4} ms={5:F3} {6}' -f
        $row.arm, $row.phase, $row.round, $row.callback, $row.calls, $row.callback_ms, $row.role)
}

# Show the simpler overwrite case in the summary; both phases and statuses
# remain in the path detail CSV. Include zeroes in quiet rounds.
$apiRows = @(foreach ($apiGroup in ($named | Where-Object { $_.phase -eq 'overwrite' -and $_.api } |
        Group-Object -Property arm, role, callback, api)) {
    $key = $apiGroup.Group[0]
    foreach ($round in 1..3) {
        $group = @($apiGroup.Group | Where-Object round -eq $round)
        [pscustomobject]@{
            arm = $key.arm
            role = $key.role
            callback = $key.callback
            api = $key.api
            round = $round
            calls = [long]($group | Measure-Object -Property calls -Sum).Sum
            api_ms = [double]($group | Measure-Object -Property callback_ms -Sum).Sum
        }
    }
})
$apiRows | Export-Csv -LiteralPath (Join-Path $exportDir "$stem-apis.csv") -NoTypeInformation
foreach ($row in $apiRows) {
    Write-Host ('PORTABLE-SAVE-API {0} round={1} {2} calls={3} ms={4:F3} {5} | {6}' -f
        $row.arm, $row.round, $row.callback, $row.calls, $row.api_ms, $row.role, $row.api)
}
