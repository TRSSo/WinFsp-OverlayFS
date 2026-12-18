# Shared helpers and entry point for the overlay-specific suites.
function Assert-Content([string] $RootDir, [string] $Name, [string] $Expected) {
    $file = Join-Path $RootDir $Name
    if ([IO.File]::ReadAllText($file) -cne $Expected) { throw "Unexpected contents: $file" }
}

function Assert-SharedBackingContent([string] $Path, [string] $Expected) {
    # A mounted writer may still be closing when we open the native backing file.
    $share = [IO.FileShare]::ReadWrite -bor [IO.FileShare]::Delete
    $reader = [IO.StreamReader]::new([IO.File]::Open($Path, 'Open', 'Read', $share))
    try {
        if ($reader.ReadToEnd() -cne $Expected) { throw "Unexpected restricted upper content: $Path" }
    } finally {
        $reader.Dispose()
    }
}

function Assert-Pristine([string] $Path) {
    Assert-Content $Path 'config.txt' 'seed'
    Assert-Content $Path 'remove-me.txt' 'lower'
    if ([IO.File]::Exists((Join-Path $Path 'upper-only.txt'))) {
        throw "Upper file leaked into $Path"
    }
}

function Write-InPlaceText([string] $Path, [string] $Text) {
    $file = [IO.File]::Open($Path, [IO.FileMode]::Open, [IO.FileAccess]::Write)
    try {
        $bytes = [Text.Encoding]::UTF8.GetBytes($Text)
        $file.SetLength(0)
        $file.Write($bytes, 0, $bytes.Length)
    } finally { $file.Dispose() }
}

foreach ($suite in @('namespace', 'copyup', 'metadata', 'streams', 'reparse', 'rename', 'sparse', 'mapped-large', 'packaged-write', 'packaged-app', 'packaged-dll-update', 'notifications', 'save-lock', 'range-lock', 'zip-package', 'delete-on-close')) {
    . (Join-Path $PSScriptRoot "overlay/$suite.ps1")
}
