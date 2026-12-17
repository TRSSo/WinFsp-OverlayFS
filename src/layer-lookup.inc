/* ------------------------------------------------------------------ */
/* 合并视图查找 / whiteout                                            */
/* ------------------------------------------------------------------ */

/* 在 lower 层查找指定相对路径，若存在则返回其全路径 */
static BOOLEAN MissingPath(DWORD Error) {
  return Error == ERROR_FILE_NOT_FOUND || Error == ERROR_PATH_NOT_FOUND;
}

static NTSTATUS ReadSecurity(HANDLE H, PSECURITY_DESCRIPTOR Sd, SIZE_T *Size) {
  DWORD Needed = 0;
  BOOL Ok = GetKernelObjectSecurity(H, OVL_SEC, Sd, (DWORD)*Size, &Needed);
  DWORD Error = Ok ? ERROR_SUCCESS : GetLastError();
  *Size = Needed;
  return Error == ERROR_INSUFFICIENT_BUFFER ? STATUS_BUFFER_OVERFLOW : W32Err(Error);
}

static NTSTATUS ReadPathSecurity(PCWSTR Path, PSECURITY_DESCRIPTOR Sd, SIZE_T *Size) {
  /* Read the final object itself. OpenUnderlying still follows backing roots. */
  HANDLE H = OpenUnderlying(Path, TRUE, READ_CONTROL, FILE_OPEN_REPARSE_POINT);
  if (H == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  NTSTATUS R = ReadSecurity(H, Sd, Size);
  CloseHandle(H);
  return R;
}

static NTSTATUS ReadCopySecurity(HANDLE H, SECURITY_DESCRIPTOR *Sd, PVOID *Backing) {
  SIZE_T Size = 0;
  NTSTATUS R = ReadSecurity(H, NULL, &Size);
  if (R != STATUS_BUFFER_OVERFLOW)
    return R == STATUS_SUCCESS ? STATUS_INVALID_SECURITY_DESCR : R;
  PSECURITY_DESCRIPTOR Original = malloc(Size);
  if (!Original)
    return STATUS_NO_MEMORY;
  R = ReadSecurity(H, Original, &Size);
  if (NT_SUCCESS(R)) {
    BOOL Present, Defaulted;
    PACL Dacl;
    PSID Owner, Group;
    if (!InitializeSecurityDescriptor(Sd, SECURITY_DESCRIPTOR_REVISION) ||
        !GetSecurityDescriptorOwner(Original, &Owner, &Defaulted) ||
        !SetSecurityDescriptorOwner(Sd, Owner, FALSE) ||
        !GetSecurityDescriptorGroup(Original, &Group, &Defaulted) ||
        !SetSecurityDescriptorGroup(Sd, Group, FALSE) ||
        !GetSecurityDescriptorDacl(Original, &Present, &Dacl, &Defaulted) ||
        !SetSecurityDescriptorDacl(Sd, Present, Dacl, FALSE) ||
        !SetSecurityDescriptorControl(Sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED))
      R = W32Err(GetLastError());
  }
  if (NT_SUCCESS(R))
    *Backing = Original;
  else
    free(Original);
  return R;
}

/* The data handle already carries READ_CONTROL through GENERIC_READ. If
   the lower does not advertise ACLs, keep using the upper-root policy. */
static NTSTATUS GetCopySecurity(PCWSTR Lower, HANDLE Source, SECURITY_DESCRIPTOR *Sd,
                                PVOID *Backing) {
  if (g_LowerHasAcls && Source != INVALID_HANDLE_VALUE)
    return ReadCopySecurity(Source, Sd, Backing);
  HANDLE H = OpenUnderlying(g_LowerHasAcls ? Lower : g_UpperRoot,
                             TRUE, READ_CONTROL, FILE_OPEN_REPARSE_POINT);
  if (H == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  NTSTATUS R = ReadCopySecurity(H, Sd, Backing);
  CloseHandle(H);
  return R;
}

static BOOL QueryVolumeFlags(PCWSTR Path, PDWORD Flags) {
  HANDLE H = OpenUnderlying(Path, TRUE, FILE_READ_ATTRIBUTES, 0);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  BOOL Ok = GetVolumeInformationByHandleW(H, 0, 0, 0, 0, Flags, NULL, 0);
  CloseHandle(H);
  return Ok;
}

static BOOLEAN QueryVolumeFeatures(PCWSTR Path, BOOLEAN *HasAcls, PBOOLEAN HasStreams,
                                   PBOOLEAN HasEas) {
  DWORD Flags = 0;
  BOOL Ok = QueryVolumeFlags(Path, &Flags);
  if (Ok) {
    *HasAcls = !!(Flags & FILE_PERSISTENT_ACLS);
    if (HasStreams)
      *HasStreams = !!(Flags & FILE_NAMED_STREAMS);
    if (HasEas)
      *HasEas = !!(Flags & FILE_SUPPORTS_EXTENDED_ATTRIBUTES);
  }
  return Ok;
}

static BOOLEAN LoadEaFunctions(void) {
  HMODULE Nt = GetModuleHandleW(L"ntdll.dll");
  if (!Nt)
    return FALSE;
  g_QueryEa = (OVL_QUERY_EA)GetProcAddress(Nt, "NtQueryEaFile");
  g_SetEa = (OVL_SET_EA)GetProcAddress(Nt, "NtSetEaFile");
  g_QueryInfo = (OVL_QUERY_INFO)GetProcAddress(Nt, "NtQueryInformationFile");
  g_QueryNamedAttributes = (OVL_QUERY_NAMED_ATTRS)GetProcAddress(Nt, "NtQueryAttributesFile");
  g_QueryDirectory = (OVL_QUERY_DIRECTORY)GetProcAddress(Nt, "NtQueryDirectoryFile");
  g_NtCreate = (OVL_NT_CREATE)GetProcAddress(Nt, "NtCreateFile");
  g_UpcaseChar = (OVL_UPCASE_CHAR)GetProcAddress(Nt, "RtlUpcaseUnicodeChar");
  return g_QueryEa && g_SetEa && g_QueryInfo && g_NtCreate && g_UpcaseChar;
}

static DWORD GetLowerAttributes(PCWSTR Rel, PWSTR *Path) {
  PWSTR p = StrCat2(g_LowerRoot, Rel);
  DWORD Attr = p ? GetFileAttributesW(p) : INVALID_FILE_ATTRIBUTES;
  if (Attr != INVALID_FILE_ATTRIBUTES)
    *Path = p;
  else
    free(p);
  return Attr;
}

/* A lower file remains relevant for whiteouts, but never for enumeration.
   A lower directory symlink is not a directory to merge either. */
static BOOLEAN HasLowerDirectory(const OVL_DESC *Desc) {
  return (Desc->LowerAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ==
         FILE_ATTRIBUTE_DIRECTORY;
}

static BOOLEAN ReservedMetadataPath(PCWSTR Path) {
  for (PCWSTR P = Path; *P;) {
    if (*P == L'\\') { ++P; continue; }
    PCWSTR End = wcschr(P, L'\\');
    SIZE_T Count = End ? (SIZE_T)(End - P) : wcslen(P);
    if ((Count == ARRAYSIZE(WHITEOUT_DIR) - 1 &&
         _wcsnicmp(P, WHITEOUT_DIR, Count) == 0) ||
        (Count == ARRAYSIZE(COPY_STAGE_DIR) - 1 &&
         _wcsnicmp(P, COPY_STAGE_DIR, Count) == 0) ||
        (Count == ARRAYSIZE(ROOT_LINK_PREFIX) - 1 &&
         _wcsnicmp(P, ROOT_LINK_PREFIX, Count) == 0))
      return TRUE;
    if (!End)
      break;
    P = End + 1;
  }
  return FALSE;
}

static PWSTR WhiteoutPathOf(PCWSTR Rel) {
  PCWSTR Slash = wcsrchr(Rel, L'\\');
  SIZE_T ParentLen = Slash ? Slash - Rel : 0;
  PCWSTR Leaf = Slash ? Slash + 1 : Rel;
  SIZE_T RootLen = wcslen(g_UpperRoot);
  SIZE_T Skip = ParentLen && g_UpperRoot[RootLen - 1] == L'\\' && *Rel == L'\\';
  SIZE_T Total = RootLen + ParentLen + ARRAYSIZE(WHITEOUT_DIR) + wcslen(Leaf) + 2;
  PWSTR p = malloc(Total * sizeof(WCHAR));
  if (!p)
    return NULL;
  wcscpy_s(p, Total, g_UpperRoot);
  wcsncat_s(p, Total, Rel + Skip, ParentLen - Skip);
  if (p[wcslen(p) - 1] != L'\\')
    wcscat_s(p, Total, L"\\");
  wcscat_s(p, Total, WHITEOUT_DIR L"\\");
  wcscat_s(p, Total, Leaf);
  return p;
}

static NTSTATUS QueryWhiteout(PCWSTR Rel, BOOLEAN *Hidden) {
  PWSTR Path = WhiteoutPathOf(Rel);
  if (!Path)
    return STATUS_NO_MEMORY;
  DWORD Attr = GetFileAttributesW(Path);
  DWORD Error = Attr == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
  free(Path);
  *Hidden = Attr != INVALID_FILE_ATTRIBUTES;
  return MissingPath(Error) ? STATUS_SUCCESS : W32Err(Error);
}

/* A directory recreated in upper keeps its entry's whiteout. Upper
   names still win, but no backing lower entry below it is visible. */
/* Checked is the length of a prefix already found unmasked in this request.
   Only callers walking successively longer components of the same name use it. */
static NTSTATUS QueryLowerHiddenFrom(PCWSTR Rel, BOOLEAN IncludeLeaf,
                                    SIZE_T Checked, BOOLEAN *Hidden) {
  *Hidden = FALSE;
  if (!*Rel || (Rel[0] == L'\\' && !Rel[1]))
    return STATUS_SUCCESS;
  PCWSTR First = wcschr(Rel + Checked + 1, L'\\');
  if (First) {
    PWSTR Copy = StrDup(Rel);
    if (!Copy)
      return STATUS_NO_MEMORY;
    NTSTATUS R = STATUS_SUCCESS;
    for (PWSTR End = Copy + (First - Rel); End && End[1]; End = wcschr(End + 1, L'\\')) {
      *End = 0;
      R = QueryWhiteout(Copy, Hidden);
      *End = L'\\';
      if (!NT_SUCCESS(R) || *Hidden)
        break;
    }
    free(Copy);
    if (!NT_SUCCESS(R) || *Hidden)
      return R;
  }
  return IncludeLeaf ? QueryWhiteout(Rel, Hidden) : STATUS_SUCCESS;
}

static NTSTATUS QueryLowerHidden(PCWSTR Rel, BOOLEAN IncludeLeaf, BOOLEAN *Hidden) {
  return QueryLowerHiddenFrom(Rel, IncludeLeaf, 0, Hidden);
}
