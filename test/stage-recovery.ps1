# Fixtures for real mount-time cleanup. Use the backing paths, not the merged view.
function Test-RecoveryBoundary([string] $Upper, [string] $Probe, [string] $Phase) {
    $stage = Join-Path $Upper (Get-CopyStageName)
    $target = Join-Path $Upper 'recovery-boundary-target'
    $targetFile = Join-Path $target 'value.txt'
    $ordinary = Join-Path $stage 'notes.tmp'
    $directory = Join-Path $stage '00000000-0000000000000000-00000001.dir'
    $fileLink = Join-Path $stage '00000000-0000000000000000-00000002.tmp'
    $junction = Join-Path $stage '00000000-0000000000000000-00000003.lnk'
    $abandonedLink = Join-Path $stage '00000000-0000000000000000-00000004.lnk'

    if ($Phase -eq 'write') {
        $null = [IO.Directory]::CreateDirectory($target)
        [IO.File]::WriteAllText($targetFile, 'link target')
        [IO.File]::WriteAllText($ordinary, 'not a staging filename')
        $null = [IO.Directory]::CreateDirectory($directory)
        [IO.File]::WriteAllText((Join-Path $directory 'payload.txt'), 'not a staging marker')
        $null = [IO.Directory]::CreateDirectory($junction)
        [IO.File]::WriteAllText($fileLink, '')
        [IO.File]::WriteAllText($abandonedLink, '')
    }

    $action = if ($Phase -eq 'write') { 'raw-set' } else { 'raw-check' }
    & $Probe '--link-control' $action $fileLink $targetFile 'file'
    if ($LASTEXITCODE -ne 0) { throw "Recovery boundary: unexpected symlink result on $Phase" }
    & $Probe '--link-control' $action $junction $target 'dir'
    if ($LASTEXITCODE -ne 0) { throw "Recovery boundary: unexpected junction result on $Phase" }
    if ($Phase -eq 'write') {
        & $Probe '--link-control' 'raw-set' $abandonedLink $targetFile 'file'
        if ($LASTEXITCODE -ne 0) { throw 'Could not seed an abandoned symlink' }
        return
    }

    Assert-Content $stage 'notes.tmp' 'not a staging filename'
    Assert-Content $directory 'payload.txt' 'not a staging marker'
    Assert-Content $target 'value.txt' 'link target'
    if (@([IO.Directory]::GetFileSystemEntries($stage, [IO.Path]::GetFileName($abandonedLink))).Count) {
        throw 'A closed symlink in the staging namespace survived remount'
    }
    [IO.File]::Delete($ordinary)
    [IO.File]::Delete($fileLink)
    [IO.Directory]::Delete($junction) # Unlink only; never walk the target.
    [IO.File]::Delete((Join-Path $directory 'payload.txt'))
    [IO.Directory]::Delete($directory)
    Assert-Content $target 'value.txt' 'link target'
    [IO.File]::Delete($targetFile)
    [IO.Directory]::Delete($target)
}
