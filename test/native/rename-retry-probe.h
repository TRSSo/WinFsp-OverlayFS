/* Prepared rename and retry/failure probes. */
static OVL_NT_CREATE RealNtCreate;

static NTSTATUS NTAPI PauseAfterStageCreate(PHANDLE Handle, ACCESS_MASK Access,
                                           POBJECT_ATTRIBUTES Object, PIO_STATUS_BLOCK Io,
                                           PLARGE_INTEGER Size, ULONG Attr, ULONG Share,
                                           ULONG Disp, ULONG Options, PVOID Ea, ULONG EaLength) {
  NTSTATUS R = RealNtCreate(Handle, Access, Object, Io, Size, Attr, Share,
                            Disp, Options, Ea, EaLength);
  if (NT_SUCCESS(R) && Disp == FILE_CREATE && (Options & FILE_DIRECTORY_FILE) &&
      !PauseDirectoryWorker()) {
    CloseHandle(*Handle);
    return W32Err(ERROR_TIMEOUT);
  }
  return R;
}

static int TestRenameRollback(PCWSTR OldLeaf, PCWSTR NewLeaf) {
  PWSTR OldName = StrCat2(L"\\", OldLeaf);
  PWSTR NewName = StrCat2(L"\\", NewLeaf);
  if (!OldName || !NewName) {
    free(OldName);
    free(NewName);
    return 7;
  }
  OVL_DESC Desc = {0};
  Desc.RelName = OldName;
  Desc.UpperPath = StrCat2(g_UpperRoot, OldName);
  Desc.UpperExists = TRUE;
  Desc.Handle = Desc.UpperPath ? OpenUnderlying(Desc.UpperPath, FALSE, DELETE | SYNCHRONIZE, 0) :
                               INVALID_HANDLE_VALUE;
  Desc.LowerAttributes = GetLowerAttributes(OldName, &Desc.LowerPath);
  ExpectedMoveMarker = WhiteoutPathOf(OldName);
  NTSTATUS R = STATUS_NO_MEMORY;
  if (Desc.Handle != INVALID_HANDLE_VALUE && Desc.LowerPath && ExpectedMoveMarker)
    R = OvlRename(NULL, &Desc, OldName, NewName, FALSE);
  if (Desc.Handle != INVALID_HANDLE_VALUE) CloseHandle(Desc.Handle);
  free((PVOID)ExpectedMoveMarker);
  ExpectedMoveMarker = NULL;
  free(Desc.UpperPath);
  free(Desc.LowerPath);
  free(Desc.RelName);
  free(NewName);
  if (!SawMoveMarker || R != W32Err(ERROR_SHARING_VIOLATION)) {
    fprintf(stderr, "Unexpected rename result: marker=%d status=0x%08lX\n", SawMoveMarker, (ULONG)R);
    return 8;
  }
  return 0;
}

static int TestRenameHandle(void) {
  static const WCHAR OldName[] = L"\\rename-handle-src";
  static const WCHAR NewName[] = L"\\rename-handle-dst";
  OVL_DESC Desc = {0};
  Desc.RelName = StrDup(OldName);
  Desc.UpperPath = StrCat2(g_UpperRoot, OldName);
  Desc.LowerAttributes = GetLowerAttributes(OldName, &Desc.LowerPath);
  Desc.IsDirectory = TRUE;
  Desc.GrantedAccess = ProbeAccess;
  PWSTR Marker = WhiteoutPathOf(OldName);
  PWSTR Destination = StrCat2(g_UpperRoot, NewName);
  PWSTR Displaced = Desc.UpperPath ? StrCat2(Desc.UpperPath, L"-displaced") : NULL;
  PWSTR CopiedChild = Desc.UpperPath ? StrCat2(Desc.UpperPath, L"\\child.txt") : NULL;
  if (!Desc.RelName || !Desc.UpperPath || !Desc.LowerPath || !Marker || !Destination ||
      !Displaced || !CopiedChild)
    return 9;
  Desc.Handle = OpenUnderlying(Desc.LowerPath, TRUE, ProbeAccess, 0);
  if (Desc.Handle == INVALID_HANDLE_VALUE)
    return 10;

  HANDLE LowerHandle = Desc.Handle;
  SourceOpenPath = Desc.UpperPath;
  DestinationOpenPath = Destination;
  DenySourceOpen = TRUE;
  NTSTATUS R = OvlRename(NULL, &Desc, OldName, NewName, FALSE);
  if (R != W32Err(ERROR_ACCESS_DENIED) || Desc.Handle != LowerHandle || Desc.UpperExists ||
      !Desc.PendingRenameDirectory || wcscmp(Desc.RelName, OldName) ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Destination) != INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Upper open failure changed the published rename state: status=0x%08lX\n", (ULONG)R);
    return 11;
  }

  DenySourceOpen = FALSE;
  /* The failed open left its own upper copy, but the name can be reused. */
  HANDLE Witness = Desc.PendingRenameDirectory;
  if (!MoveFileExW(Desc.UpperPath, Displaced, 0) || !CreateDirectoryW(Desc.UpperPath, NULL)) {
    fprintf(stderr, "Could not replace the prepared directory: last=%lu\n", GetLastError());
    return 205;
  }
  R = OvlRename(NULL, &Desc, OldName, NewName, FALSE);
  if (R != STATUS_FILE_DELETED || Desc.PendingRenameDirectory != Witness ||
      Desc.UpperExists || Desc.Handle != LowerHandle || wcscmp(Desc.RelName, OldName) ||
      GetFileAttributesW(Desc.UpperPath) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(CopiedChild) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Destination) != INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Rename retry adopted the replacement directory: status=0x%08lX\n", (ULONG)R);
    return 206;
  }

  if (!RemoveDirectoryW(Desc.UpperPath) || !MoveFileExW(Displaced, Desc.UpperPath, 0)) {
    fprintf(stderr, "Could not restore the prepared directory: last=%lu\n", GetLastError());
    return 207;
  }
  R = OvlRename(NULL, &Desc, OldName, NewName, FALSE);
  BY_HANDLE_FILE_INFORMATION Info;
  if (!NT_SUCCESS(R) || !Desc.UpperExists || Desc.Handle == LowerHandle || Desc.PendingRenameDirectory ||
      !GetFileInformationByHandle(Desc.Handle, &Info) ||
      !(Info.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
      GetFileAttributesW(Destination) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Marker) == INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Rename did not carry the prepared handle to the destination: status=0x%08lX\n", (ULONG)R);
    return 12;
  }

  CloseHandle(Desc.Handle);
  free(Desc.UpperPath);
  free(Desc.LowerPath);
  free(Desc.RelName);
  free(Marker);
  free(Destination);
  free(Displaced);
  free(CopiedChild);
  return 0;
}

/* Retry must reproduce the full ordered list, not identical padding or
   transient backing metadata across two independent directory reads. */
static BOOL SameDirectoryNames(const BYTE *Before, const BYTE *After, ULONG Bytes, BOOL WithoutIds) {
  const ULONG Header = FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf);
  for (ULONG Offset = 0; Offset + sizeof(UINT16) <= Bytes;) {
    const FSP_FSCTL_DIR_INFO *A = (PVOID)(Before + Offset);
    const FSP_FSCTL_DIR_INFO *B = (PVOID)(After + Offset);
    if (A->Size != B->Size)
      return FALSE;
    if (!A->Size)
      return Offset + sizeof(UINT16) == Bytes;
    if (A->Size < Header || A->Size > Bytes - Offset ||
        (WithoutIds && B->FileInfo.IndexNumber) ||
        memcmp(A->FileNameBuf, B->FileNameBuf, A->Size - Header))
      return FALSE;
    Offset += FSP_FSCTL_DEFAULT_ALIGN_UP(A->Size);
  }
  return FALSE;
}
