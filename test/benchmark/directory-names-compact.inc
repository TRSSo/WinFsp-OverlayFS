/* Benchmark-only representation: keep the current fold, hash and equality.
   Zero first WCHAR tags a packed, already-folded ASCII key. Real names
   cannot begin with NUL; other names stay in the original UTF-16 storage. */
static ULONG StoredNameHash(PCWSTR Name) {
  if (*Name)
    return NameHash(Name);
  ULONG Hash = 2166136261u;
  const BYTE *Key = (const BYTE *)(Name + 1);
  for (; *Key; ++Key)
    Hash = (Hash ^ *Key) * 16777619u;
  return Hash;
}

static BOOLEAN SameStoredName(PCWSTR Stored, PCWSTR Input) {
  if (*Stored)
    return SameDirectoryName(Stored, Input);
  const BYTE *Key = (const BYTE *)(Stored + 1);
  for (; *Key && *Input; ++Key, ++Input)
    if (*Key != FoldDirectoryChar(*Input))
      return FALSE;
  return !*Key && !*Input;
}
