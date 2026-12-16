function Invoke-DirectoryStreamProbe([string] $Probe, [string] $Mode, [string] $Path,
                                     [string] $Name, [string] $Value = '-') {
    & $Probe '--directory-stream' $Mode $Path $Name $Value
    if ($LASTEXITCODE -ne 0) { throw "Directory stream $Mode $Name failed: $LASTEXITCODE" }
}

function Test-MountedDirectoryStreams([string] $Mount, [string] $Lower, [string] $Upper,
                                       [string] $Probe, [string] $Label, [string] $Phase) {
    $dir = Join-Path $Mount 'directory-ads'
    $moved = Join-Path $Mount 'directory-ads-moved'
    if ($Phase -eq 'write') {
        if ($Label -eq 'ntfs-ntfs') {
            Invoke-DirectoryStreamProbe $Probe check $dir Preserved 'lower directory stream'
            if ([IO.Directory]::Exists((Join-Path $Upper 'directory-ads'))) {
                throw 'Reading a directory stream caused copy-up'
            }
        }
        Invoke-DirectoryStreamProbe $Probe set $dir Added 'upper directory stream'
        Invoke-DirectoryStreamProbe $Probe set $dir Temporary 'temp'
        Invoke-DirectoryStreamProbe $Probe delete $dir Temporary
        if ($Label -eq 'ntfs-ntfs') {
            Invoke-DirectoryStreamProbe $Probe check $dir Preserved 'lower directory stream'
        }
        [IO.Directory]::Move($dir, $moved)
    }
    Invoke-DirectoryStreamProbe $Probe check $moved Added 'upper directory stream'
    Assert-Content $Mount 'directory-ads-moved\seed.txt' 'directory seed'
    Assert-Content $Lower 'directory-ads\seed.txt' 'directory seed'
    if ([IO.Directory]::Exists($dir)) { throw 'Renamed directory exposed its old lower path' }
    if ($Label -eq 'ntfs-ntfs') {
        Invoke-DirectoryStreamProbe $Probe check $moved Preserved 'lower directory stream'
    }
    Write-Host "PASS mounted directory ADS / $Label / $Phase"
}

function Test-MountedStreams([string] $Mount, [string] $Lower, [string] $Upper,
                              [string] $Label, [string] $Phase) {
    $name = 'ads-live.txt'
    $path = Join-Path $Mount $name
    $moved = Join-Path $Mount 'ads-live-moved.txt'
    if ($Phase -eq 'write') {
        if ($Label -eq 'ntfs-ntfs') {
            $source = Join-Path $Mount 'ads-delete-lower.txt'
            if ((Get-Content -LiteralPath $source -Stream Old -Raw) -ne 'lower stream') {
                throw 'Could not read the lower ADS through the overlay'
            }
            $upperSource = Join-Path $Upper 'ads-delete-lower.txt'
            if ([IO.File]::Exists($upperSource)) { throw 'Reading a stream caused copy-up' }
            Remove-Item -LiteralPath $source -Stream Old
            if ((Get-Item -LiteralPath $source -Stream *).Stream -contains 'Old') {
                throw 'Deleted lower stream reappeared'
            }
            Assert-Content $Mount 'ads-delete-lower.txt' 'lower base'
            if ((Get-Content -LiteralPath (Join-Path $Lower 'ads-delete-lower.txt') -Stream Old -Raw) -ne 'lower stream') {
                throw 'Deleting a merged stream changed the lower stream'
            }
        }
        Set-Content -LiteralPath $path -Stream 'KeepData' -Value 'new data' -NoNewline
        Set-Content -LiteralPath $path -Stream 'DeleteMe' -Value 'extra' -NoNewline
        if ((Get-Content -LiteralPath $path -Stream KeepData -Raw) -ne 'new data') {
            throw 'Could not read the ADS just created'
        }
        Set-Content -LiteralPath $path -Stream 'KeepData' -Value 'overwritten' -NoNewline
        Remove-Item -LiteralPath $path -Stream DeleteMe
        Assert-Content $Mount $name 'ADS host main data'
        [IO.File]::Move($path, $moved)
    }
    $streams = @(Get-Item -LiteralPath $moved -Stream *)
    if ($streams.Stream -notcontains 'KeepData' -or $streams.Stream -contains 'DeleteMe' -or
        (Get-Content -LiteralPath $moved -Stream KeepData -Raw) -ne 'overwritten') {
        throw 'ADS listing, removal or rename did not preserve the expected state'
    }
    Assert-Content $Mount 'ads-live-moved.txt' 'ADS host main data'
    Assert-Content $Lower $name 'ADS host main data'
    if ([IO.File]::Exists($path)) { throw 'ADS host rename exposed the old lower path' }
    Write-Host "PASS mounted file ADS / $Label / $Phase"
}

function Test-MountedStreamCache([string] $Mount, [string] $Upper, [string] $Probe,
                                 [string] $Label, [string] $Phase, [int] $TimeoutMs) {
    foreach ($kind in @('file', 'directory')) {
        $leaf = "ads-cache-$Phase-$kind"
        & $Probe '--stream-cache' $kind (Join-Path $Mount $leaf) (Join-Path $Upper $leaf) $TimeoutMs
        if ($LASTEXITCODE -ne 0) { throw "Mounted ADS cache $kind regression: $LASTEXITCODE" }
        Write-Host "PASS ADS listing continues across expiry and refreshes / $Label / $Phase / $kind"
    }
}

function Assert-BackingStreams([string] $Root) {
    $path = Join-Path $Root 'stream-copy-probe.bin'
    $mark = Get-Content -LiteralPath $path -Stream Zone.Identifier -Raw
    $text = Get-Content -LiteralPath $path -Stream ExtraData -Raw
    if ($mark -ne '[ZoneTransfer] ZoneId=3' -or $text -ne 'user stream') {
        throw 'Backing copy did not preserve named streams'
    }
}

function Test-StreamCopyUp([string] $Mount, [string] $Lower, [string] $Upper,
                           [string] $Probe, [string] $Phase) {
    $name = 'stream-copy-probe.bin'
    if ($Phase -eq 'write') {
        & $Probe $Lower $Upper 'copy-stream-failure'
        if ($LASTEXITCODE -ne 0) { throw "Stream copy rollback failed: $LASTEXITCODE" }
        Assert-Content $Mount $name 'base before copy'
        Write-InPlaceText (Join-Path $Mount $name) 'base after copy'
    }
    Assert-Content $Mount $name 'base after copy'
    Assert-Content $Lower $name 'base before copy'
    Assert-BackingStreams $Lower
    Assert-BackingStreams $Upper
    Write-Host "PASS copy-up preserves named streams / $Phase"
}

function Test-MountedStreamIdentity($Mount, $Upper, $CopyProbe, $Label, $Phase) {
    $streamIdentityMode = if ($Label -like '*memfs*') { 'stable' } else { 'rename' }
    $nativeStreamDir = Join-Path $Upper "stream-id-native-$phase"
    $mountedStreamLeaf = "stream-id-mounted-$phase"
    & $copyProbe '--stream-handle-identity' $nativeStreamDir $nativeStreamDir $streamIdentityMode
    if ($LASTEXITCODE -ne 0) { throw "Native ADS handle identity control failed: $LASTEXITCODE" }
    & $copyProbe '--stream-handle-identity' (Join-Path $mount $mountedStreamLeaf) `
        (Join-Path $Upper $mountedStreamLeaf) $streamIdentityMode
    if ($LASTEXITCODE -ne 0) { throw "Mounted ADS handle identity regression: $LASTEXITCODE" }
    Write-Host "PASS ADS handle data and inventory stay on the opened file / $Label / $phase / $streamIdentityMode"
}
