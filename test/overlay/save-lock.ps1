function New-LockedSaveSeed([string] $Root, [string] $Folder) {
    $dir = [IO.Directory]::CreateDirectory((Join-Path $Root $Folder)).FullName
    foreach ($kind in @('move', 'replace', 'shared-reader')) {
        [IO.File]::WriteAllText((Join-Path $dir "$kind.ini"), 'old-config')
    }
}

function Test-LockedConfigSave($Mount, $Lower, $Upper, $Folder, $Probe, $Label) {
    $dir = Join-Path $Mount $Folder
    if ($Lower -and (Test-Path -LiteralPath (Join-Path $Upper $Folder))) {
        throw "Locked-save fixture was already copied up / $Label"
    }
    foreach ($kind in @('move', 'replace')) {
        $target = Join-Path $dir "$kind.ini"
        $temp = Join-Path $dir "$kind.tmp"
        $backup = Join-Path $dir "$kind.bak"
        $backupArg = if ($kind -eq 'replace') { $backup } else { '-' }
        [IO.File]::WriteAllText($temp, 'new-config')

        # PowerShell owns this reader; the save is attempted by a separate native process.
        # Read/write sharing excludes delete, so replacement must wait for the reader.
        $reader = [IO.File]::Open($target, 'Open', 'Read', 'ReadWrite')
        try {
            Invoke-PackagedWriteProbe $Probe @('--locked-config-save', $temp, $target, $backupArg, 'blocked')
            Assert-Content $dir "$kind.ini" 'old-config'
            Assert-Content $dir "$kind.tmp" 'new-config'
            if (Test-Path -LiteralPath $backup) { throw "Blocked save created a backup / $Label / $kind" }
        } finally {
            $reader.Dispose()
        }

        Invoke-PackagedWriteProbe $Probe @('--locked-config-save', $temp, $target, $backupArg, 'retry')
        Assert-Content $dir "$kind.ini" 'new-config'
        if (Test-Path -LiteralPath $temp) { throw "Successful save left its temporary file / $Label / $kind" }
        if ($kind -eq 'replace') { Assert-Content $dir "$kind.bak" 'old-config' }
        if ($Lower) {
            Assert-Content (Join-Path $Upper $Folder) "$kind.ini" 'new-config'
            Assert-Content (Join-Path $Lower $Folder) "$kind.ini" 'old-config'
        }
        Write-Host "PASS locked config save preserves old and staged data then retries / $Label / $kind"
    }
}

function Test-ConfigSharedReader($Mount, $Lower, $Upper, $Folder, $Probe, $Label, [int] $ExpectedStatus) {
    $dir = Join-Path $Mount $Folder
    $target = Join-Path $dir 'shared-reader.ini'
    $temp = "$target.tmp"
    $retired = "$target.old"
    if ($Lower -and (Test-Path -LiteralPath (Join-Path $Upper "$Folder\shared-reader.ini"))) {
        throw "Expected the original config in the lower / $Label"
    }
    [IO.File]::WriteAllText($temp, 'published-version')
    $share = [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete
    $reader = [IO.File]::Open($target, 'Open', 'Read', $share)
    try {
        & $Probe '--locked-config-save' $temp $target '-' 'observe' | Write-Host
        $status = $LASTEXITCODE
        if ($status -notin @(0, 5, 32)) {
            throw "Unexpected same-name replacement status $status / $Label"
        }
        if ($PSBoundParameters.ContainsKey('ExpectedStatus') -and $status -ne $ExpectedStatus) {
            throw "Same-name replacement returned Win32 $status instead of native $ExpectedStatus / $Label"
        }

        if ($status -ne 0) {
            # A classic one-step replace may be refused while the destination
            # remains open. Rename it away first, without closing the reader.
            Assert-Content $dir 'shared-reader.ini' 'old-config'
            Assert-Content $dir 'shared-reader.ini.tmp' 'published-version'
            Invoke-PackagedWriteProbe $Probe @('--locked-config-save', $target, $retired, '-', 'retry') | Out-Host
            Invoke-PackagedWriteProbe $Probe @('--locked-config-save', $temp, $target, '-', 'retry') | Out-Host
            Assert-Content $dir 'shared-reader.ini.old' 'old-config'
        }

        Assert-Content $dir 'shared-reader.ini' 'published-version'
        if (Test-Path -LiteralPath $temp) { throw "Published file left the staged name visible / $Label" }
        $text = [IO.StreamReader]::new($reader, [Text.Encoding]::UTF8, $false, 1024, $true)
        try {
            if ($text.ReadToEnd() -cne 'old-config') {
                throw "A retained reader saw bytes from the replacement / $Label"
            }
        } finally {
            $text.Dispose()
        }
    } finally {
        $reader.Dispose()
    }

    if ($status -ne 0) {
        [IO.File]::Delete($retired)
        if (Test-Path -LiteralPath $retired) { throw "Retired file survived cleanup / $Label" }
    }
    if ($Lower) {
        Assert-Content (Join-Path $Lower $Folder) 'shared-reader.ini' 'old-config'
        Assert-Content (Join-Path $Upper $Folder) 'shared-reader.ini' 'published-version'
    }
    Write-Host "PASS retained shared reader keeps old bytes after new contents are published / $Label / direct Win32 $status"
    return $status
}
