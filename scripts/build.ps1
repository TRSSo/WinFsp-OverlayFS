[CmdletBinding()]
param(
    [string] $OutputPath = 'ovlfs.exe',
    [string] $ProbePath,
    [string] $Version = 'v0.0.0',
    [string] $Sdk = (Join-Path ([Environment]::GetEnvironmentVariable('ProgramFiles(x86)')) 'WinFsp')
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
$work = Join-Path ([IO.Path]::GetTempPath()) ("overlayfs-build-" + [guid]::NewGuid())
$null = [IO.Directory]::CreateDirectory($work)
$header = Join-Path $work 'build-version.h'

function Build-Executable($Source, $Destination, $ObjectName) {
    $out = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($Destination)
    $clArgs = @(
        '/nologo', '/utf-8', '/O2', '/W3', '/I', (Join-Path $Sdk 'inc'), "/FI$header",
        "/Fo:$(Join-Path $work $ObjectName)", $Source, '/link',
        "/LIBPATH:$(Join-Path $Sdk 'lib')", 'winfsp-x64.lib', 'advapi32.lib', "/OUT:$out"
    )
    & cl.exe @clArgs
    if ($LASTEXITCODE -ne 0 -or !(Test-Path -LiteralPath $out -PathType Leaf)) {
        throw "MSVC build failed for $Source ($LASTEXITCODE)"
    }
}

try {
    $define = '#define OVL_BUILD_VERSION ' + (ConvertTo-Json -InputObject $Version -Compress)
    Set-Content -LiteralPath $header -Value $define -Encoding utf8NoBOM
    Build-Executable (Join-Path $repo 'src/ovlfs.c') $OutputPath 'ovlfs.obj'
    if ($ProbePath) {
        Build-Executable (Join-Path $repo 'test/native/copy-up-probe.c') $ProbePath 'copy-up-probe.obj'
    }
} finally {
    Remove-Item -LiteralPath $work -Recurse -Force -ErrorAction SilentlyContinue
}
