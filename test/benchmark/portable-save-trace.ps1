# Optional diagnostic runs, separate from the uninstrumented save benchmark.
param([Parameter(Mandatory)] [string] $Sdk, [Parameter(Mandatory)] [string] $ResultPath)

$traceRoot = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'save-trace')).FullName
$source = Join-Path $PSScriptRoot 'native/profile-open.c'
$srcDir = (Resolve-Path -LiteralPath (Join-Path $PSScriptRoot '../../src')).Path
$profile = Join-Path $traceRoot 'profile.exe'
& cl.exe /nologo /utf-8 /O2 /W3 /I (Join-Path $Sdk 'inc') /I $srcDir $source "/Fo:$(Join-Path $traceRoot 'profile.obj')" /link "/LIBPATH:$(Join-Path $Sdk 'lib')" winfsp-x64.lib advapi32.lib "/OUT:$profile"
if ($LASTEXITCODE -ne 0) { throw 'Could not build the Notepad++ save callback profiler' }

$settings = [IO.Directory]::CreateDirectory((Join-Path $traceRoot 'settings')).FullName
Copy-Item -LiteralPath (Join-Path $fixture "$relative\config.xml") -Destination $settings
$payload = $saveBenchPayloads['1 MiB']
$traceDocument = Get-SaveBenchDocument $payload.Length 1
$rows = [Collections.Generic.List[object]]::new()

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
    $signal = [Threading.EventWaitHandle]::new($false, 'AutoReset', $cmd)
    $ack = [Threading.EventWaitHandle]::new($false, 'AutoReset', $ackName)
    $state = $app = $null
    try {
        $state = New-PortableMount 'default' $tag -UpperPath $Upper -ProfileExe $profile -ProfileArgs @($cmd, $ackName, $capture)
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

        $buckets = @(Import-Csv -LiteralPath $capture | Where-Object category -like 'Callback.*_inclusive')
        $opens = ($buckets | Where-Object { $_.category -in @('Callback.open_inclusive', 'Callback.create_inclusive') } |
            Measure-Object -Property calls -Sum).Sum
        if (!$opens -or ![long]($buckets | Where-Object category -eq 'Callback.write_inclusive').calls) {
            throw "$tag did not capture the expected open/create and write callbacks"
        }
        if ([IO.File]::ReadAllText((Join-Path $state.Lower $file)) -cne $payload) {
            throw "$tag changed the original image document"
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

foreach ($round in 1..3) {
    foreach ($phase in @('first', 'overwrite')) {
        $cases = if ($round % 2) { @('ntfs', 'memfs') } else { @('memfs', 'ntfs') }
        foreach ($case in $cases) {
            if ($case -eq 'ntfs') { Trace-Save $case $phase $round }
            else {
                Invoke-Memfs "trace-memory-$phase-$round" -Body {
                    param($Memory)
                    Trace-Save 'memfs' $phase $round $Memory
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
