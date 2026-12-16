function New-PackagedAppFixture([string] $Seed, [string] $BuildDir) {
    $folder = Join-Path $Seed 'packaged-app'
    $assets = [IO.Directory]::CreateDirectory((Join-Path $folder 'assets'))
    $null = [IO.Directory]::CreateDirectory($BuildDir)
    $native = Join-Path (Split-Path -Parent $PSScriptRoot) 'native'
    $dll = Join-Path $folder 'ovl-fixture-sidecar.dll'
    $exe = Join-Path $folder 'ovl-fixture.exe'
    $lib = Join-Path $BuildDir 'sidecar.lib'
    Push-Location $BuildDir
    try {
        & cl.exe /nologo /O2 /W3 /MT /LD (Join-Path $native 'app-fixture-dll.c') /link "/OUT:$dll" "/IMPLIB:$lib"
        if ($LASTEXITCODE -ne 0) { throw 'Could not build application fixture DLL' }
        & cl.exe /nologo /O2 /W3 /MT (Join-Path $native 'app-fixture.c') $lib /link "/OUT:$exe"
        if ($LASTEXITCODE -ne 0) { throw 'Could not build application fixture EXE' }
    } finally {
        Pop-Location
    }
    [IO.File]::WriteAllText((Join-Path $assets.FullName 'message.txt'), 'dwarfs asset')
    [IO.File]::WriteAllText((Join-Path $folder 'settings.ini'), 'factory')
}

function Test-PackagedAppFixture([string] $Mount, [string] $Lower, [string] $Upper,
                                 [string] $Label, [string] $Phase) {
    $expected = 'factory'
    $replacement = '-'
    $upperValue = $null
    if ($Phase -eq 'write') {
        $replacement = if ($Label -eq 'dwarfs-ntfs') { 'ntfs-user' } else { 'memfs-user' }
        $upperValue = $replacement
    } elseif ($Phase -eq 'remount') {
        $expected = if ($Label -eq 'dwarfs-ntfs') { 'ntfs-user' } else { 'memfs-user' }
        $upperValue = $expected
    }

    $folder = Join-Path $Mount 'packaged-app'
    $exe = Join-Path $folder 'ovl-fixture.exe'
    # Keep the CWD outside the image. The DLL loader and app must use the EXE path.
    $info = [Diagnostics.ProcessStartInfo]::new($exe)
    $info.UseShellExecute = $false
    $info.WorkingDirectory = $root
    $info.ArgumentList.Add($expected)
    $info.ArgumentList.Add($replacement)
    $child = [Diagnostics.Process]::Start($info)
    try {
        if (!$child.WaitForExit(10000)) { throw "Packaged app did not exit / $Label / $Phase" }
        if ($child.ExitCode -ne 0) { throw "Packaged app failed / $Label / $Phase / exit $($child.ExitCode)" }
    } finally {
        if (!$child.HasExited) {
            $child.Kill($true)
            $child.WaitForExit()
        }
        $child.Dispose()
    }

    $upperFolder = Join-Path $Upper 'packaged-app'
    foreach ($leaf in @('ovl-fixture.exe', 'ovl-fixture-sidecar.dll', 'assets\message.txt')) {
        if ([IO.File]::Exists((Join-Path $upperFolder $leaf))) { throw "App launch copied up read-only payload: $leaf" }
    }
    if ($upperValue) {
        Assert-Content $upperFolder 'settings.ini' $upperValue
    } elseif ([IO.Directory]::Exists($upperFolder)) {
        throw 'Reading the factory app unexpectedly created an upper directory'
    }
    Assert-Content (Join-Path $Lower 'packaged-app') 'settings.ini' 'factory'
    Write-Host "PASS packaged application DLL, resource and configuration / $Label / $Phase"
}
