function Test-PackagedAppAsStandardUser($Root, $Seed, $Image, $OverlayExe, $Dwarfs, $DriverBin, $WinFspSuite, $CiSummary) {
    # Never create an account during normal local runs or on a self-hosted runner.
    if ($env:RUNNER_ENVIRONMENT -ne 'github-hosted') {
        throw 'The temporary standard-user fixture requires a GitHub-hosted runner'
    }
    $work = [IO.Directory]::CreateDirectory((Join-Path $Root 'standard-user')).FullName
    $name = 'ovl-' + [guid]::NewGuid().ToString('N').Substring(0, 12)
    $password = ConvertTo-SecureString ("Aa9!" + [guid]::NewGuid().ToString('N')) -AsPlainText -Force
    $account = $null
    $worker = $null
    try {
        $account = New-LocalUser -Name $name -Password $password -Description 'Ephemeral OverlayFS CI fixture'
        $users = [Security.Principal.SecurityIdentifier]::new('S-1-5-32-545')
        if ($account.SID.Value -notin (Get-LocalGroupMember -SID $users).SID.Value) {
            Add-LocalGroupMember -SID $users -Member $account
        }
        # Grant the account access only to this test workspace, with no global ACL changes.
        & icacls.exe $work /grant "*$($account.SID.Value):(OI)(CI)M" | Out-Null
        if ($LASTEXITCODE -ne 0) { throw 'Could not grant access to the temporary standard-user workspace' }

        # Create this file as the runner, not as the standard-user worker.
        $foreign = [IO.Directory]::CreateDirectory((Join-Path $work 'foreign-owner-lower')).FullName
        [IO.File]::WriteAllText((Join-Path $foreign 'foreign-owner.txt'), 'foreign owner')
        Copy-Item -LiteralPath $Seed -Destination (Join-Path $work 'factory-seed') -Recurse
        Copy-Item -LiteralPath $Image -Destination (Join-Path $work 'application.dwarfs')
        Copy-Item -LiteralPath $OverlayExe -Destination (Join-Path $work 'ovlfs.exe')
        Copy-Item -LiteralPath (Split-Path -Parent $Dwarfs) -Destination (Join-Path $work 'dwarfs-bin') -Recurse
        Copy-Item -LiteralPath (Join-Path $PSScriptRoot 'standard-user-worker.ps1'), (Join-Path $PSScriptRoot 'mount-process.ps1'),
            (Join-Path $PSScriptRoot 'overlay/packaged-app.ps1') -Destination $work
        $control = Get-ChildItem -LiteralPath $DriverBin, $WinFspSuite -Filter 'passthrough-x64.exe' -File -Recurse |
                   Select-Object -First 1
        if ($control) {
            Copy-Item -LiteralPath $control.FullName -Destination $work
        } else {
            $sdk = Split-Path -Parent $DriverBin
            $sample = Get-ChildItem -LiteralPath $sdk -Filter 'passthrough.c' -File -Recurse |
                      Select-Object -First 1
            if ($sample) {
                $sampleExe = Join-Path $work 'passthrough-x64.exe'
                $controlLib = Join-Path $sdk 'lib/winfsp-x64.lib'
                & cl.exe /nologo /O2 /MT /DUNICODE /D_UNICODE "/I$(Join-Path $sdk 'inc')" "/Fo$(Join-Path $work 'passthrough.obj')" $sample.FullName $controlLib advapi32.lib /link "/OUT:$sampleExe"
                if ($LASTEXITCODE -ne 0) {
                    Remove-Item -LiteralPath $sampleExe -ErrorAction SilentlyContinue
                    Write-Host 'Could not compile the pinned WinFsp passthrough sample; using the WinFsp MemFS control'
                }
            }
        }

        $info = [Diagnostics.ProcessStartInfo]::new((Get-Process -Id $PID).Path)
        $info.UserName = $name
        $info.Domain = $env:COMPUTERNAME
        $info.Password = $password
        $info.WorkingDirectory = $work
        $info.UseShellExecute = $false
        $info.RedirectStandardOutput = $true
        $info.RedirectStandardError = $true
        # Do not pass GitHub credentials or admin profile variables to the worker.
        $info.Environment.Clear()
        foreach ($key in @('SystemRoot', 'SystemDrive', 'windir', 'ProgramFiles', 'ProgramFiles(x86)', 'COMPUTERNAME', 'OS')) {
            $info.Environment[$key] = [Environment]::GetEnvironmentVariable($key)
        }
        $info.Environment['PATH'] = "$DriverBin;$env:SystemRoot\System32;$env:SystemRoot"
        foreach ($key in @('TEMP', 'TMP', 'USERPROFILE', 'HOME')) { $info.Environment[$key] = $work }
        foreach ($arg in @('-NoProfile', '-NonInteractive', '-File', (Join-Path $work 'standard-user-worker.ps1'),
                           '-ExpectedSid', $account.SID.Value)) {
            $info.ArgumentList.Add($arg)
        }

        $worker = [Diagnostics.Process]::Start($info)
        $stdout = $worker.StandardOutput.ReadToEndAsync()
        $stderr = $worker.StandardError.ReadToEndAsync()
        if (!$worker.WaitForExit(180000)) { throw 'Timed out waiting for the standard-user filesystem smoke test' }
        # A child launched by a filesystem can inherit a standard-stream pipe.
        # Do not wait indefinitely for EOF after the actual smoke worker exits.
        foreach ($task in @($stdout, $stderr)) {
            if ($task.Wait(3000)) { Write-Host ($task.GetAwaiter().GetResult()) }
            else { Write-Host 'Standard-user output pipe did not close; using the worker result file' }
        }
        $resultPath = Join-Path $work 'results.json'
        $rows = @()
        if (Test-Path -LiteralPath $resultPath) {
            $rows = @(Get-Content -LiteralPath $resultPath -Raw | ConvertFrom-Json)
            foreach ($row in $rows) {
                Write-Host "$($row.Status) $($row.Backend) / $($row.Phase): $($row.Errors -join '; ')"
                if ($CiSummary) { $CiSummary.Matrix.Add($row) }
            }
        }
        if ($worker.ExitCode -ne 0) { throw "The standard-user filesystem smoke test failed (exit $($worker.ExitCode))" }
        if ($rows.Count -ne 10) { throw 'The standard-user worker did not report all ten cases' }
        if ((Get-FileHash -LiteralPath $Image).Hash -ne (Get-FileHash -LiteralPath (Join-Path $work 'application.dwarfs')).Hash) {
            throw 'The standard-user test altered the DwarFS image'
        }
    } finally {
        if ($worker) { Stop-Filesystem $worker }
        if ($account) { Remove-LocalUser -SID $account.SID }
        $password.Dispose()
    }
}
