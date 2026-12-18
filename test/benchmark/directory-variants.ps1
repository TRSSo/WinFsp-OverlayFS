function Replace-VariantAnchor([string] $Source, [string] $Anchor, [string] $Replacement) {
    $Anchor = $Anchor.Replace([string][char]13, '')
    $Replacement = $Replacement.Replace([string][char]13, '')
    if ([regex]::Matches($Source, [regex]::Escape($Anchor)).Count -ne 1) {
        throw "Update the directory variant for its production baseline: $Anchor"
    }
    $Source.Replace($Anchor, $Replacement)
}
# Reconstruct the former key format in scratch builds for like-for-like measurements.
function Get-UncachedDirectoryNameSource([string] $Source) {
    $output = $Source
    $withHash = @'
enum { NameHashChars = sizeof(ULONG) / sizeof(WCHAR) };
C_ASSERT(sizeof(ULONG) % sizeof(WCHAR) == 0);

/* Arena keys carry their cached FNV hash in front of the UTF-16 name.
   The arena is WCHAR-aligned, so read/write the hash with memcpy. */
static ULONG StoredDirectoryHash(PCWSTR Name) {
  ULONG Hash;
  memcpy(&Hash, Name - NameHashChars, sizeof Hash);
  return Hash;
}

static PWSTR NameSetStore(NAMESET *Set, PCWSTR Name, ULONG Hash) {
'@
    $withoutHash = 'static PWSTR NameSetStore(NAMESET *Set, PCWSTR Name) {'
    $output = Replace-VariantAnchor $output $withHash $withoutHash
    $output = Replace-VariantAnchor $output '  SIZE_T Chars = wcslen(Name) + 1 + NameHashChars;' '  SIZE_T Chars = wcslen(Name) + 1;'
    $withHash = @'
  memcpy(Stored, &Hash, sizeof Hash);
  Stored += NameHashChars;
  memcpy(Stored, Name, (Chars - NameHashChars) * sizeof(WCHAR));
  return Stored;
'@
    $withoutHash = @'
  memcpy(Stored, Name, Chars * sizeof(WCHAR));
  return Stored;
'@
    $output = Replace-VariantAnchor $output $withHash $withoutHash
    $output = Replace-VariantAnchor $output 'ULONG j = StoredDirectoryHash(e)' 'ULONG j = NameHash(e)'
    $withHash = @'
  ULONG Hash = NameHash(Name);
  ULONG i = Hash & (Set->Capacity - 1);
'@
    $withoutHash = '  ULONG i = NameHash(Name) & (Set->Capacity - 1);'
    $output = Replace-VariantAnchor $output $withHash $withoutHash
    $output = Replace-VariantAnchor $output 'NameSetStore(Set, Name, Hash);' 'NameSetStore(Set, Name);'
    $output = Replace-VariantAnchor $output 'if (StoredDirectoryHash(e) == Hash && SameDirectoryName(e, Name))' 'if (SameDirectoryName(e, Name))'
    $output
}
