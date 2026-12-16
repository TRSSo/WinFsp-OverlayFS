# Stock WinFsp passthrough provides persistent ACLs, but not ADS or EA.
function Test-RestrictedUpper {
    if ([IO.DriveInfo]::GetDrives().Name -contains 'P:\') { throw 'Test drive P: is already occupied' }
    $fixture = Join-Path $root 'restricted-upper'
    $backing = Join-Path $fixture 'backing'
    $lower = Join-Path $fixture 'lower'
    $mount = Join-Path $root 'restricted-overlay'
    $null = [IO.Directory]::CreateDirectory($backing)
    $null = [IO.Directory]::CreateDirectory($lower)
    $src = Join-Path $fixture 'passthrough.c'
    $exe = Join-Path $fixture 'passthrough.exe'
    $revision = 'fde790d8ea41283606d1c56b557608a17e455f59'
    Invoke-WebRequest -Uri "https://raw.githubusercontent.com/winfsp/winfsp/$revision/tst/passthrough/passthrough.c" -OutFile $src
    $blob = & git hash-object --no-filters $src
    if ($LASTEXITCODE -ne 0 -or $blob -ne '2ffe20026fdffb731d1e4e1361c47e29590c7595') {
        throw 'Unexpected pinned WinFsp passthrough source'
    }
    Push-Location -LiteralPath $fixture
    try {
        & cl /utf-8 /O2 /W3 /DUNICODE /D_UNICODE /I (Join-Path $sdk 'inc') $src /link "/LIBPATH:$(Join-Path $sdk 'lib')" winfsp-x64.lib advapi32.lib delayimp.lib /DELAYLOAD:winfsp-x64.dll "/OUT:$exe"
        if ($LASTEXITCODE -ne 0) { throw 'Restricted upper passthrough build failed' }
    } finally {
        Pop-Location
    }

    foreach ($name in @('plain', 'with-stream', 'with-ea', 'hide-a', 'hide-b')) {
        [IO.File]::WriteAllText((Join-Path $lower $name), $name)
    }
    Set-Content -LiteralPath (Join-Path $lower 'with-stream') -Stream payload -Value 'lower ADS' -NoNewline
    & $copyProbe '--native-ea' 'set' (Join-Path $lower 'with-ea')
    if ($LASTEXITCODE -ne 0) { throw 'Could not initialize lower EA fixture' }
    [IO.File]::WriteAllText((Join-Path $backing '.ready'), 'ready')
    [IO.File]::WriteAllText((Join-Path $backing 'plain-upper'), 'upper')
    $pass = Start-Filesystem $exe @('-p', $backing, '-m', 'P:')
    try {
        Wait-Path 'P:\.ready' $pass
        $overlay = Start-Filesystem $overlayExe @('-u', 'P:\', '-l', $lower, '-m', 'restricted-overlay')
        try {
            Wait-Path (Join-Path $mount 'plain') $overlay
            & $copyProbe '--restricted-upper' $mount 'P:\'
            if ($LASTEXITCODE -ne 0) { throw "Restricted upper capability check failed: $LASTEXITCODE" }
            foreach ($name in @('with-stream', 'with-ea')) {
                Assert-Content $mount $name $name
                $opened = $false
                try {
                    $handle = [IO.File]::Open((Join-Path $mount $name), [IO.FileMode]::Open, [IO.FileAccess]::Write)
                    $handle.Dispose()
                    $opened = $true
                } catch {
                    $errorCode = $_.Exception.GetBaseException().HResult -band 0xffff
                    # Not supported, invalid function/name, or EAs not supported.
                    if ($errorCode -notin @(1, 50, 123, 282)) { throw }
                    Write-Host "Copy-up refused unsupported metadata / $name / error=$errorCode"
                }
                if ($opened -or [IO.File]::Exists((Join-Path $backing $name))) {
                    throw "Unrepresentable metadata did not block copy-up: $name"
                }
                Assert-Content $lower $name $name
            }
            if ((Get-Content -LiteralPath (Join-Path $lower 'with-stream') -Stream payload -Raw) -ne 'lower ADS') {
                throw 'Failed copy-up modified the lower ADS'
            }
            & $copyProbe '--native-ea' 'check' (Join-Path $lower 'with-ea')
            if ($LASTEXITCODE -ne 0) { throw 'Failed copy-up modified the lower EA' }
            $staging = Join-Path $backing "$([char]0xF03A)copy-up$([char]0xF02E)"
            if ([IO.Directory]::Exists($staging) -and @(Get-ChildItem -LiteralPath $staging -Force).Count) {
                throw 'Failed copy-up left a staging entry'
            }

            [IO.File]::AppendAllText((Join-Path $mount 'plain'), ' updated')
            Assert-Content $backing 'plain' 'plain updated'
            Assert-Content $lower 'plain' 'plain'
            $markers = Join-Path $backing "$([char]0xF03A)whiteout$([char]0xF02E)"
            foreach ($name in @('hide-a', 'hide-b')) {
                [IO.File]::Delete((Join-Path $mount $name))
                if ([IO.File]::Exists((Join-Path $mount $name)) -or
                    ![IO.File]::Exists((Join-Path $markers $name))) {
                    throw "Could not publish lower-file whiteout: $name"
                }
                Assert-Content $lower $name $name
            }
            Write-Host 'PASS upper without ADS/EA: flags, requests, plain writes, staging/whiteout reuse and lossless copy-up rejection'
        } finally {
            Stop-Filesystem $overlay
        }
        Wait-Path (Join-Path $mount 'plain') $null -Unmounted
    } finally {
        Stop-Filesystem $pass
    }
    Wait-Path 'P:\.ready' $null -Unmounted
}
