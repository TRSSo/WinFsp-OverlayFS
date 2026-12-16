function New-DirectoryNotifySeed([string] $Root, [string] $Folder) {
    $dir = [IO.Directory]::CreateDirectory((Join-Path $Root $Folder)).FullName
    foreach ($leaf in @('edited.ini', 'replaced.ini', 'deleted.ini')) {
        [IO.File]::WriteAllText((Join-Path $dir $leaf), 'lower-original')
    }
}

function Test-DirectoryNotify([string] $Mount, [string] $Lower, [string] $Upper,
                              [string] $Folder, [string] $Probe, [string] $Label) {
    if ($Lower -and (Test-Path -LiteralPath (Join-Path $Upper $Folder))) {
        throw "Directory notification fixture must start entirely in the lower / $Label"
    }

    & $Probe '--directory-notifications' $Mount $Folder
    if ($LASTEXITCODE -ne 0) { throw "Directory notification probe failed / $Label ($LASTEXITCODE)" }

    $dir = Join-Path $Mount $Folder
    Assert-Content $dir 'edited.ini' 'edited-by-watcher-probe'
    Assert-Content $dir 'replaced.ini' 'new-config-from-temp'
    foreach ($leaf in @('deleted.ini', 'editor.tmp')) {
        if (Test-Path -LiteralPath (Join-Path $dir $leaf)) { throw "Unexpected visible $leaf / $Label" }
    }
    if ($Lower) {
        $original = Join-Path $Lower $Folder
        foreach ($leaf in @('edited.ini', 'replaced.ini', 'deleted.ini')) {
            Assert-Content $original $leaf 'lower-original'
        }
    }
    Write-Host "PASS directory watcher sees edit, atomic replacement and removal without internal names / $Label"
}
