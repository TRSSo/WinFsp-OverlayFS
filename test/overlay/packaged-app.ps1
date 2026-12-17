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
        $nextDll = Join-Path $assets.FullName 'updated-sidecar.dll'
        $nextLib = Join-Path $BuildDir 'updated-sidecar.lib'
        & cl.exe /nologo /O2 /W3 /MT /LD /DFIXTURE_UPDATED_DLL (Join-Path $native 'app-fixture-dll.c') /link "/OUT:$nextDll" "/IMPLIB:$nextLib"
        if ($LASTEXITCODE -ne 0) { throw 'Could not build updated fixture DLL' }
        $sqlite = Join-Path $folder 'ovl-fixture-sqlite.exe'
        & cl.exe /nologo /O2 /W3 /MT (Join-Path $native 'app-fixture-sqlite.c') winsqlite3.lib /link "/OUT:$sqlite"
        if ($LASTEXITCODE -ne 0) { throw 'Could not build SQLite application fixture' }
        & $sqlite 'seed'
        if ($LASTEXITCODE -ne 0) { throw 'Could not initialize SQLite database fixture' }
        & $sqlite 'rollback-seed'
        if ($LASTEXITCODE -ne 0) { throw 'Could not initialize SQLite rollback fixture' }
    } finally {
        Pop-Location
    }
    [IO.File]::WriteAllText((Join-Path $assets.FullName 'message.txt'), 'dwarfs asset')
    [IO.File]::WriteAllText((Join-Path $folder 'settings.ini'), 'factory')
    [IO.File]::WriteAllText((Join-Path $folder 'owner-rename.txt'), 'mapped-owner fixture')
    [IO.File]::WriteAllText((Join-Path $folder 'settings-atomic.ini'), 'factory')
    [IO.File]::WriteAllText((Join-Path $folder 'settings-replaced.ini'), 'factory')
    [IO.File]::WriteAllText((Join-Path $folder 'settings-interrupted.ini'), 'factory')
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

    $appDbUpper = Join-Path $Upper 'packaged-app\saved.sqlite3'
    if ($Phase -eq 'remount') {
        Invoke-PackagedSqlite $Mount @('recover')
        Test-PackagedSqliteRollbackRecovery $Mount $Upper $Label
        Invoke-PackagedSqlite $Lower @('rollback-read')
        Write-Host "PASS packaged SQLite recovers committed WAL but not uncommitted rows after remount / $Label"
    } else {
        Invoke-PackagedSqlite $Mount @('read', 'factory')
        foreach ($related in @($appDbUpper, "$appDbUpper-wal", "$appDbUpper-shm")) {
            if (Test-Path -LiteralPath $related) { throw "Read-only database check copied up $related" }
        }
        Write-Host "PASS packaged SQLite factory read without copy-up / $Label / $Phase"
        if ($Phase -eq 'write') {
            Invoke-PackagedSqlite $Mount @('wal')
            if (![IO.File]::Exists($appDbUpper)) { throw 'SQLite WAL write did not copy up the database' }
            Invoke-PackagedSqlite $Lower @('read', 'factory')
            Write-Host "PASS packaged SQLite WAL, writer contention and checkpoint / $Label"
            Test-PackagedSqliteChild $Mount $Label
            Test-PackagedSqliteChild $Mount $Label -Crash
            $rollbackDigest = (Get-FileHash -LiteralPath (Join-Path $Lower 'packaged-app\rollback.sqlite3')).Hash
            Test-PackagedSqliteRollbackCrash $Mount $Upper $rollbackDigest $Label
            if (!(Test-Path -LiteralPath "$appDbUpper-wal" -PathType Leaf) -or
                (Get-Item -LiteralPath "$appDbUpper-wal").Length -eq 0) {
                throw "SQLite crash fixture did not leave a non-empty WAL / $Label"
            }
        }
    }

    if ($Phase -eq 'write') {
        Test-PackagedConfigInterruption $Mount $Upper $Label
        if (Test-Path -LiteralPath (Join-Path $Upper 'packaged-app\settings-interrupted.ini')) {
            throw "Staging the interrupted save copied up the original configuration / $Label"
        }
    } elseif ($Phase -eq 'remount') {
        Test-PackagedConfigRetry $Mount $Upper $Label
    }
    Assert-Content (Join-Path $Lower 'packaged-app') 'settings-interrupted.ini' 'factory'

    Invoke-PackagedApp $Mount @($expected, $replacement) "$Label / $Phase"

    $upperFolder = Join-Path $Upper 'packaged-app'
    foreach ($leaf in @('ovl-fixture.exe', 'ovl-fixture-sidecar.dll', 'ovl-fixture-sqlite.exe', 'assets\message.txt')) {
        if ([IO.File]::Exists((Join-Path $upperFolder $leaf))) { throw "App launch copied up read-only payload: $leaf" }
    }
    if ($upperValue) {
        Assert-Content $upperFolder 'settings.ini' $upperValue
        Assert-Content $upperFolder 'settings-atomic.ini' $upperValue
        Assert-Content $upperFolder 'settings-replaced.ini' $upperValue
        Assert-Content $upperFolder 'settings-replaced.bak' 'factory'
        foreach ($temp in @('settings-atomic.tmp', 'settings-replaced.tmp')) {
            if ([IO.File]::Exists((Join-Path $upperFolder $temp))) { throw "Save left a temporary file in the upper: $temp" }
        }
    } elseif ([IO.Directory]::Exists($upperFolder)) {
        throw 'Reading the factory app unexpectedly created an upper directory'
    }
    Assert-Content (Join-Path $Lower 'packaged-app') 'settings.ini' 'factory'
    Assert-Content (Join-Path $Lower 'packaged-app') 'settings-atomic.ini' 'factory'
    Assert-Content (Join-Path $Lower 'packaged-app') 'settings-replaced.ini' 'factory'
    if ([IO.File]::Exists((Join-Path $Lower 'packaged-app\settings-replaced.bak'))) {
        throw 'Application save created a backup in the read-only image'
    }
    Write-Host "PASS packaged application DLL, resource and configuration / $Label / $Phase"
}

function Invoke-PackagedSqlite([string] $Mount, [string[]] $DbArguments) {
    $exe = Join-Path $Mount 'packaged-app\ovl-fixture-sqlite.exe'
    & $exe @DbArguments
    if ($LASTEXITCODE -ne 0) { throw "SQLite fixture failed: $Mount $DbArguments ($LASTEXITCODE)" }
}

function Test-PackagedSqliteChild([string] $Mount, [string] $Label, [switch] $Crash,
                                  [Diagnostics.Process] $InterruptOverlay, [switch] $RollbackJournal) {
    $eventKey = 'Local\OverlaySqlite-' + [guid]::NewGuid()
    $readyName = "$eventKey-ready"
    $releaseName = "$eventKey-release"
    $ready = [Threading.EventWaitHandle]::new($false, 'ManualReset', $readyName)
    $release = [Threading.EventWaitHandle]::new($false, 'ManualReset', $releaseName)
    $child = $null
    try {
        $path = Join-Path $Mount 'packaged-app\ovl-fixture-sqlite.exe'
        $info = [Diagnostics.ProcessStartInfo]::new($path)
        $info.UseShellExecute = $false
        $info.WorkingDirectory = $root
        $mode = if ($RollbackJournal) { 'rollback-crash' } elseif ($Crash) { 'crash' } else { 'hold' }
        foreach ($arg in @($mode, $readyName, $releaseName)) { $info.ArgumentList.Add($arg) }
        $child = [Diagnostics.Process]::Start($info)
        if (!$ready.WaitOne(10000)) { throw "SQLite child never reached its lock barrier / $Label" }

        if ($Crash) {
            if ($InterruptOverlay) {
                # Stop only this test mount first, while the application still owns
                # both its committed WAL and its open, uncommitted transaction.
                if ($child.HasExited -or $InterruptOverlay.HasExited) {
                    throw "Crash barrier did not leave both processes running / $Label"
                }
                $InterruptOverlay.Kill()
                if (!$InterruptOverlay.WaitForExit(10000) -or $child.HasExited) {
                    throw "Could not interrupt OverlayFS before the app exited / $Label"
                }
            }
            $child.Kill()
            if (!$child.WaitForExit(10000)) { throw "Could not stop the SQLite crash fixture / $Label" }
            return
        }

        Invoke-PackagedSqlite $Mount @('peer')
        $null = $release.Set()
        if (!$child.WaitForExit(10000) -or $child.ExitCode -ne 0) {
            throw "SQLite child failed to commit after releasing the barrier / $Label"
        }
        Invoke-PackagedSqlite $Mount @('read', 'factory,saved,cross-process')
        Write-Host "PASS second SQLite process sees committed data only and cannot compete for the write lock / $Label"
    } finally {
        if ($child) {
            if (!$child.HasExited) {
                $child.Kill()
                $child.WaitForExit()
            }
            $child.Dispose()
        }
        $release.Dispose()
        $ready.Dispose()
    }
}

function Test-PackagedSqliteRollbackCrash($Mount, $Backing, $OriginalHash, $Label) {
    Test-PackagedSqliteChild $Mount $Label -Crash -RollbackJournal
    $db = Join-Path $Backing 'packaged-app\rollback.sqlite3'
    $journal = "$db-journal"
    # An interrupted transaction with no dirty page written would not test recovery.
    if (!(Test-Path -LiteralPath $journal -PathType Leaf) -or (Get-Item -LiteralPath $journal).Length -le 512 -or
        (Get-FileHash -LiteralPath $db).Hash -eq $OriginalHash) {
        throw "SQLite rollback crash did not leave a changed database and journal / $Label"
    }
}

function Test-PackagedSqliteRollbackRecovery($Mount, $Backing, $Label) {
    Invoke-PackagedSqlite $Mount @('rollback-recover')
    $journal = Join-Path $Backing 'packaged-app\rollback.sqlite3-journal'
    if (Test-Path -LiteralPath $journal) { throw "SQLite did not remove its recovered journal / $Label" }
    Write-Host "PASS SQLite rollback restores all committed rows and deletes its journal / $Label"
}

function Start-PackagedApp([string] $Mount, [string[]] $Arguments, [switch] $CaptureError) {
    $exe = [IO.Path]::Combine($Mount, 'packaged-app\ovl-fixture.exe')
    $info = [Diagnostics.ProcessStartInfo]::new($exe)
    $info.UseShellExecute = $false
    $info.RedirectStandardError = $CaptureError.IsPresent
    $info.WorkingDirectory = $root
    foreach ($arg in $Arguments) { $info.ArgumentList.Add($arg) }
    [Diagnostics.Process]::Start($info)
}

function Test-PackagedConfigInterruption($Mount, $Backing, $Label) {
    $key = 'Local\OverlayConfig-' + [guid]::NewGuid()
    $ready = [Threading.EventWaitHandle]::new($false, 'ManualReset', $key)
    $child = $null
    try {
        $child = Start-PackagedApp $Mount @('factory', 'stage', $key)
        if (!$ready.WaitOne(10000) -or $child.HasExited) {
            throw "Application did not reach the staged config save / $Label"
        }
        $child.Kill()
        if (!$child.WaitForExit(10000)) { throw "Could not interrupt config save / $Label" }
        Assert-Content (Join-Path $Mount 'packaged-app') 'settings-interrupted.ini' 'factory'
        Assert-Content (Join-Path $Backing 'packaged-app') 'settings-interrupted.tmp' 'partial'
    } finally {
        if ($child) {
            if (!$child.HasExited) {
                $child.Kill()
                $child.WaitForExit()
            }
            $child.Dispose()
        }
        $ready.Dispose()
    }
}

function Test-PackagedConfigRetry($Mount, $Backing, $Label) {
    $view = Join-Path $Mount 'packaged-app'
    Assert-Content $view 'settings-interrupted.ini' 'factory'
    Assert-Content $view 'settings-interrupted.tmp' 'partial'
    Invoke-PackagedApp $Mount @('factory', 'retry', '-') $Label
    $upper = Join-Path $Backing 'packaged-app'
    Assert-Content $upper 'settings-interrupted.ini' 'saved-after-restart'
    if (Test-Path -LiteralPath (Join-Path $upper 'settings-interrupted.tmp')) {
        throw "Application retry left a stale config temp file / $Label"
    }
    Write-Host "PASS interrupted config save preserves original and retries successfully / $Label"
}

function Invoke-PackagedApp([string] $Mount, [string[]] $Arguments, [string] $Label, [switch] $CaptureError) {
    # Keep the CWD outside the image. The DLL loader and app must use the EXE path.
    $child = Start-PackagedApp $Mount $Arguments -CaptureError:$CaptureError
    $stderr = if ($CaptureError) { $child.StandardError.ReadToEndAsync() }
    try {
        if (!$child.WaitForExit(10000)) { throw "Packaged app did not exit / $Label" }
        if ($child.ExitCode -ne 0) {
            $detail = if ($stderr -and $stderr.Wait(2000)) { $stderr.GetAwaiter().GetResult().Trim() }
            throw "Packaged app failed / $Label / exit $($child.ExitCode) $detail"
        }
    } finally {
        if (!$child.HasExited) {
            $child.Kill($true)
            $child.WaitForExit()
        }
        $child.Dispose()
    }

}

function Test-PackagedSqliteMountInterruption($Root, $Lower, $Upper, $OverlayExe, $Backend) {
    $label = "dwarfs-$Backend-overlay-crash"
    $mount = Join-Path $Root "$label-view"
    $lowerExe = 'packaged-app\ovl-fixture-sqlite.exe'
    $ready = [IO.Path]::Combine($mount, $lowerExe)
    $wal = Join-Path $Upper 'packaged-app\saved.sqlite3-wal'
    $overlayArgs = @('-l', $Lower, '-u', $Upper, '-m', $mount)
    $overlay = Start-Filesystem $OverlayExe $overlayArgs
    try {
        Wait-Path $ready $overlay
        Invoke-PackagedSqlite $mount @('wal')
        Test-PackagedSqliteChild $mount $label
        Test-PackagedSqliteChild $mount $label -Crash -InterruptOverlay $overlay
    } finally {
        Stop-Filesystem $overlay
    }
    Wait-Path $ready $null -Unmounted
    if (!(Test-Path -LiteralPath $wal -PathType Leaf) -or (Get-Item -LiteralPath $wal).Length -eq 0) {
        throw "Interrupted mount did not retain a nonempty WAL / $label"
    }

    $overlay = Start-Filesystem $OverlayExe $overlayArgs
    try {
        Wait-Path $ready $overlay
        Invoke-PackagedSqlite $mount @('recover')
        Invoke-PackagedSqlite $Lower @('read', 'factory')
        Write-Host "PASS SQLite WAL recovers after OverlayFS is terminated before the application / $Backend"
    } finally {
        Stop-Filesystem $overlay
    }
    Wait-Path $ready $null -Unmounted
}

function Test-PackagedAppProfiles($Root, $Lower, $OverlayExe, $MemfsUpper) {
    # Two distinct roots on the same NTFS volume also catch sharing by volume identity.
    $names = @('ntfs-a', 'ntfs-b', 'memfs')
    $profiles = foreach ($name in $names) {
        $mount = Join-Path $Root "app-profile-$name"
        $upper = if ($name -eq 'memfs') { $MemfsUpper } else {
            [IO.Directory]::CreateDirectory((Join-Path $Root "app-profile-$name-upper")).FullName
        }
        [pscustomobject]@{
            Name = $name
            Mount = $mount
            Upper = $upper
            Ready = Join-Path $mount 'packaged-app\ovl-fixture.exe'
            Process = $null
        }
    }
    try {
        foreach ($profile in $profiles) {
            $profile.Process = Start-Filesystem $OverlayExe @('-l', $Lower, '-u', $profile.Upper, '-m', $profile.Mount)
            Wait-Path $profile.Ready $profile.Process
        }

        foreach ($profile in $profiles) {
            # All three views remain mounted. Each next profile must still see factory data.
            Invoke-PackagedApp $profile.Mount @('factory', $profile.Name) $profile.Name
        }
        foreach ($profile in $profiles) {
            Invoke-PackagedApp $profile.Mount @($profile.Name, '-') $profile.Name
            Assert-Content (Join-Path $profile.Upper 'packaged-app') 'settings.ini' $profile.Name
        }

        $asset = 'packaged-app\assets\message.txt'
        $deleted = Join-Path $profiles[0].Mount $asset
        [IO.File]::Delete($deleted)
        if (Test-Path -LiteralPath $deleted) { throw 'Profile did not mask its deleted lower asset' }
        foreach ($profile in $profiles[1..2]) {
            # Loads the same asset and DLL through each unaffected mounted view.
            Invoke-PackagedApp $profile.Mount @($profile.Name, '-') $profile.Name
        }
        Assert-Content $Lower $asset 'dwarfs asset'
        Invoke-PackagedApp $Lower @('factory', '-') 'direct DwarFS after profile writes'
        Write-Host 'PASS shared DwarFS application isolates configuration and deletions across two NTFS profiles and live MemFS'
    } finally {
        foreach ($profile in $profiles) {
            if ($profile.Process) { Stop-Filesystem $profile.Process }
        }
    }
    foreach ($profile in $profiles) { Wait-Path $profile.Ready $null -Unmounted }
}

function New-PackagedAppImage($Seed, $Image, $MkDwarfs, $Owner, $Group) {
    # Grant execute only in the application images, not in the general fixture.
    & $MkDwarfs -i $Seed -o $Image "--set-owner=$Owner" "--set-group=$Group" '--chmod=u+w,a+x'
    if ($LASTEXITCODE -ne 0) { throw "Could not create application image: $Image" }
}

function Test-PackagedAppUpgrade($Mount, $NewLower, $Backend) {
    $saved = if ($Backend -eq 'ntfs') { 'ntfs-user' } else { 'memfs-user' }
    $visible = Join-Path $Mount 'packaged-app'
    $factory = Join-Path $NewLower 'packaged-app'
    Invoke-PackagedApp $Mount @($saved, '-') "$Backend / upgraded image"
    Invoke-PackagedSqlite $Mount @('read', 'factory,saved,cross-process,crash-committed')
    Assert-Content $visible 'settings-interrupted.ini' 'saved-after-restart'
    Assert-Content $factory 'settings.ini' 'factory-v2'
    Invoke-PackagedSqlite $NewLower @('read', 'factory')
    Assert-Content $visible 'assets\release.txt' 'version-2'
    Assert-Content $visible 'assets\new.txt' 'new-in-v2'
    Assert-Content $factory 'assets\optional.txt' 'optional-v2'
    foreach ($leaf in @('assets\legacy.txt', 'assets\optional.txt')) {
        if (Test-Path -LiteralPath (Join-Path $visible $leaf)) {
            throw "Image update unexpectedly revealed $leaf / $Backend"
        }
    }
    Write-Host "PASS image upgrade keeps user config, SQLite and deletions; picks up new assets / $Backend"
}

function Test-PackagedDwarfsApp($Root, $OverlayExe, $Dwarfs, $MkDwarfs, $Owner, $Group, $Probe) {
    $appSeed = [IO.Directory]::CreateDirectory((Join-Path $Root 'application-seed')).FullName
    New-PackagedAppFixture $appSeed (Join-Path $Root 'app-fixture-build')
    [IO.File]::WriteAllText((Join-Path $appSeed 'packaged-app\capacity.ini'), 'factory')
    [IO.File]::WriteAllBytes((Join-Path $appSeed 'packaged-app\capacity-source.bin'), [byte[]]::new(131072))
    [IO.File]::WriteAllBytes((Join-Path $appSeed 'packaged-app\first-writers.bin'), [byte[]]::new(1048576))
    $image = Join-Path $Root 'application.dwarfs'
    $assets = Join-Path $appSeed 'packaged-app\assets'
    [IO.File]::WriteAllText((Join-Path $assets 'release.txt'), 'version-1')
    [IO.File]::WriteAllText((Join-Path $assets 'legacy.txt'), 'only-in-v1')
    [IO.File]::WriteAllText((Join-Path $assets 'optional.txt'), 'optional-v1')
    New-PackagedAppImage $appSeed $image $MkDwarfs $Owner $Group
    $hash = (Get-FileHash -LiteralPath $image).Hash
    if ($StandardUser) {
        Test-PackagedAppAsStandardUser $Root $appSeed $image $OverlayExe $Dwarfs $bin $winfspSuite $CiSummary
    }

    $upgradeSeed = Join-Path $Root 'application-upgrade-seed'
    Copy-Item -LiteralPath $appSeed -Destination $upgradeSeed -Recurse
    $upgradeAssets = Join-Path $upgradeSeed 'packaged-app\assets'
    [IO.File]::WriteAllText((Join-Path $upgradeSeed 'packaged-app\settings.ini'), 'factory-v2')
    [IO.File]::WriteAllText((Join-Path $upgradeAssets 'release.txt'), 'version-2')
    [IO.File]::WriteAllText((Join-Path $upgradeAssets 'optional.txt'), 'optional-v2')
    [IO.File]::WriteAllText((Join-Path $upgradeAssets 'new.txt'), 'new-in-v2')
    [IO.File]::Delete((Join-Path $upgradeAssets 'legacy.txt'))
    $upgradeImage = Join-Path $Root 'application-upgrade.dwarfs'
    New-PackagedAppImage $upgradeSeed $upgradeImage $MkDwarfs $Owner $Group
    $upgradeHash = (Get-FileHash -LiteralPath $upgradeImage).Hash
    $rollbackDigest = (Get-FileHash -LiteralPath (Join-Path $appSeed 'packaged-app\rollback.sqlite3')).Hash
    Test-PackagedSqliteRollbackCrash $appSeed $appSeed $rollbackDigest 'direct NTFS'
    Test-PackagedSqliteRollbackRecovery $appSeed $appSeed 'direct NTFS'
    Test-PackagedConfigInterruption $appSeed $appSeed 'direct NTFS'
    Test-PackagedConfigRetry $appSeed $appSeed 'direct NTFS'
    Test-PackagedSidecarUpdate $appSeed '' $appSeed 'direct NTFS'
    $lower = Join-Path $Root 'application-lower'
    $leaf = 'packaged-app\ovl-fixture.exe'
    $lowerReady = Join-Path $lower $leaf
    $dwarfsChild = Start-Filesystem $Dwarfs @($image, 'application-lower', '-o', 'case_insensitive')
    $upgradeLower = Join-Path $Root 'application-upgrade-lower'
    $upgradeReady = Join-Path $upgradeLower $leaf
    $upgradeChild = $null
    $oneCase = {
        param($Backing, $Backend, $Phase)
        $mount = if ($Phase -eq 'remount') { 'O:' } else { Join-Path $Root "application-$Backend-view" }
        $mountRoot = if ($mount -eq 'O:') { 'O:\' } else { $mount }
        $ready = [IO.Path]::Combine($mountRoot, $leaf)
        $backingLower = if ($Phase -eq 'upgrade') { $upgradeLower } else { $lower }
        $overlay = Start-Filesystem $OverlayExe @('-l', $backingLower, '-u', $Backing, '-m', $mount)
        try {
            Wait-Path $ready $overlay
            if ($Phase -eq 'upgrade') {
                Test-PackagedAppUpgrade $mountRoot $backingLower $Backend
                Test-PackagedSidecarUpdate $mountRoot $backingLower $Backing $Backend
            } else {
                Test-PackagedAppFixture $mountRoot $lower $Backing "dwarfs-$Backend" $Phase
                if ($Phase -eq 'remount') {
                    Assert-PackagedFirstWriters $mountRoot $Backing $lower $Backend
                    Write-Host "PASS concurrent first writes survive remount / $Backend"
                }
                if ($Phase -eq 'write') {
                    Test-PackagedFirstWriters $mountRoot $Backing $lower $Probe $Backend
                    $optional = 'packaged-app\assets\optional.txt'
                    Assert-Content $mountRoot $optional 'optional-v1'
                    [IO.File]::Delete((Join-Path $mountRoot $optional))
                    if (Test-Path -LiteralPath (Join-Path $mountRoot $optional)) {
                        throw "Optional lower asset was not hidden / $Backend"
                    }
                }
            }
        } finally {
            Stop-Filesystem $overlay
        }
        Wait-Path $ready $null -Unmounted
    }
    try {
        Wait-Path $lowerReady $dwarfsChild
        $upgradeChild = Start-Filesystem $Dwarfs @($upgradeImage, 'application-upgrade-lower', '-o', 'case_insensitive')
        Wait-Path $upgradeReady $upgradeChild
        Invoke-PackagedApp $lower @('factory', '-') 'direct DwarFS'
        Invoke-PackagedSqlite $lower @('read', 'factory')
        Write-Host 'PASS direct DwarFS launches executable and adjacent DLL'
        Test-PackagedAppWriteLimit $Root $lower $OverlayExe $Probe
        $upper = [IO.Directory]::CreateDirectory((Join-Path $Root 'application-ntfs-upper')).FullName
        & $oneCase $upper 'ntfs' 'write'
        & $oneCase $upper 'ntfs' 'remount'
        & $oneCase $upper 'ntfs' 'upgrade'
        Invoke-Memfs 'application-memfs-upper' -Body {
            param($Upper)
            & $oneCase $Upper 'memfs-live' 'write'
            & $oneCase $Upper 'memfs-live' 'remount'
            & $oneCase $Upper 'memfs-live' 'upgrade'
        }
        Invoke-Memfs 'application-memfs-upper' -Body {
            param($Upper)
            & $oneCase $Upper 'memfs-restarted' 'fresh'
        }
        Invoke-Memfs 'application-profile-memfs' -Body {
            param($Upper)
            Test-PackagedAppProfiles $Root $lower $OverlayExe $Upper
        }
        $interruptedNtfs = [IO.Directory]::CreateDirectory((Join-Path $Root 'application-interruption-ntfs')).FullName
        Test-PackagedSqliteMountInterruption $Root $lower $interruptedNtfs $OverlayExe 'ntfs'
        # Kill only OverlayFS. Keep the same MemFS process and its upper across remount.
        Invoke-Memfs 'application-interruption-memfs' -Body {
            param($Upper)
            Test-PackagedSqliteMountInterruption $Root $lower $Upper $OverlayExe 'memfs-live'
        }
        Assert-Content (Join-Path $lower 'packaged-app') 'settings.ini' 'factory'
    } finally {
        if ($upgradeChild) { Stop-Filesystem $upgradeChild }
        Stop-Filesystem $dwarfsChild
    }
    Wait-Path $upgradeReady $null -Unmounted
    Wait-Path $lowerReady $null -Unmounted
    if ((Get-FileHash -LiteralPath $image).Hash -ne $hash -or
        (Get-FileHash -LiteralPath $upgradeImage).Hash -ne $upgradeHash) {
        throw 'Packaged application source image changed'
    }
}
