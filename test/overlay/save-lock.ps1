function New-LockedSaveSeed([string] $Root, [string] $Folder) {
    $dir = [IO.Directory]::CreateDirectory((Join-Path $Root $Folder)).FullName
    foreach ($kind in @('move', 'replace')) {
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
