[CmdletBinding()]
param(
    [Parameter(Mandatory)] [string] $Mount,
    [Parameter(Mandatory)] [string] $Upper,
    [Parameter(Mandatory)] [string] $Lower
)

$ErrorActionPreference = 'Stop'

# Generic filesystem operations are covered by WinFsp; the backing
# directories below check copy-up and whiteout, which it cannot see.
$copy = 'copy-up.txt'
$hide = 'whiteout.txt'
Set-Content -LiteralPath (Join-Path $lower $copy) -Value 'original'
Set-Content -LiteralPath (Join-Path $lower $hide) -Value 'keep in lower'
Set-Content -LiteralPath (Join-Path $mount $copy) -Value 'updated'
if ((Get-Content -LiteralPath (Join-Path $upper $copy)) -ne 'updated' -or
    (Get-Content -LiteralPath (Join-Path $lower $copy)) -ne 'original') {
  throw 'Copy-up did not preserve the original lower file'
}
Remove-Item -LiteralPath (Join-Path $mount $hide)
if ((Test-Path -LiteralPath (Join-Path $mount $hide)) -or
    -not (Test-Path -LiteralPath (Join-Path $lower $hide))) {
  throw 'Whiteout did not hide the file without deleting lower'
}

# Test copy-up and SetSecurity separately; neither may change lower.
$aclFile = 'acl-copy.txt'
$lowerAclFile = Join-Path $lower $aclFile
$upperAclFile = Join-Path $upper $aclFile
$mountedAclFile = Join-Path $mount $aclFile
Set-Content -LiteralPath $lowerAclFile -Value 'lower'
$guests = [Security.Principal.SecurityIdentifier]::new('S-1-5-32-546')
$rights = [Security.AccessControl.FileSystemRights]::Delete
$deny = [Security.AccessControl.FileSystemAccessRule]::new($guests, $rights, 'Deny')
$sd = Get-Acl -LiteralPath $lowerAclFile
$sd.SetAccessRule($deny)
Set-Acl -LiteralPath $lowerAclFile -AclObject $sd
$originalSddl = (Get-Acl -LiteralPath $lowerAclFile).Sddl
[IO.File]::AppendAllText($mountedAclFile, 'upper')
$upperSd = Get-Acl -LiteralPath $upperAclFile
$rules = $upperSd.GetAccessRules($true, $true, [Security.Principal.SecurityIdentifier])
if (-not ($rules | Where-Object {
  $_.IdentityReference.Value -eq $guests.Value -and
  $_.AccessControlType -eq 'Deny' -and ($_.FileSystemRights -band $rights)
})) { throw 'Copy-up dropped the lower DACL deny rule' }

$mounted = [IO.FileInfo]::new($mountedAclFile)
$sd = [IO.FileSystemAclExtensions]::GetAccessControl($mounted, 'Access')
$sd.RemoveAccessRuleSpecific($deny)
[IO.FileSystemAclExtensions]::SetAccessControl($mounted, $sd)
if ((Get-Acl -LiteralPath $lowerAclFile).Sddl -ne $originalSddl -or
    (Get-Acl -LiteralPath $upperAclFile).Sddl -eq $upperSd.Sddl) {
  throw 'SetSecurity did not update only the upper file'
}
Write-Host 'ACL copy-up and upper-only SetSecurity passed'

# A restrictive DACL with READ_CONTROL still visible to the backing
# process must allow DELETE without granting file-data reads.
$restrictedName = 'acl-delete-only.txt'
$restrictedUpper = Join-Path $upper $restrictedName
$restrictedMount = Join-Path $mount $restrictedName
Set-Content -LiteralPath $restrictedUpper -Value 'restricted'
$sid = [Security.Principal.WindowsIdentity]::GetCurrent().User.Value
$restrictedSd = [Security.AccessControl.FileSecurity]::new()
$restrictedSd.SetSecurityDescriptorSddlForm("D:P(A;;0x00130000;;;$sid)", 'Access')
[IO.FileSystemAclExtensions]::SetAccessControl([IO.FileInfo]::new($restrictedUpper), $restrictedSd)
$denied = $false
try {
  $handle = [IO.File]::OpenRead($restrictedMount)
  $handle.Dispose()
}
catch {
  if ($_.Exception.GetBaseException() -isnot [UnauthorizedAccessException]) { throw }
  $denied = $true
}
if (-not $denied) { throw 'DACL unexpectedly allowed file-data reads' }
[IO.File]::Delete($restrictedMount)
if (Get-ChildItem -LiteralPath $upper -Name | Where-Object { $_ -eq $restrictedName }) {
  throw 'DACL allowed DELETE, but the upper file was not deleted'
}
Write-Host 'Restricted DACL denies data reads and permits deletion with READ_CONTROL'

# Both short and maximum-length lower names must use one physical directory.
$leaves = @('short.txt', ('x' * 255))
$internal = ([string][char]0xF03A) + ([string][char]0xF02E)
$lowerMarker = Join-Path $lower 'marker-test'
$mergedMarker = Join-Path $mount 'marker-test'
$upperMarker = Join-Path $upper 'marker-test'
$physicalMarkers = Join-Path $upperMarker $internal
New-Item -ItemType Directory -Path $lowerMarker | Out-Null
foreach ($leaf in $leaves) {
  $lowerFile = [IO.Path]::Combine($lowerMarker, $leaf)
  $mergedFile = [IO.Path]::Combine($mergedMarker, $leaf)
  [IO.File]::WriteAllText($lowerFile, 'lower, unchanged')
  if ([IO.File]::ReadAllText($mergedFile) -ne 'lower, unchanged') { throw 'Lower file could not be read' }
  [IO.File]::Delete($mergedFile)
  $marker = [IO.FileInfo]::new([IO.Path]::Combine($physicalMarkers, $leaf))
  if (!$marker.Exists -or $marker.Length -ne 0 -or
      !($marker.Attributes -band [IO.FileAttributes]::Hidden) -or
      [IO.File]::Exists($mergedFile) -or [IO.File]::ReadAllText($lowerFile) -ne 'lower, unchanged') {
    throw "Wrong marker layout or overlay visibility (name length $($leaf.Length))"
  }
}
if ([IO.Directory]::GetFileSystemEntries($upperMarker).Length -ne 1 -or
    [IO.Directory]::GetFileSystemEntries($physicalMarkers).Length -ne 2 -or
    [IO.Directory]::GetFileSystemEntries($mergedMarker).Length -ne 0 -or
    [IO.Directory]::Exists([IO.Path]::Combine($mergedMarker, $internal))) {
  throw 'Whiteouts must share one private directory'
}
$recreated = [IO.Path]::Combine($mergedMarker, $leaves[0])
[IO.File]::WriteAllText($recreated, 'recreated in upper')
if ([IO.File]::Exists([IO.Path]::Combine($physicalMarkers, $leaves[0])) -or
    [IO.File]::ReadAllText($recreated) -ne 'recreated in upper') {
  throw 'Recreating a hidden lower name must remove its marker'
}
[IO.File]::Delete($recreated)
[IO.Directory]::Delete($mergedMarker)
if ([IO.Directory]::Exists($mergedMarker) -or [IO.Directory]::Exists($physicalMarkers) -or
    ![IO.Directory]::Exists($lowerMarker)) {
  throw 'Directory with only whiteout markers did not delete cleanly'
}

$lowerMixed = Join-Path $lower 'mixed-lower'
$mergedMixed = Join-Path $mount 'mixed-lower'
$renamedMixed = Join-Path $mount 'MIXED-LOWER'
New-Item -ItemType Directory -Path $lowerMixed | Out-Null
Set-Content -LiteralPath (Join-Path $lowerMixed 'seed.txt') -Value 'lower child'
Add-Type -Name Native -Namespace OverlayRegression -MemberDefinition '[System.Runtime.InteropServices.DllImport("kernel32.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode, SetLastError = true)] public static extern bool MoveFileEx(string source, string destination, uint flags);'
if (-not [OverlayRegression.Native]::MoveFileEx($mergedMixed, $mergedMixed, 0)) {
  throw "No-op rename of lower directory failed: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
}
if (-not [OverlayRegression.Native]::MoveFileEx($mergedMixed, $renamedMixed, 0)) {
  throw "Case-only rename of lower directory failed: $([Runtime.InteropServices.Marshal]::GetLastWin32Error())"
}
if ((Get-Content -LiteralPath (Join-Path $renamedMixed 'seed.txt')) -ne 'lower child') {
  throw 'Case-only rename lost the lower-only child'
}
$lowerNames = [IO.Directory]::GetDirectories($lower) | Split-Path -Leaf
$upperNames = [IO.Directory]::GetDirectories($upper) | Split-Path -Leaf
if ($lowerNames -cnotcontains 'mixed-lower') { throw "Original lower spelling changed: $lowerNames" }
if ($upperNames -cnotcontains 'MIXED-LOWER') { throw "Upper spelling was not updated: $upperNames" }
$deadline = (Get-Date).AddSeconds(3)
do {
  $mergedNames = [IO.Directory]::GetDirectories($mount) | Split-Path -Leaf
  if ($mergedNames -ccontains 'MIXED-LOWER') { break }
  Start-Sleep -Milliseconds 150
} while ((Get-Date) -lt $deadline)
if ($mergedNames -cnotcontains 'MIXED-LOWER') { throw "Merged spelling was not updated: $mergedNames" }
Write-Host 'Unified whiteout layout and case-only merged-directory rename passed'
