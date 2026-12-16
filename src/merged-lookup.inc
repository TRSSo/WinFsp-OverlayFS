/* 在合并视图 (upper 优先，其次 lower) 中查找文件属性 */
static NTSTATUS QueryPathAttributes(PCWSTR Path, PDWORD Attr) {
  *Attr = GetFileAttributesW(Path);
  DWORD Error = *Attr == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
  return MissingPath(Error) ? STATUS_SUCCESS : W32Err(Error);
}

/* Another open descriptor may predate a change to the reparse data. */
static NTSTATUS QueryLinkState(const OVL_DESC *Desc, PBOOLEAN Link) {
  *Link = Desc->IsLink;
  if (!Desc->UpperExists || !Desc->RelName || !Desc->RelName[0] ||
      (Desc->RelName[0] == L'\\' && !Desc->RelName[1]))
    return STATUS_SUCCESS;
  DWORD Attr;
  NTSTATUS R = QueryPathAttributes(Desc->UpperPath, &Attr);
  if (NT_SUCCESS(R)) {
    if (Attr == INVALID_FILE_ATTRIBUTES)
      return STATUS_OBJECT_NAME_NOT_FOUND;
    *Link = !!(Attr & FILE_ATTRIBUTE_REPARSE_POINT);
  }
  return R;
}

static NTSTATUS GetBackingAttributes(PCWSTR Root, PCWSTR Rel,
                                         PDWORD Attr, PWSTR *FoundPath) {
  PWSTR Path = StrCat2(Root, Rel);
  if (!Path)
    return STATUS_NO_MEMORY;
  NTSTATUS R = QueryPathAttributes(Path, Attr);
  if (NT_SUCCESS(R) && *Attr != INVALID_FILE_ATTRIBUTES && FoundPath)
    *FoundPath = Path;
  else
    free(Path);
  return R;
}

/* An absent or hidden name has INVALID_FILE_ATTRIBUTES, not an error. */
static NTSTATUS MergedLookup(PCWSTR Rel, PDWORD Attr) {
  NTSTATUS R = GetBackingAttributes(g_UpperRoot, Rel, Attr, NULL);
  if (!NT_SUCCESS(R) || *Attr != INVALID_FILE_ATTRIBUTES)
    return R;

  BOOLEAN Hidden;
  R = QueryLowerHidden(Rel, TRUE, &Hidden);
  return !NT_SUCCESS(R) || Hidden ? R : GetBackingAttributes(g_LowerRoot, Rel, Attr, NULL);
}

