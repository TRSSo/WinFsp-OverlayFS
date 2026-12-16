/* Staged link recovery and lower link mutation probes. */
static BOOL TestLinkRecovery(HANDLE Stage) {
  FILE_STANDARD_INFO Info;
  if (!GetFileInformationByHandleEx(Stage, FileStandardInfo, &Info, sizeof Info))
    return FALSE;
  PWSTR Abandoned = StrCat2(g_UpperRoot, L"\\" COPY_STAGE_DIR
      L"\\00000000-0000000000000000-00000000.lnk");
  if (!Abandoned)
    return FALSE;
  BOOL Ok;
  if (Info.Directory)
    Ok = CreateDirectoryW(Abandoned, NULL);
  else {
    HANDLE H = CreateFileW(Abandoned, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL, NULL);
    Ok = H != INVALID_HANDLE_VALUE;
    if (Ok)
      CloseHandle(H);
  }
  if (Ok) {
    CleanCopyStages();
    Ok = GetFileAttributesW(Abandoned) == INVALID_FILE_ATTRIBUTES &&
        GetLastError() == ERROR_FILE_NOT_FOUND &&
        GetFileInformationByHandleEx(Stage, FileStandardInfo, &Info, sizeof Info) &&
        !Info.DeletePending;
  }
  free(Abandoned);
  return Ok;
}

static NTSTATUS NTAPI DenyEaWrite(HANDLE H, PIO_STATUS_BLOCK Io, PVOID B, ULONG L);

static int TestLowerLinkRollback(BOOL Directory, BOOL EaFailure, BOOL StreamFailure) {
  static WCHAR OldFile[] = L"\\lower-move-file", NewFile[] = L"\\lower-move-file-dest";
  static WCHAR OldDir[] = L"\\lower-move-dir", NewDir[] = L"\\lower-move-dir-dest";
  PWSTR Old = Directory ? OldDir : OldFile, New = Directory ? NewDir : NewFile;
  PVOID Context = NULL;
  FSP_FSCTL_OPEN_FILE_INFO Info = {0};
  NTSTATUS R = OvlOpen(NULL, Old, FILE_OPEN_REPARSE_POINT |
                        (Directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE),
                        DELETE | ProbeAccess, &Context, &Info.FileInfo);
  if (!NT_SUCCESS(R)) {
    fprintf(stderr, "Cannot open lower link for rename probe: 0x%08lX\n", (ULONG)R);
    return 107;
  }
  OVL_DESC *Desc = Context;
  PWSTR Marker = WhiteoutPathOf(Old), Destination = StrCat2(g_UpperRoot, New);
  if (!Marker || !Destination)
    return 108;

  OVL_SET_EA SetEa = g_SetEa;
  PWSTR StreamPath = NULL;
  if (EaFailure)
    g_SetEa = DenyEaWrite;
  else if (StreamFailure) {
    StreamPath = StrCat2(Desc->LowerPath, L":LinkMeta:$DATA");
    if (!StreamPath)
      return 108;
    FailedStreamPath = StreamPath;
  } else
    FailLinkPublication = TRUE;
  SawSafeLinkRecovery = FALSE;
  R = OvlRename(NULL, Desc, Old, New, FALSE);
  FailLinkPublication = FALSE;
  g_SetEa = SetEa;
  FailedStreamPath = NULL;
  free(StreamPath);
  if (!EaFailure && !StreamFailure && !SawSafeLinkRecovery) {
    fprintf(stderr, "Startup cleanup did not preserve the active lower %s link stage\n",
            Directory ? "directory" : "file");
    return 109;
  }
  NTSTATUS Expected = EaFailure ? STATUS_ACCESS_DENIED :
      W32Err(StreamFailure ? ERROR_READ_FAULT : ERROR_SHARING_VIOLATION);
  if (R != Expected || Desc->UpperExists ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Destination) != INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Failed lower link rename lost rollback state: 0x%08lX\n", (ULONG)R);
    return 109;
  }
  PWSTR Pattern = StrCat2(g_UpperRoot, L"\\" COPY_STAGE_DIR L"\\*.lnk");
  if (!Pattern)
    return 110;
  WIN32_FIND_DATAW Data;
  HANDLE Find = Pattern ? FindFirstFileW(Pattern, &Data) : INVALID_HANDLE_VALUE;
  free(Pattern);
  if (Find != INVALID_HANDLE_VALUE) {
    FindClose(Find);
    return 110;
  }

  free(Destination);
  free(Marker);
  OvlClose(NULL, Context);
  return 0;
}

static int RawLinkControl(PCWSTR Mode, PCWSTR Name, PCWSTR Target, BOOLEAN Directory) {
  LINK_BUFFER Expected = {0}, Actual;
  DWORD Tag = Directory ? IO_REPARSE_TAG_MOUNT_POINT : IO_REPARSE_TAG_SYMLINK;
  const WCHAR Print[] = L"raw-link-test";
  WCHAR Substitute[MAX_PATH * 2];
  PCWSTR DosTarget = wcsncmp(Target, L"\\\\?\\", 4) == 0 ? Target + 4 : Target;
  int Count = swprintf_s(Substitute, ARRAYSIZE(Substitute), L"\\??\\%ls", DosTarget);
  if (Count < 0)
    return 111;
  USHORT TargetBytes = (USHORT)(Count * sizeof(WCHAR));
  USHORT PrintOffset = TargetBytes + sizeof(WCHAR);
  DWORD Start;
  PWSTR Path;
  Expected.Data.ReparseTag = Tag;
  if (Directory) {
    Start = FIELD_OFFSET(REPARSE_DATA_BUFFER, MountPointReparseBuffer.PathBuffer);
    Expected.Data.MountPointReparseBuffer.SubstituteNameLength = TargetBytes;
    Expected.Data.MountPointReparseBuffer.PrintNameOffset = PrintOffset;
    Expected.Data.MountPointReparseBuffer.PrintNameLength = sizeof Print - sizeof(WCHAR);
    Path = Expected.Data.MountPointReparseBuffer.PathBuffer;
  } else {
    Start = FIELD_OFFSET(REPARSE_DATA_BUFFER, SymbolicLinkReparseBuffer.PathBuffer);
    Expected.Data.SymbolicLinkReparseBuffer.SubstituteNameLength = TargetBytes;
    Expected.Data.SymbolicLinkReparseBuffer.PrintNameOffset = PrintOffset;
    Expected.Data.SymbolicLinkReparseBuffer.PrintNameLength = sizeof Print - sizeof(WCHAR);
    Path = Expected.Data.SymbolicLinkReparseBuffer.PathBuffer;
  }
  memcpy(Path, Substitute, PrintOffset);
  memcpy((PBYTE)Path + PrintOffset, Print, sizeof Print);
  DWORD Size = Start + PrintOffset + sizeof Print;
  Expected.Data.ReparseDataLength = (USHORT)(Size - REPARSE_DATA_BUFFER_HEADER_SIZE);
  DWORD Access = FILE_READ_ATTRIBUTES;
  if (wcscmp(Mode, L"raw-check"))
    Access |= FILE_WRITE_ATTRIBUTES;
  HANDLE H = CreateFileW(Name, Access, OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "Raw link open failed: %lu\n", GetLastError());
    return 112;
  }
  DWORD Bytes = 0;
  int Result = 0;
  if (!wcscmp(Mode, L"raw-clear")) {
    Expected.Data.ReparseDataLength = 0;
    if (!DeviceIoControl(H, FSCTL_DELETE_REPARSE_POINT, &Expected,
                          REPARSE_DATA_BUFFER_HEADER_SIZE, NULL, 0, &Bytes, NULL)) {
      fprintf(stderr, "Raw link clear failed: %lu\n", GetLastError());
      Result = 113;
    }
  } else {
    if (!wcscmp(Mode, L"raw-set") &&
        !DeviceIoControl(H, FSCTL_SET_REPARSE_POINT, &Expected, Size, NULL, 0, &Bytes, NULL)) {
      fprintf(stderr, "Raw link set failed: %lu\n", GetLastError());
      Result = 114;
    } else if (!DeviceIoControl(H, FSCTL_GET_REPARSE_POINT, NULL, 0, &Actual,
                                 sizeof Actual, &Bytes, NULL)) {
      fprintf(stderr, "Raw link query failed: %lu\n", GetLastError());
      Result = 115;
    } else if (Bytes != Size || memcmp(&Expected, &Actual, Size)) {
      fprintf(stderr, "Raw link data changed: tag=%08lX size=%lu expected=%lu\n",
              Actual.Data.ReparseTag, Bytes, Size);
      Result = 116;
    }
  }
  CloseHandle(H);
  return Result;
}

static int LinkControl(int argc, wchar_t **argv) {
  HANDLE Token;
  if (!OpenProcessToken(GetCurrentProcess(), TOKEN_ADJUST_PRIVILEGES | TOKEN_QUERY, &Token))
    return 100;
  TOKEN_PRIVILEGES Privileges = {0};
  Privileges.PrivilegeCount = 1;
  Privileges.Privileges[0].Attributes = SE_PRIVILEGE_ENABLED;
  if (!LookupPrivilegeValueW(NULL, L"SeCreateSymbolicLinkPrivilege", &Privileges.Privileges[0].Luid)) {
    CloseHandle(Token);
    return 101;
  }
  BOOL Ok = AdjustTokenPrivileges(Token, FALSE, &Privileges, 0, NULL, NULL);
  DWORD Error = GetLastError();
  CloseHandle(Token);
  if (!Ok || Error != ERROR_SUCCESS) {
    fprintf(stderr, "Cannot enable test symlink privilege: %lu\n", Error);
    return 102;
  }
  if (argc == 6 && !wcsncmp(argv[2], L"raw-", 4))
    return RawLinkControl(argv[2], argv[3], argv[4], !wcscmp(argv[5], L"dir"));
  if (argc == 6 && !wcscmp(argv[2], L"create")) {
    DWORD Flags = !wcscmp(argv[5], L"dir") ? SYMBOLIC_LINK_FLAG_DIRECTORY : 0;
    Ok = CreateSymbolicLinkW(argv[3], argv[4], Flags);
  } else if (argc == 4 && !wcscmp(argv[2], L"clear")) {
    HANDLE H = CreateFileW(argv[3], FILE_WRITE_ATTRIBUTES, OVL_SHARE, NULL, OPEN_EXISTING,
                            FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
    if (H == INVALID_HANDLE_VALUE) {
      fprintf(stderr, "Open link object failed: %lu\n", GetLastError());
      return 103;
    }
    REPARSE_DATA_BUFFER Data = {0};
    Data.ReparseTag = IO_REPARSE_TAG_SYMLINK;
    DWORD Bytes;
    Ok = DeviceIoControl(H, FSCTL_DELETE_REPARSE_POINT, &Data, REPARSE_DATA_BUFFER_HEADER_SIZE,
                         NULL, 0, &Bytes, NULL);
    Error = GetLastError();
    CloseHandle(H);
    SetLastError(Error);
  } else
    return 104;
  if (!Ok) {
    Error = GetLastError();
    fprintf(stderr, "Link operation failed: %lu\n", Error);
    if (Error == ERROR_REPARSE_TAG_INVALID || Error == ERROR_REPARSE_TAG_MISMATCH ||
        Error == ERROR_CANT_ACCESS_FILE || Error == ERROR_NOT_SUPPORTED)
      return 106;
    return 105;
  }
  return 0;
}
