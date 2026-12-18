function Assert-CopyUpUnsupported([string] $Case, [scriptblock] $Operation) {
    try {
        & $Operation
    } catch {
        $code = $_.Exception.GetBaseException().HResult -band 0xffff
        # Invalid function/name, not supported, or EAs not supported.
        if ($code -notin @(1, 50, 123, 282)) { throw }
        Write-Host "Copy-up refused unsupported metadata / $Case / error=$code"
        return
    }
    throw "Unrepresentable metadata did not block copy-up: $Case"
}

# Stock WinFsp passthrough provides persistent ACLs, but not ADS or EA.
function Assert-RestrictedBackingContent([string] $Path, [string] $Expected) {
    # A mounted writer may still be closing when we open the native backing file.
    $share = [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete
    $reader = [IO.StreamReader]::new([IO.File]::Open($Path, 'Open', 'Read', $share))
    try {
        if ($reader.ReadToEnd() -cne $Expected) { throw "Unexpected restricted upper content: $Path" }
    } finally {
        $reader.Dispose()
    }
}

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
    Get-VerifiedDownload -Uri "https://raw.githubusercontent.com/winfsp/winfsp/$revision/tst/passthrough/passthrough.c" -Path $src `
        -GitBlob '2ffe20026fdffb731d1e4e1361c47e29590c7595'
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
    foreach ($name in @('dir-plain', 'dir-with-stream', 'dir-with-ea')) {
        $dir = Join-Path $lower $name
        $null = [IO.Directory]::CreateDirectory($dir)
        [IO.File]::WriteAllText((Join-Path $dir 'child.txt'), $name)
    }
    Invoke-DirectoryStreamProbe $copyProbe 'set' (Join-Path $lower 'dir-with-stream') 'payload' 'lower directory ADS'
    & $copyProbe '--native-ea' 'set' (Join-Path $lower 'dir-with-ea')
    if ($LASTEXITCODE -ne 0) { throw 'Could not initialize lower directory EA fixture' }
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
                $path = Join-Path $mount $name
                $handle = [IO.FileStream]::new($path, 'Open', 'Write', 'ReadWrite', 1)
                try {
                    if ([IO.File]::Exists((Join-Path $backing $name))) {
                        throw "Write-only Open published an upper file: $name"
                    }
                    Assert-CopyUpUnsupported "$name/first write" { $handle.WriteByte(88) }
                } finally {
                    $handle.Dispose()
                }
                # Read/write requests stay on the eager path and still fail at Open.
                Assert-CopyUpUnsupported "$name/read-write open" {
                    [IO.File]::Open($path, 'Open', 'ReadWrite', 'ReadWrite').Dispose()
                }
                if ([IO.File]::Exists((Join-Path $backing $name))) {
                    throw "Failed copy-up published an upper file: $name"
                }
                Assert-Content $lower $name $name
            }
            if ((Get-Content -LiteralPath (Join-Path $lower 'with-stream') -Stream payload -Raw) -ne 'lower ADS') {
                throw 'Failed copy-up modified the lower ADS'
            }
            & $copyProbe '--native-ea' 'check' (Join-Path $lower 'with-ea')
            if ($LASTEXITCODE -ne 0) { throw 'Failed copy-up modified the lower EA' }
            $markers = Join-Path $backing "$([char]0xF03A)whiteout$([char]0xF02E)"
            foreach ($name in @('dir-with-stream', 'dir-with-ea')) {
                $srcDir = Join-Path $mount $name
                $dstDir = Join-Path $mount "$name-moved"
                Assert-CopyUpUnsupported "$name/new child" {
                    [IO.File]::WriteAllText((Join-Path $srcDir 'new.txt'), 'not published')
                }
                Assert-CopyUpUnsupported "$name/rename" {
                    [IO.Directory]::Move($srcDir, $dstDir)
                }
                if ([IO.Directory]::Exists((Join-Path $backing $name)) -or
                    [IO.Directory]::Exists((Join-Path $backing "$name-moved")) -or
                    [IO.Directory]::Exists($dstDir) -or
                    [IO.File]::Exists((Join-Path $srcDir 'new.txt')) -or
                    [IO.File]::Exists((Join-Path $markers $name))) {
                    throw "Failed directory copy-up published a mutation: $name"
                }
                Assert-Content $srcDir 'child.txt' $name
                Assert-Content (Join-Path $lower $name) 'child.txt' $name
            }
            Invoke-DirectoryStreamProbe $copyProbe 'check' (Join-Path $lower 'dir-with-stream') 'payload' 'lower directory ADS'
            & $copyProbe '--native-ea' 'check' (Join-Path $lower 'dir-with-ea')
            if ($LASTEXITCODE -ne 0) { throw 'Failed copy-up modified the lower directory EA' }

            [IO.File]::WriteAllText((Join-Path $mount 'dir-plain\new.txt'), 'upper child')
            Assert-RestrictedBackingContent (Join-Path $backing 'dir-plain\new.txt') 'upper child'
            Assert-Content $mount 'dir-plain\child.txt' 'dir-plain'
            if ([IO.File]::Exists((Join-Path $lower 'dir-plain\new.txt'))) {
                throw 'Creating a child modified the lower directory'
            }
            Write-Host 'PASS directory ADS/EA rejection, no directory or whiteout publication, and plain child creation'

            $staging = Join-Path $backing (Get-CopyStageName)
            if ([IO.Directory]::Exists($staging) -and @(Get-ChildItem -LiteralPath $staging -Force).Count) {
                throw 'Failed copy-up left a staging entry'
            }

            [IO.File]::AppendAllText((Join-Path $mount 'plain'), ' updated')
            Assert-RestrictedBackingContent (Join-Path $backing 'plain') 'plain updated'
            Assert-Content $lower 'plain' 'plain'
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
