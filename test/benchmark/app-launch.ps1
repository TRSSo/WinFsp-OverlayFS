[CmdletBinding(DefaultParameterSetName = 'Measure')]
param(
    [Parameter(Mandatory)] [string] $WorkDir,
    [Parameter(Mandatory, ParameterSetName = 'Seed')] [string] $Fixture,
    [Parameter(Mandatory, ParameterSetName = 'Measure')] [System.Collections.IDictionary] $Mounts,
    [Parameter(Mandatory, ParameterSetName = 'Measure')] [string] $ResultPath
)
$ErrorActionPreference = 'Stop'
$relative = 'packaged\bin\x64'
if ($PSCmdlet.ParameterSetName -eq 'Seed') {
    $appDir = [IO.Directory]::CreateDirectory((Join-Path $Fixture $relative)).FullName
    $source = Join-Path $PSScriptRoot 'native/app-launch.c'
    $dll = Join-Path $appDir 'fixture-plugin.dll'
    $exe = Join-Path $appDir 'fixture-app.exe'
    & cl.exe /nologo /utf-8 /O2 /W3 /LD /DAPP_LAUNCH_DLL $source "/Fo:$(Join-Path $WorkDir 'launch-dll.obj')" /link "/OUT:$dll" "/IMPLIB:$(Join-Path $WorkDir 'launch-dll.lib')"
    if ($LASTEXITCODE -ne 0) { throw 'Packaged-launch fixture DLL build failed' }
    & cl.exe /nologo /utf-8 /O2 /W3 $source "/Fo:$(Join-Path $WorkDir 'launch-app.obj')" "/Fe:$exe"
    if ($LASTEXITCODE -ne 0) { throw 'Packaged-launch fixture EXE build failed' }
    $data = [byte[]]::new(4096)
    $random = [Random]::new(175)
    $firstTheme = [IO.Directory]::CreateDirectory((Join-Path $appDir 'assets\themes\t00\locale-en')).FullName
    $whole = [IO.File]::Create((Join-Path $firstTheme 'all.pack'))
    try {
        for ($theme = 0; $theme -lt 8; $theme++) {
            $folder = [IO.Directory]::CreateDirectory((Join-Path $appDir ('assets\themes\t{0:D2}\locale-en' -f $theme))).FullName
            $shard = [IO.File]::Create((Join-Path $folder 'theme.pack'))
            try {
                for ($slot = 0; $slot -lt 16; $slot++) {
                    $index = 16 * $theme + $slot
                    $random.NextBytes($data)
                    $data[0] = [byte]$index
                    $data[-1] = [byte](255 - $index)
                    [IO.File]::WriteAllBytes((Join-Path $folder ('data{0:D3}.bin' -f $index)), $data)
                    $shard.Write($data, 0, $data.Length)
                    $whole.Write($data, 0, $data.Length)
                }
            } finally { $shard.Dispose() }
        }
    } finally { $whole.Dispose() }
    return
}

function Get-AppLaunchSample([string] $Arm, [string] $Mode, [int] $Round) {
    $exe = Join-Path $Mounts[$Arm] "$relative\fixture-app.exe"
    # Deliberately not the executable's folder: the fixture must find its
    # side-by-side DLL and resources using the actual module path.
    $watch = [Diagnostics.Stopwatch]::StartNew()
    $child = Start-BenchProcess $exe @($Mode) $WorkDir -Capture
    try {
        if (!$child.WaitForExit(20000)) { throw "Packaged startup timed out: $Arm $Mode" }
        $watch.Stop()
        if ($child.ExitCode -ne 0) { throw "Packaged startup failed: $Arm $Mode ($($child.ExitCode))" }
        $output = $child.StandardOutput.ReadToEnd().Trim()
        if ($output -notmatch '^\d+(,\d+){4}$') { throw "Unexpected packaged-startup measurements: $output" }
        $dll, $resources, $open, $read, $close = $output.Split(',')
        [pscustomobject]@{ arm = $Arm; mode = $Mode; round = $Round; wall_ms = $watch.Elapsed.TotalMilliseconds
            dll_ms = [double]$dll / 1000; resources_ms = [double]$resources / 1000
            open_sum_ms = [double]$open / 1000; read_sum_ms = [double]$read / 1000; close_sum_ms = [double]$close / 1000 }
    } finally {
        if (!$child.HasExited) { $child.Kill($true) }
        $child.Dispose()
    }
}

$arms = @($Mounts.Keys)
$samples = [Collections.Generic.List[object]]::new()
$modes = @('dll-only', 'full', 'parallel', 'shards', 'packed')
foreach ($mode in $modes) {
    foreach ($arm in $arms) { $null = Get-AppLaunchSample $arm $mode 0 }
}
foreach ($round in 0..8) {
    for ($slot = 0; $slot -lt $modes.Count; $slot++) {
        $mode = $modes[($round + $slot) % $modes.Count]
        for ($i = 0; $i -lt $arms.Count; $i++) {
            $arm = $arms[($round + $i) % $arms.Count]
            $samples.Add((Get-AppLaunchSample $arm $mode ($round + 1)))
        }
    }
}
foreach ($mode in $modes) {
    foreach ($arm in $arms) {
        $set = @($samples | Where-Object { $_.arm -eq $arm -and $_.mode -eq $mode })
        $wall = @($set | ForEach-Object wall_ms)
        Write-Host ('APP-LAUNCH {0} {1} n={2} wall_ms={3:F3} min_ms={4:F3} max_ms={5:F3} dll_ms={6:F3} resources_ms={7:F3} open_sum_ms={8:F3} read_sum_ms={9:F3} close_sum_ms={10:F3}' -f
            $mode, $arm, $set.Count, (Get-Median $wall), ($wall | Measure-Object -Minimum).Minimum,
            ($wall | Measure-Object -Maximum).Maximum, (Get-Median @($set | ForEach-Object dll_ms)),
            (Get-Median @($set | ForEach-Object resources_ms)), (Get-Median @($set | ForEach-Object open_sum_ms)),
            (Get-Median @($set | ForEach-Object read_sum_ms)), (Get-Median @($set | ForEach-Object close_sum_ms)))
    }
}
$samples | Export-Csv -LiteralPath $ResultPath -NoTypeInformation
