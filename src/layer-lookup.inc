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

typedef struct {
  SECURITY_DESCRIPTOR Descriptor;
  /* Self-relative descriptors contain aligned SID/ACL fields. */
  union {
    SECURITY_DESCRIPTOR Align;
    BYTE Bytes[512];
  } Small;
  PVOID Heap;
} COPY_SECURITY;

static NTSTATUS ReadCopySecurity(HANDLE H, COPY_SECURITY *Copy) {
  Copy->Heap = NULL;
  SIZE_T Size = sizeof Copy->Small.Bytes;
  PSECURITY_DESCRIPTOR Original = Copy->Small.Bytes;
  NTSTATUS R = ReadSecurity(H, Original, &Size);
  if (R == STATUS_BUFFER_OVERFLOW) {
    if (Size <= sizeof Copy->Small.Bytes)
      return STATUS_INVALID_SECURITY_DESCR;
    Original = malloc(Size);
    if (!Original)
      return STATUS_NO_MEMORY;
    Copy->Heap = Original;
    R = ReadSecurity(H, Original, &Size);
  }
  if (NT_SUCCESS(R)) {
    SECURITY_DESCRIPTOR *Sd = &Copy->Descriptor;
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
  if (!NT_SUCCESS(R)) {
    free(Copy->Heap);
    Copy->Heap = NULL;
  }
  return R;
}

/* The data handle already carries READ_CONTROL through GENERIC_READ. If
   the lower does not advertise ACLs, keep using the upper-root policy. */
static NTSTATUS GetCopySecurity(PCWSTR Lower, HANDLE Source, COPY_SECURITY *Copy) {
  if (g_LowerHasAcls && Source != INVALID_HANDLE_VALUE)
    return ReadCopySecurity(Source, Copy);
  HANDLE H = OpenUnderlying(g_LowerHasAcls ? Lower : g_UpperRoot,
                             TRUE, READ_CONTROL, FILE_OPEN_REPARSE_POINT);
  if (H == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  NTSTATUS R = ReadCopySecurity(H, Copy);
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

/* A span lets the ancestor walk query a prefix without making or editing
   a full copy of the name. The marker spelling is shared with mutations. */
static PWSTR FormatWhiteoutPath(PCWSTR Rel, SIZE_T Length, PWSTR Local, SIZE_T Capacity) {
  static const WCHAR Marker[] = WHITEOUT_DIR L"\\";
  SIZE_T Parent = 0, Leaf = 0;
  for (SIZE_T End = Length; End; ) {
    if (Rel[--End] == L'\\') {
      Parent = End;
      Leaf = End + 1;
      break;
    }
  }
  SIZE_T Root = wcslen(g_UpperRoot);
  SIZE_T Skip = Parent && g_UpperRoot[Root - 1] == L'\\' && *Rel == L'\\';
  SIZE_T ParentChars = Parent - Skip;
  BOOL Separator = (ParentChars ? Rel[Parent - 1] : g_UpperRoot[Root - 1]) != L'\\';
  SIZE_T Total = Root + ParentChars + Separator + ARRAYSIZE(Marker) + Length - Leaf;
  PWSTR Path = Total <= Capacity ? Local : malloc(Total * sizeof(WCHAR));
  if (!Path)
    return NULL;

  PWSTR Out = Path;
  memcpy(Out, g_UpperRoot, Root * sizeof(WCHAR));
  Out += Root;
  memcpy(Out, Rel + Skip, ParentChars * sizeof(WCHAR));
  Out += ParentChars;
  if (Separator)
    *Out++ = L'\\';
  memcpy(Out, Marker, (ARRAYSIZE(Marker) - 1) * sizeof(WCHAR));
  Out += ARRAYSIZE(Marker) - 1;
  memcpy(Out, Rel + Leaf, (Length - Leaf) * sizeof(WCHAR));
  Out[Length - Leaf] = 0;
  return Path;
}

static PWSTR WhiteoutPathOf(PCWSTR Rel) {
  return FormatWhiteoutPath(Rel, wcslen(Rel), NULL, 0);
}

static NTSTATUS QueryWhiteoutSpan(PCWSTR Rel, SIZE_T Length, BOOLEAN *Hidden) {
  WCHAR Local[MAX_PATH * 2];
  PWSTR Path = FormatWhiteoutPath(Rel, Length, Local, ARRAYSIZE(Local));
  if (!Path)
    return STATUS_NO_MEMORY;
  DWORD Attr = GetFileAttributesW(Path);
  DWORD Error = Attr == INVALID_FILE_ATTRIBUTES ? GetLastError() : ERROR_SUCCESS;
  if (Path != Local)
    free(Path);
  *Hidden = Attr != INVALID_FILE_ATTRIBUTES;
  return MissingPath(Error) ? STATUS_SUCCESS : W32Err(Error);
}

static NTSTATUS QueryWhiteout(PCWSTR Rel, BOOLEAN *Hidden) {
  return QueryWhiteoutSpan(Rel, wcslen(Rel), Hidden);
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
  for (PCWSTR End = wcschr(Rel + Checked + 1, L'\\'); End && End[1]; End = wcschr(End + 1, L'\\')) {
    NTSTATUS R = QueryWhiteoutSpan(Rel, End - Rel, Hidden);
    if (!NT_SUCCESS(R) || *Hidden)
      return R;
  }
  return IncludeLeaf ? QueryWhiteout(Rel, Hidden) : STATUS_SUCCESS;
}

static NTSTATUS QueryLowerHidden(PCWSTR Rel, BOOLEAN IncludeLeaf, BOOLEAN *Hidden) {
  return QueryLowerHiddenFrom(Rel, IncludeLeaf, 0, Hidden);
}
