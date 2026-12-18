# Builds one pinned DwarFS source tree, rebuilding only the driver after a
# Windows-only capability change. Never installs either DwarFS build.
param([Parameter(Mandatory)] [string] $WorkDir,
      [Parameter(Mandatory)] [string] $VcpkgRoot,
      [Parameter(Mandatory)] [string] $WinFspSdk)
$ErrorActionPreference = 'Stop'
$PSNativeCommandUseErrorActionPreference = $false
$sourceRevision = 'cd45711fe6528eca4d4b8e11f851d45da41e57e1'
$portBaseline = '62159a45e18f3a9ac0548628dcaf74fcb60c6ff9'
$tag = 'v0.15.10'
$source = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'dwarfs-source')).FullName
$build = Join-Path $WorkDir 'build'

function Invoke-Checked([string] $Executable, [string[]] $Arguments) {
    & $Executable @Arguments
    if ($LASTEXITCODE -ne 0) { throw "$Executable failed with exit code $LASTEXITCODE ($Arguments)" }
}
function Invoke-GitFetch([string] $RepoPath, [string[]] $RefArgs) {
    for ($attempt = 1; $attempt -le 3; ++$attempt) {
        & git -C $RepoPath fetch --depth=1 @RefArgs
        if ($LASTEXITCODE -eq 0) { return }
        if ($attempt -eq 3) { throw "git fetch failed after $attempt attempts ($RefArgs)" }
        Start-Sleep -Seconds ($attempt * 2)
    }
}
Invoke-Checked git @('-C', $source, 'init', '-q')
Invoke-Checked git @('-C', $source, 'config', 'core.autocrlf', 'false')
Invoke-GitFetch $source @('https://github.com/mhx/dwarfs.git', ('refs/tags/{0}:refs/tags/{0}' -f $tag))
Invoke-Checked git @('-C', $source, 'checkout', '--detach', "refs/tags/$tag")
$actual = & git -C $source rev-parse HEAD
if ($LASTEXITCODE -ne 0 -or $actual -cne $sourceRevision) { throw "Unexpected DwarFS source revision $actual" }
$manifest = Get-Content -LiteralPath (Join-Path $source 'vcpkg.json') -Raw | ConvertFrom-Json
if ($manifest.'builtin-baseline' -cne $portBaseline) { throw 'DwarFS vcpkg manifest baseline changed' }

# Ensure the pinned ports baseline is available even on a shallow runner image.
$toolchain = Join-Path $VcpkgRoot 'scripts/buildsystems/vcpkg.cmake'
if (!(Test-Path -LiteralPath $toolchain)) { throw "Runner vcpkg toolchain missing: $toolchain" }
& git -C $VcpkgRoot cat-file -e "$portBaseline^{commit}" 2>$null
if ($LASTEXITCODE -ne 0) {
    Invoke-GitFetch $VcpkgRoot @('https://github.com/microsoft/vcpkg.git', $portBaseline)
}
$triplets = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'triplets')).FullName
@'
set(VCPKG_TARGET_ARCHITECTURE x64)
set(VCPKG_CRT_LINKAGE static)
set(VCPKG_LIBRARY_LINKAGE static)
set(VCPKG_BUILD_TYPE release)
'@ | Set-Content -LiteralPath (Join-Path $triplets 'x64-windows-static-release.cmake') -Encoding utf8NoBOM

$configure = @('-S', $source, '-B', $build, '-G', 'Ninja', '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_MSVC_RUNTIME_LIBRARY=MultiThreaded',
    "-DCMAKE_TOOLCHAIN_FILE=$toolchain", '-DVCPKG_TARGET_TRIPLET=x64-windows-static-release',
    "-DVCPKG_OVERLAY_TRIPLETS=$triplets", "-DWINFSP_PATH=$WinFspSdk",
    '-DWITH_FUSE_DRIVER=ON', '-DWITH_LIBDWARFS=ON', '-DWITH_UNIVERSAL_BINARY=OFF',
    '-DWITH_TESTS=OFF', '-DWITH_BENCHMARKS=OFF', '-DWITH_TOOLS=OFF', '-DWITH_MAN_OPTION=OFF')
Invoke-Checked cmake $configure
$driver = Join-Path $build 'dwarfs.exe'
$buildArgs = @('--build', $build, '--target', 'dwarfs-bin', '--parallel', '4')
Invoke-Checked cmake $buildArgs
if (!(Test-Path -LiteralPath $driver -PathType Leaf)) { throw "DwarFS executable not produced: $driver" }

$baselineDir = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'baseline')).FullName
$plusDir = [IO.Directory]::CreateDirectory((Join-Path $WorkDir 'plus')).FullName
Copy-Item -LiteralPath $driver -Destination $baselineDir
$baselineHash = (Get-FileHash -LiteralPath (Join-Path $baselineDir 'dwarfs.exe')).Hash

$entry = Join-Path $source 'tools/src/dwarfs_main.cpp'
$text = [IO.File]::ReadAllText($entry).Replace([string][char]13, '')
$before = @'
void* op_init(struct fuse_conn_info* /*conn*/, struct fuse_config* /*cfg*/) {
  // TODO: config?
'@
$after = @'
void* op_init(struct fuse_conn_info* conn, struct fuse_config* /*cfg*/) {
#ifdef _WIN32
  conn->want |= conn->capable & FUSE_CAP_READDIRPLUS;
#else
  (void)conn;
#endif
  // TODO: config?
'@
$before = $before.Replace([string][char]13, '')
if ([regex]::Matches($text, [regex]::Escape($before)).Count -ne 1) { throw 'DwarFS FUSE3 init anchor changed' }
[IO.File]::WriteAllText($entry, $text.Replace($before, $after.Replace([string][char]13, '')))
Invoke-Checked git @('-C', $source, 'diff', '--check')
$diff = @(& git -C $source diff -- tools/src/dwarfs_main.cpp)
if ($LASTEXITCODE -ne 0 -or !$diff.Count) { throw 'Missing candidate capability patch' }
[IO.File]::WriteAllText((Join-Path $env:GITHUB_WORKSPACE 'dwarfs-readdirplus.patch'), ($diff -join [char]10) + [char]10)
Invoke-Checked cmake $buildArgs
Copy-Item -LiteralPath $driver -Destination $plusDir
$plusHash = (Get-FileHash -LiteralPath (Join-Path $plusDir 'dwarfs.exe')).Hash
if ($plusHash -eq $baselineHash) { throw 'Baseline and patched executables are identical' }
@("source=$sourceRevision", "ports=$portBaseline", "baseline_sha256=$baselineHash", "plus_sha256=$plusHash") |
    Set-Content -LiteralPath (Join-Path $env:GITHUB_WORKSPACE 'dwarfs-readdirplus-build.txt') -Encoding utf8NoBOM
