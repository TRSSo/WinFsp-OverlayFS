function Get-ZipFixtureEntries([switch] $Updated) {
    $utf8 = [Text.Encoding]::UTF8
    $files = [ordered]@{ 'project/manifest.txt' = $utf8.GetBytes('portable-project') }
    if ($Updated) {
        $files['project/data.bin'] = $utf8.GetBytes('new-short-data')
        $files['project/笔记.txt'] = $utf8.GetBytes('已保存')
    } else {
        $data = [byte[]]::new(262144)
        $data[0] = 0x41
        $data[-1] = 0x5A
        $files['project/data.bin'] = $data
        $files['project/obsolete.txt'] = $utf8.GetBytes('remove on update')
    }
    return $files
}

function Write-ZipFixtureEntry($Entry, [byte[]] $Bytes, [switch] $Truncate) {
    $stream = $Entry.Open()
    try {
        if ($Truncate) { $stream.SetLength(0) }
        $stream.Write($Bytes, 0, $Bytes.Length)
    } finally {
        $stream.Dispose()
    }
}

function New-ZipFixture([string] $Path) {
    $files = Get-ZipFixtureEntries
    $zip = [IO.Compression.ZipFile]::Open($Path, 'Create')
    try {
        foreach ($name in $files.Keys) {
            $entry = $zip.CreateEntry($name, 'NoCompression')
            Write-ZipFixtureEntry $entry $files[$name]
        }
    } finally {
        $zip.Dispose()
    }
}

function Assert-ZipFixture([string] $Path, $Expected) {
    $zip = [IO.Compression.ZipFile]::OpenRead($Path)
    try {
        if ($zip.Entries.Count -ne $Expected.Count) { throw "Unexpected entry count in $Path" }
        foreach ($name in $Expected.Keys) {
            $entry = $zip.GetEntry($name)
            $bytes = $Expected[$name]
            if (!$entry -or $entry.Length -ne $bytes.Length) { throw "Unexpected length or missing ZIP entry: $name in $Path" }
            $stream = $entry.Open()
            try {
                $actualHash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($stream))
                $expectedHash = [Convert]::ToHexString([Security.Cryptography.SHA256]::HashData($bytes))
                if ($actualHash -ne $expectedHash) { throw "ZIP entry payload changed: $name in $Path" }
            } finally {
                $stream.Dispose()
            }
        }
    } finally {
        $zip.Dispose()
    }
}

function Test-MountedZipPackage($Mount, $Lower, $Upper, $Leaf, $Phase, $Label) {
    $path = Join-Path $Mount $Leaf
    $upperPath = if ($Lower) { Join-Path $Upper $Leaf }
    $factory = Get-ZipFixtureEntries
    $updated = Get-ZipFixtureEntries -Updated

    if ($Phase -ne 'remount') {
        Assert-ZipFixture $path $factory
        if ($upperPath -and (Test-Path -LiteralPath $upperPath)) {
            throw "Read-only ZIP access copied up the archive / $Label"
        }
        if ($Phase -eq 'fresh') {
            Write-Host "PASS fresh writable layer sees the unchanged factory ZIP / $Label"
            return
        }

        $oldHash = (Get-FileHash -LiteralPath $path).Hash
        $oldLength = (Get-Item -LiteralPath $path).Length
        $zip = [IO.Compression.ZipFile]::Open($path, 'Update')
        try {
            Write-ZipFixtureEntry ($zip.GetEntry('project/data.bin')) $updated['project/data.bin'] -Truncate
            $zip.GetEntry('project/obsolete.txt').Delete()
            $add = $zip.CreateEntry('project/笔记.txt', 'Optimal')
            Write-ZipFixtureEntry $add $updated['project/笔记.txt']
        } finally {
            # Update mode rewrites the archive, including its central directory, on close.
            $zip.Dispose()
        }
        if ((Get-Item -LiteralPath $path).Length -ge $oldLength) {
            throw "ZIP rewrite failed to truncate the archive / $Label"
        }
        if ($Lower -and (Get-FileHash -LiteralPath (Join-Path $Lower $Leaf)).Hash -ne $oldHash) {
            throw "ZIP update changed the source archive / $Label"
        }
    }

    Assert-ZipFixture $path $updated
    if ($Lower) {
        Assert-ZipFixture (Join-Path $Lower $Leaf) $factory
        if ((Get-FileHash -LiteralPath $upperPath).Hash -ne (Get-FileHash -LiteralPath $path).Hash) {
            throw "ZIP contents did not reach the upper / $Label / $Phase"
        }
    }
    Write-Host "PASS ZIP entry rewrite, removal, Unicode addition and intact archive / $Label / $Phase"
}
