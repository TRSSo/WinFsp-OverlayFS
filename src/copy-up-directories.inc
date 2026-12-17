/* ------------------------------------------------------------------ */
/* upper 父目录惰性 copy-up                                           */
/* ------------------------------------------------------------------ */

/* Read the lower directory before creating its upper counterpart. */
static NTSTATUS CreateBackingFile(PCWSTR Path, UINT32 Options, UINT32 Access,
                                  UINT32 Attr, PSECURITY_DESCRIPTOR Sd, UINT64 Size,
                                  PVOID Ea, ULONG EaLength, ULONG Share, PHANDLE Handle);

static NTSTATUS StageDirectoryMetadata(HANDLE Source, PCWSTR Lower, PCWSTR Upper,
                                      SECURITY_ATTRIBUTES *Sa, FILE_BASIC_INFO *Basic,
                                      PBOOLEAN Handled);

static NTSTATUS CheckUpperDirectoryCollision(PCWSTR Upper) {
  DWORD Attr = GetFileAttributesW(Upper);
  if (Attr == INVALID_FILE_ATTRIBUTES)
    return W32Err(GetLastError());
  if (Attr & FILE_ATTRIBUTE_REPARSE_POINT)
    return STATUS_NOT_SUPPORTED;
  return (Attr & FILE_ATTRIBUTE_DIRECTORY) ? STATUS_SUCCESS : STATUS_OBJECT_PATH_NOT_FOUND;
}

static NTSTATUS CopyUpperDirectory(PCWSTR Lower, DWORD LowerAttr, PCWSTR Upper) {
  HANDLE Sh = CreateFileW(Lower, FILE_READ_ATTRIBUTES | (g_LowerHasEas ? FILE_READ_EA : 0),
                          OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  if (Sh == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  FILETIME C, A, W;
  if (!GetFileTime(Sh, &C, &A, &W)) {
    NTSTATUS R = W32Err(GetLastError());
    CloseHandle(Sh);
    return R;
  }
  FILE_BASIC_INFO Basic = {0};
  Basic.FileAttributes = LowerAttr & (FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN |
      FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED | FILE_ATTRIBUTE_OFFLINE);
  if (!Basic.FileAttributes)
    Basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;
  Basic.CreationTime.QuadPart = ((UINT64)C.dwHighDateTime << 32) | C.dwLowDateTime;
  Basic.LastAccessTime.QuadPart = ((UINT64)A.dwHighDateTime << 32) | A.dwLowDateTime;
  Basic.LastWriteTime.QuadPart = ((UINT64)W.dwHighDateTime << 32) | W.dwLowDateTime;

  COPY_SECURITY Security;
  NTSTATUS R = GetCopySecurity(Lower, INVALID_HANDLE_VALUE, &Security);
  if (!NT_SUCCESS(R)) {
    CloseHandle(Sh);
    return R;
  }
  SECURITY_ATTRIBUTES Sa = {sizeof Sa, &Security.Descriptor, FALSE};
  BOOLEAN Handled = FALSE;
  if (g_LowerHasStreams || g_LowerHasEas)
    R = StageDirectoryMetadata(Sh, Lower, Upper, &Sa, &Basic, &Handled);
  CloseHandle(Sh);
  if (Handled || !NT_SUCCESS(R)) {
    free(Security.Heap);
    return R;
  }

  BOOL Ok = CreateDirectoryW(Upper, &Sa);
  DWORD Error = Ok ? ERROR_SUCCESS : GetLastError();
  free(Security.Heap);
  if (!Ok)
    return (Error == ERROR_ALREADY_EXISTS || Error == ERROR_FILE_EXISTS)
        ? CheckUpperDirectoryCollision(Upper) : W32Err(Error);

  /* Keep metadata writes best effort for restrictive backing directory ACLs. */
  HANDLE Dh = CreateFileW(Upper, FILE_WRITE_ATTRIBUTES, OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  if (Dh != INVALID_HANDLE_VALUE) {
    SetFileInformationByHandle(Dh, FileBasicInfo, &Basic, sizeof Basic);
    CloseHandle(Dh);
  }
  return STATUS_SUCCESS;
}

/* 确保 upper 层存在指定的目录，若不存在则从 lower 层 copy-up */
static NTSTATUS EnsureUpperDir(PCWSTR Rel, PCWSTR Upper) {
  DWORD Attr;
  NTSTATUS R = QueryPathAttributes(Upper, &Attr);
  if (!NT_SUCCESS(R) || Attr != INVALID_FILE_ATTRIBUTES) {
    if (!NT_SUCCESS(R))
      return R;
    if (Attr & FILE_ATTRIBUTE_REPARSE_POINT)
      return STATUS_NOT_SUPPORTED;
    return (Attr & FILE_ATTRIBUTE_DIRECTORY) ? STATUS_SUCCESS : STATUS_OBJECT_PATH_NOT_FOUND;
  }
  BOOLEAN Hidden;
  R = QueryLowerHidden(Rel, TRUE, &Hidden);
  if (!NT_SUCCESS(R) || Hidden) {
    return NT_SUCCESS(R) ? STATUS_OBJECT_PATH_NOT_FOUND : R;
  }
  PWSTR Lower = StrCat2(g_LowerRoot, Rel);
  DWORD LowerAttr;
  R = Lower ? QueryPathAttributes(Lower, &LowerAttr) : STATUS_NO_MEMORY;
  if (!NT_SUCCESS(R) || LowerAttr == INVALID_FILE_ATTRIBUTES) {
    free(Lower);
    return NT_SUCCESS(R) ? STATUS_OBJECT_PATH_NOT_FOUND : R;
  }
  R = (LowerAttr & FILE_ATTRIBUTE_REPARSE_POINT) ? STATUS_NOT_SUPPORTED :
      !(LowerAttr & FILE_ATTRIBUTE_DIRECTORY) ? STATUS_OBJECT_PATH_NOT_FOUND :
      CopyUpperDirectory(Lower, LowerAttr, Upper);
  free(Lower);
  return R;
}

/* 确保 upper 层存在指定路径的所有父目录 */
static NTSTATUS EnsureUpperParents(PCWSTR Rel) {
  PCWSTR First = *Rel ? wcschr(Rel + 1, L'\\') : NULL;
  if (!First)
    return STATUS_SUCCESS;

  /* Reuse one mutable backing path. Its suffix is the overlay-relative path. */
  PWSTR Upper = StrCat2(g_UpperRoot, Rel);
  if (!Upper)
    return STATUS_NO_MEMORY;
  SIZE_T RootLength = wcslen(g_UpperRoot);
  /* StrCat2 shares the delimiter when the backing root ends in a slash. */
  BOOLEAN SharedSlash = RootLength && g_UpperRoot[RootLength - 1] == L'\\' && *Rel == L'\\';
  PWSTR Relative = Upper + RootLength - SharedSlash;
  NTSTATUS R = STATUS_SUCCESS;
  for (PWSTR End = Relative + (First - Rel); *End; ++End) {
    if (*End == L'\\') {
      *End = L'\0';
      R = EnsureUpperDir(Relative, Upper);
      *End = L'\\';
      if (!NT_SUCCESS(R))
        break;
    }
  }
  free(Upper);
  return R;
}
