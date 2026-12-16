/* Directory enumeration, lookup, allocation cleanup, deletion and rename failure probes. */
static int TestDirectoryReadFailure(BOOL Upper) {
  OVL_DESC Desc = {0};
  Desc.UpperExists = Upper;
  Desc.UpperPath = g_UpperRoot;
  Desc.LowerPath = g_LowerRoot;
  Desc.LowerAttributes = Upper ? INVALID_FILE_ATTRIBUTES : FILE_ATTRIBUTE_DIRECTORY;
  WCHAR Marker[] = L".";
  static UINT8 Before[65536], After[65536];
  ULONG Size = 0, Bytes = 0;
  NTSTATUS R = OvlReadDirectory(NULL, &Desc, NULL, Marker, Before, sizeof Before, &Size);
  if (!NT_SUCCESS(R) || Size <= sizeof(UINT16))
    return 13;

  FailFindNext = TRUE;
  R = OvlReadDirectory(NULL, &Desc, NULL, NULL, After, sizeof After, &Bytes);
  if (R != W32Err(ERROR_READ_FAULT) || Bytes != 0 || FailFindNext) {
    fprintf(stderr, "Directory read lost the backing error: upper=%d status=0x%08lX bytes=%lu\n",
            Upper, (ULONG)R, Bytes);
    return 14;
  }

  R = OvlReadDirectory(NULL, &Desc, NULL, Marker, After, sizeof After, &Bytes);
  FspFileSystemDeleteDirectoryBuffer(&Desc.DirBuffer);
  if (!NT_SUCCESS(R) || Bytes != Size || !SameDirectoryNames(Before, After, Bytes, FALSE)) {
    fprintf(stderr, "Directory retry reused a partial snapshot: upper=%d status=0x%08lX bytes=%lu expected=%lu\n",
            Upper, (ULONG)R, Bytes, Size);
    return 15;
  }
  DenyDirectoryIds = TRUE;
  Bytes = 0;
  R = OvlReadDirectory(NULL, &Desc, NULL, Marker, After, sizeof After, &Bytes);
  DenyDirectoryIds = FALSE;
  FspFileSystemDeleteDirectoryBuffer(&Desc.DirBuffer);
  if (!NT_SUCCESS(R) || Bytes != Size || !SameDirectoryNames(Before, After, Bytes, TRUE)) {
    fprintf(stderr, "Directory fallback did not preserve the listing without IDs: status=0x%08lX bytes=%lu\n",
            (ULONG)R, Bytes);
    return 15;
  }
  return 0;
}

static int TestDeleteScan(void) {
  OVL_DESC Desc = {0};
  Desc.RelName = L"\\delete-check";
  Desc.UpperPath = StrCat2(g_UpperRoot, L"\\delete-upper-check");
  Desc.LowerAttributes = GetLowerAttributes(Desc.RelName, &Desc.LowerPath);
  Desc.IsDirectory = TRUE;
  PWSTR Marker = WhiteoutPathOf(Desc.RelName);
  PWSTR ChildMarker = WhiteoutPathOf(L"\\delete-check\\child.txt");
  if (!Desc.UpperPath || !Desc.LowerPath || !Marker || !ChildMarker)
    return 16;

  ProbeDelete = TRUE;
  for (int Upper = 0; Upper <= 1; ++Upper) {
    Desc.UpperExists = Upper;
    FailFindNext = TRUE;
    NTSTATUS R = OvlCanDelete(NULL, &Desc, Desc.RelName);
    if (R != W32Err(ERROR_READ_FAULT) || FailFindNext) {
      fprintf(stderr, "Delete scan lost the backing error: upper=%d status=0x%08lX\n", Upper, (ULONG)R);
      return 17;
    }
  }
  Desc.UpperExists = FALSE;
  FailFindNext = TRUE;
  OvlCleanup(NULL, &Desc, Desc.RelName, FspCleanupDelete);
  if (FailFindNext || GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES)
    return 18;

  UnreadableAttributes = ChildMarker;
  NTSTATUS R = OvlCanDelete(NULL, &Desc, Desc.RelName);
  UnreadableAttributes = NULL;
  if (R != W32Err(ERROR_ACCESS_DENIED) ||
      OvlCanDelete(NULL, &Desc, Desc.RelName) != STATUS_DIRECTORY_NOT_EMPTY)
    return 19;

  free(ChildMarker);
  free(Marker);
  free(Desc.UpperPath);
  free(Desc.LowerPath);
  return 0;
}

static int TestAllocationCleanup(BOOL ReadOnly, BOOL Nonempty) {
  PWSTR Path = StrCat2(g_UpperRoot, L"\\allocation-cleanup-probe.bin");
  if (!Path)
    return 24;
  const DWORD WriteAccess = FILE_WRITE_DATA | FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  const DWORD ReadAccess = FILE_READ_ATTRIBUTES | SYNCHRONIZE;
  HANDLE Writer = CreateFileW(Path, WriteAccess, OVL_SHARE, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (Writer == INVALID_HANDLE_VALUE)
    return 25;
  const char Payload[] = "keep the data";
  const DWORD Length = Nonempty ? sizeof Payload : 0;
  DWORD Count = 0;
  /* Keep the native writer open through Cleanup to model a delayed Close. */
  if (Nonempty && (!WriteFile(Writer, Payload, Length, &Count, NULL) || Count != Length))
    return 26;
  FILE_ALLOCATION_INFO Allocation;
  Allocation.AllocationSize.QuadPart = 65536;
  FILE_STANDARD_INFO Before, After;
  if (!SetFileInformationByHandle(Writer, FileAllocationInfo, &Allocation, sizeof Allocation) ||
      !GetFileInformationByHandleEx(Writer, FileStandardInfo, &Before, sizeof Before) ||
      Before.AllocationSize.QuadPart != 65536 || Before.EndOfFile.QuadPart != Length)
    return 27;
  OVL_DESC Desc = {0};
  Desc.UpperExists = TRUE;
  Desc.GrantedAccess = ReadOnly ? ReadAccess : WriteAccess;
  Desc.Handle = ReadOnly ? OpenUnderlying(Path, FALSE, ReadAccess, 0) : Writer;
  if (Desc.Handle == INVALID_HANDLE_VALUE)
    return 28;
  OvlCleanup(NULL, &Desc, NULL, 0);
  if (!GetFileInformationByHandleEx(Writer, FileStandardInfo, &After, sizeof After) ||
      After.AllocationSize.QuadPart != Before.AllocationSize.QuadPart)
    return 29;
  OvlCleanup(NULL, &Desc, NULL, FspCleanupSetAllocationSize);
  if (!GetFileInformationByHandleEx(Writer, FileStandardInfo, &After, sizeof After))
    return 30;
  if (After.EndOfFile.QuadPart != Length || After.AllocationSize.QuadPart < Length ||
      (Nonempty ? After.AllocationSize.QuadPart >= 65536 : After.AllocationSize.QuadPart != 0)) {
    fprintf(stderr, "Allocation survived last cleanup or data length changed: readonly=%d alloc=%lld eof=%lld\n",
            ReadOnly, After.AllocationSize.QuadPart, After.EndOfFile.QuadPart);
    return 31;
  }
  if (Nonempty) {
    LARGE_INTEGER Zero = {0};
    char Data[sizeof Payload];
    if (!SetFilePointerEx(Writer, Zero, NULL, FILE_BEGIN) ||
        !ReadFile(Writer, Data, Length, &Count, NULL) || Count != Length || memcmp(Data, Payload, Length))
      return 32;
  }
  if (ReadOnly)
    CloseHandle(Desc.Handle);
  CloseHandle(Writer);
  BOOL Removed = DeleteFileW(Path);
  free(Path);
  return Removed ? 0 : 33;
}

static OVL_QUERY_DIRECTORY RealNamedQuery;
static NTSTATUS NamedQueryFailure;
static BOOLEAN ForceNamedLegacy;

static NTSTATUS NTAPI TestNamedQuery(HANDLE File, HANDLE Event, PVOID Apc, PVOID Context,
    PIO_STATUS_BLOCK Io, PVOID Buffer, ULONG Size, FILE_INFORMATION_CLASS Class,
    BOOLEAN Single, PUNICODE_STRING Name, BOOLEAN Restart) {
  if (ForceNamedLegacy)
    return STATUS_NOT_SUPPORTED;
  if (NamedQueryFailure) {
    NTSTATUS Result = NamedQueryFailure;
    NamedQueryFailure = 0;
    return Result;
  }
  return RealNamedQuery(File, Event, Apc, Context, Io, Buffer, Size, Class, Single, Name, Restart);
}

static int TestNamedLookup(void) {
  OVL_DESC Parent = {0};
  Parent.RelName = L"\\lookup-check";
  PWSTR Upper = StrCat2(g_UpperRoot, L"\\lookup-check\\shared.txt");
  if (!Upper)
    return 20;
  UINT64 Storage[(sizeof(FSP_FSCTL_DIR_INFO) + MAX_PATH * sizeof(WCHAR) + 7) / 8];
  FSP_FSCTL_DIR_INFO *Info = (PVOID)Storage;
  NTSTATUS R = OvlGetDirInfoByName(NULL, &Parent, L"shared.txt", Info);
  if (!NT_SUCCESS(R) || Info->FileInfo.FileSize != 10)
    return 21;

  const DWORD Errors[] = {ERROR_ACCESS_DENIED, ERROR_READ_FAULT,
                          ERROR_FILE_NOT_FOUND, ERROR_PATH_NOT_FOUND};
  RealNamedQuery = g_QueryDirectory;
  g_QueryDirectory = TestNamedQuery;
  NamedQueryFailure = STATUS_NOT_SUPPORTED;
  R = OvlGetDirInfoByName(NULL, &Parent, L"shared.txt", Info);
  if (!NT_SUCCESS(R) || Info->FileInfo.FileSize != 10 || Info->FileInfo.IndexNumber)
    return 22;
  for (BOOL Legacy = FALSE; Legacy <= TRUE; ++Legacy) {
    ForceNamedLegacy = Legacy;
    LookupPath = Legacy ? Upper : NULL;
    for (SIZE_T I = 0; I < ARRAYSIZE(Errors); ++I) {
      LookupError = Errors[I];
      NamedQueryFailure = Legacy ? 0 : W32Err(LookupError);
      R = OvlGetDirInfoByName(NULL, &Parent, L"shared.txt", Info);
      if (MissingPath(LookupError) ? (!NT_SUCCESS(R) || Info->FileInfo.FileSize != 5)
                                   : (R != W32Err(LookupError))) {
        fprintf(stderr, "Unexpected named lookup: legacy=%d error=%lu status=0x%08lX\n",
                Legacy, LookupError, (ULONG)R);
        return 22;
      }
    }
  }
  LookupPath = NULL;
  ForceNamedLegacy = FALSE;
  g_QueryDirectory = RealNamedQuery;
  free(Upper);
  R = OvlGetDirInfoByName(NULL, &Parent, L"absent.txt", Info);
  return R == STATUS_OBJECT_NAME_NOT_FOUND ? 0 : 23;
}

static int TestRenameLookupError(void) {
  static const WCHAR OldName[] = L"\\rename-lookup-src.txt";
  static const WCHAR NewName[] = L"\\rename-lookup-dst.txt";
  OVL_DESC Desc = {0};
  Desc.RelName = StrDup(OldName);
  Desc.UpperPath = StrCat2(g_UpperRoot, OldName);
  Desc.UpperExists = TRUE;
  Desc.LowerAttributes = INVALID_FILE_ATTRIBUTES;
  PWSTR UpperDestination = StrCat2(g_UpperRoot, NewName);
  PWSTR LowerDestination = StrCat2(g_LowerRoot, NewName);
  if (!Desc.RelName || !Desc.UpperPath || !UpperDestination || !LowerDestination)
    return 34;
  PCWSTR Paths[] = {UpperDestination, LowerDestination};
  for (SIZE_T I = 0; I < ARRAYSIZE(Paths); ++I) {
    UnreadableAttributes = Paths[I];
    NTSTATUS R = OvlRename(NULL, &Desc, OldName, NewName, TRUE);
    UnreadableAttributes = NULL;
    if (R != W32Err(ERROR_ACCESS_DENIED) || wcscmp(Desc.RelName, OldName) ||
        GetFileAttributesW(Desc.UpperPath) == INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(UpperDestination) != INVALID_FILE_ATTRIBUTES) {
      fprintf(stderr, "Rename ignored destination lookup error: layer=%zu status=0x%08lX\n",
              I, (ULONG)R);
      return 35;
    }
  }

  Desc.Handle = OpenUnderlying(Desc.UpperPath, FALSE, DELETE | SYNCHRONIZE, 0);
  if (Desc.Handle == INVALID_HANDLE_VALUE)
    return 36;
  NTSTATUS R = OvlRename(NULL, &Desc, OldName, NewName, TRUE);
  CloseHandle(Desc.Handle);
  if (!NT_SUCCESS(R) || wcscmp(Desc.RelName, NewName))
    return 36;
  free(Desc.RelName);
  free(Desc.UpperPath);
  free(Desc.LowerPath);
  free(UpperDestination);
  free(LowerDestination);
  return 0;
}

static int TestRenameLateLowerDirectory(void) {
  static WCHAR Old[] = L"\\rename-late-source", New[] = L"\\rename-late-target";
  PWSTR OldUpper = StrCat2(g_UpperRoot, Old);
  PWSTR NewUpper = StrCat2(g_UpperRoot, New);
  PWSTR NewLower = StrCat2(g_LowerRoot, New);
  FSP_FSCTL_OPEN_FILE_INFO Info = {0};
  PVOID Context = NULL;
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  int Step = 1;
  if (!OldUpper || !NewUpper || !NewLower)
    goto Done;
  DWORD Attr = GetFileAttributesW(NewLower);
  if (Attr == INVALID_FILE_ATTRIBUTES || !(Attr & FILE_ATTRIBUTE_DIRECTORY))
    goto Done;
  R = OvlOpen(NULL, Old, FILE_DIRECTORY_FILE, ProbeAccess | DELETE, &Context, &Info.FileInfo);
  if (!NT_SUCCESS(R) || !Context)
    goto Done;

  Step = 2;
  for (int Replace = 0; Replace <= 1; ++Replace) {
    /* Simulate an absent first observation followed by the real lower directory. */
    MissingAttributesOnce = NewLower;
    R = OvlRename(NULL, Context, Old, New, !!Replace);
    BOOLEAN Hidden;
    if (MissingAttributesOnce || R != (Replace ? STATUS_ACCESS_DENIED : STATUS_OBJECT_NAME_COLLISION) ||
        wcscmp(((OVL_DESC *)Context)->RelName, Old) ||
        GetFileAttributesW(OldUpper) == INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(NewUpper) != INVALID_FILE_ATTRIBUTES ||
        !NT_SUCCESS(QueryWhiteout(Old, &Hidden)) || Hidden ||
        !NT_SUCCESS(QueryWhiteout(New, &Hidden)) || Hidden)
      goto Done;
  }

  Step = 3;
  R = MakeWhiteout(New);
  if (!NT_SUCCESS(R))
    goto Done;
  R = OvlRename(NULL, Context, Old, New, FALSE);
  BOOLEAN Hidden;
  if (!NT_SUCCESS(R) || wcscmp(((OVL_DESC *)Context)->RelName, New) ||
      GetFileAttributesW(OldUpper) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(NewUpper) == INVALID_FILE_ATTRIBUTES ||
      !NT_SUCCESS(QueryWhiteout(New, &Hidden)) || !Hidden)
    goto Done;
  Step = 0;

Done:
  if (Step)
    fprintf(stderr, "Late lower directory rename: step=%d status=%08lX Win32=%lu\n",
            Step, (ULONG)R, GetLastError());
  MissingAttributesOnce = NULL;
  if (Context) OvlClose(NULL, Context);
  free(NewLower);
  free(NewUpper);
  free(OldUpper);
  return Step;
}

static int TestCreateLookupError(void) {
  static const WCHAR Name[] = L"\\create-lookup.txt";
  PWSTR Upper = StrCat2(g_UpperRoot, Name);
  PWSTR Lower = StrCat2(g_LowerRoot, Name);
  if (!Upper || !Lower)
    return 37;

  PCWSTR Paths[] = {Upper, Lower};
  for (SIZE_T I = 0; I < ARRAYSIZE(Paths); ++I) {
    PVOID Context = NULL;
    FSP_FSCTL_OPEN_FILE_INFO Info = {0};
    UnreadableAttributes = Paths[I];
    NTSTATUS R = OvlCreate(NULL, Name, FILE_NON_DIRECTORY_FILE, ProbeAccess,
                          FILE_ATTRIBUTE_NORMAL, NULL, 0, &Context, &Info.FileInfo);
    UnreadableAttributes = NULL;
    if (Context)
      OvlClose(NULL, Context);
    if (R != W32Err(ERROR_ACCESS_DENIED) || Context ||
        GetFileAttributesW(Upper) != INVALID_FILE_ATTRIBUTES) {
      fprintf(stderr, "Create ignored lookup error: layer=%zu status=0x%08lX\n", I, (ULONG)R);
      return 38;
    }
  }

  free(Upper);
  free(Lower);
  return 0;
}

static int TestOpenLookupError(void) {
  static const WCHAR Dir[] = L"\\open-lookup";
  static const WCHAR Child[] = L"\\open-lookup\\new.txt";
  PWSTR Upper = StrCat2(g_UpperRoot, Dir);
  PWSTR Lower = StrCat2(g_LowerRoot, Dir);
  if (!Upper || !Lower)
    return 39;

  PVOID Context = NULL;
  FSP_FSCTL_OPEN_FILE_INFO Info = {0};
  UnreadableAttributes = Lower;
  NTSTATUS R = OvlOpen(NULL, Dir, FILE_DIRECTORY_FILE, ProbeAccess, &Context, &Info.FileInfo);
  UnreadableAttributes = NULL;
  if (Context)
    OvlClose(NULL, Context);
  if (R != W32Err(ERROR_ACCESS_DENIED) || Context) {
    fprintf(stderr, "Open lost the lower attribute error: status=0x%08lX\n", (ULONG)R);
    return 40;
  }

  PCWSTR Paths[] = {Upper, Lower};
  for (SIZE_T I = 0; I < ARRAYSIZE(Paths); ++I) {
    UnreadableAttributes = Paths[I];
    R = EnsureUpperParents(Child);
    UnreadableAttributes = NULL;
    if (R != W32Err(ERROR_ACCESS_DENIED) ||
        GetFileAttributesW(Upper) != INVALID_FILE_ATTRIBUTES) {
      fprintf(stderr, "Parent copy-up ignored a lookup error: layer=%zu status=0x%08lX\n",
              I, (ULONG)R);
      return 41;
    }
  }

  free(Upper);
  free(Lower);
  return 0;
}

static int TestDeletePublication(BOOL Directory, BOOL Link) {
  static WCHAR FileName[] = L"\\delete-publication.txt";
  static WCHAR DirName[] = L"\\delete-publication-dir";
  static WCHAR FileLink[] = L"\\delete-upper-file-link";
  static WCHAR DirLink[] = L"\\delete-upper-dir-link";
  PWSTR Name = Link ? (Directory ? DirLink : FileLink) : (Directory ? DirName : FileName);
  OVL_DESC Desc = {0};
  Desc.RelName = Name;
  Desc.UpperPath = StrCat2(g_UpperRoot, Name);
  Desc.LowerAttributes = GetLowerAttributes(Name, &Desc.LowerPath);
  Desc.UpperExists = TRUE;
  Desc.IsDirectory = Directory;
  Desc.IsLink = Link;
  PWSTR Marker = WhiteoutPathOf(Name);
  if (!Desc.UpperPath || !Desc.LowerPath || !Marker)
    return 42;

  DWORD Attributes = 0;
  if (!Directory) {
    if (!Link && !SetFileAttributesW(Desc.UpperPath, FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM))
      return 42;
    Attributes = GetFileAttributesW(Desc.UpperPath);
    Desc.Handle = OpenUnderlying(Desc.UpperPath, FALSE,
                                 DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                 FILE_OPEN_REPARSE_POINT);
    if (Attributes == INVALID_FILE_ATTRIBUTES || Desc.Handle == INVALID_HANDLE_VALUE)
      return 42;
  }

  BlockedMarker = Marker;
  OvlCleanup(NULL, &Desc, Name, FspCleanupDelete);
  BlockedMarker = NULL;
  if (GetFileAttributesW(Desc.UpperPath) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Marker creation failure removed the upper entry: directory=%d link=%d\n",
            Directory, Link);
    return 43;
  }

  BlockedDelete = Desc.UpperPath;
  ExpectedDeleteMarker = Marker;
  for (int Existing = 0; Existing <= 1; ++Existing) {
    if (Existing && !NT_SUCCESS(MakeWhiteout(Name)))
      return 44;
    SawDeleteMarker = FALSE;
    OvlCleanup(NULL, &Desc, Name, FspCleanupDelete);
    DWORD After = GetFileAttributesW(Desc.UpperPath);
    if (!SawDeleteMarker || After == INVALID_FILE_ATTRIBUTES ||
        (Attributes && After != Attributes) ||
        (GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES) != Existing) {
      fprintf(stderr, "Unexpected marker after a failed backing delete: existing=%d\n", Existing);
      return 45;
    }
  }
  BlockedDelete = NULL;
  ExpectedDeleteMarker = NULL;
  if (!DeleteFileW(Marker))
    return 46;
  OvlCleanup(NULL, &Desc, Name, FspCleanupDelete);
  if (Desc.Handle)
    CloseHandle(Desc.Handle);
  if (GetFileAttributesW(Desc.UpperPath) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Desc.LowerPath) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Marker) == INVALID_FILE_ATTRIBUTES)
    return 47;

  free(Marker);
  free(Desc.UpperPath);
  free(Desc.LowerPath);
  return 0;
}

static BOOL RecoverMovedDeleteStage(PCWSTR Staged) {
  PWSTR Child = StrCat2(Staged, L"\\" WHITEOUT_DIR L"\\child.txt");
  if (!Child)
    return FALSE;
  BOOL Committed = GetFileAttributesW(ExpectedDeleteMarker) != INVALID_FILE_ATTRIBUTES &&
      GetFileAttributesW(Child) != INVALID_FILE_ATTRIBUTES;
  free(Child);
  if (!Committed)
    return FALSE;
  CleanCopyStages();
  return GetFileAttributesW(Staged) == INVALID_FILE_ATTRIBUTES &&
      GetLastError() == ERROR_FILE_NOT_FOUND &&
      GetFileAttributesW(ExpectedDeleteMarker) != INVALID_FILE_ATTRIBUTES;
}

static int TestStagedDirectoryDelete(BOOL Recover) {
  static WCHAR Normal[] = L"\\delete-staged", RecoverName[] = L"\\delete-staged-recovered";
  PWSTR Name = Recover ? RecoverName : Normal;
  PWSTR Child = StrCat2(Name, L"\\child.txt");
  if (!Child)
    return 48;
  OVL_DESC Desc = {0};
  Desc.RelName = Name;
  Desc.UpperPath = StrCat2(g_UpperRoot, Name);
  Desc.LowerAttributes = GetLowerAttributes(Name, &Desc.LowerPath);
  Desc.UpperExists = TRUE;
  Desc.IsDirectory = TRUE;
  PWSTR Marker = WhiteoutPathOf(Name);
  PWSTR ChildMarker = WhiteoutPathOf(Child);
  NTSTATUS ChildStatus = MakeWhiteout(Child);
  free(Child);
  if (!Desc.UpperPath || !Desc.LowerPath || !Marker || !ChildMarker ||
      !NT_SUCCESS(ChildStatus))
    return 48;

  BlockedDelete = Desc.UpperPath;
  ExpectedDeleteMarker = Marker;
  SawDeleteMarker = FALSE;
  OvlCleanup(NULL, &Desc, Name, FspCleanupDelete);
  BlockedDelete = NULL;
  ExpectedDeleteMarker = NULL;
  if (!SawDeleteMarker || GetFileAttributesW(Desc.UpperPath) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Marker) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(ChildMarker) == INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Failed directory removal lost its child marker\n");
    return 49;
  }

  ExpectedDeleteMarker = Marker;
  RecoveredDeleteStage = FALSE;
  RecoverAfterDeleteMove = Recover;
  KeepStagedMarkers = !Recover;
  OvlCleanup(NULL, &Desc, Name, FspCleanupDelete);
  KeepStagedMarkers = RecoverAfterDeleteMove = FALSE;
  ExpectedDeleteMarker = NULL;
  if (Recover && !RecoveredDeleteStage) {
    fprintf(stderr, "Startup cleanup did not finish the already detached directory\n");
    return 50;
  }
  if (GetFileAttributesW(Desc.UpperPath) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Desc.LowerPath) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Marker) == INVALID_FILE_ATTRIBUTES)
    return 50;
  free(Marker);
  free(ChildMarker);
  free(Desc.UpperPath);
  free(Desc.LowerPath);
  return 0;
}

static int TestDeleteUnknownLower(BOOL Directory) {
  static WCHAR FileName[] = L"\\delete-uncertain.txt";
  static WCHAR DirName[] = L"\\delete-uncertain-dir";
  PWSTR Name = Directory ? DirName : FileName;
  PWSTR Lower = StrCat2(g_LowerRoot, Name);
  PWSTR Upper = StrCat2(g_UpperRoot, Name);
  if (!Lower || !Upper)
    return 51;
  FSP_FSCTL_OPEN_FILE_INFO Info = {0};
  PVOID Context = NULL;
  UnreadableAttributes = Lower;
  NTSTATUS R = OvlOpen(NULL, Name, Directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE,
                       ProbeAccess | DELETE, &Context, &Info.FileInfo);
  if (!NT_SUCCESS(R) || !Context)
    return 52;

  NTSTATUS Check = OvlCanDelete(NULL, Context, Name);
  OvlCleanup(NULL, Context, Name, FspCleanupDelete);
  UnreadableAttributes = NULL;
  if (GetFileAttributesW(Upper) == INVALID_FILE_ATTRIBUTES || Check != W32Err(ERROR_ACCESS_DENIED)) {
    fprintf(stderr, "Delete did not preserve indeterminate lower state: directory=%d status=0x%08lX\n",
            Directory, (ULONG)Check);
    return 53;
  }

  Check = OvlCanDelete(NULL, Context, Name);
  if (Check != (Directory ? STATUS_DIRECTORY_NOT_EMPTY : STATUS_SUCCESS))
    return 54;
  OvlCleanup(NULL, Context, Name, FspCleanupDelete);
  OvlClose(NULL, Context);
  BOOLEAN Hidden;
  if ((GetFileAttributesW(Upper) != INVALID_FILE_ATTRIBUTES) != Directory ||
      GetFileAttributesW(Lower) == INVALID_FILE_ATTRIBUTES ||
      !NT_SUCCESS(QueryWhiteout(Name, &Hidden)) || Hidden != !Directory)
    return 55;

  free(Upper);
  free(Lower);
  return 0;
}

static int TestRenameUnknownLower(BOOL Directory) {
  static WCHAR OldFile[] = L"\\rename-uncertain.txt", NewFile[] = L"\\rename-checked.txt";
  static WCHAR OldDir[] = L"\\rename-uncertain-dir", NewDir[] = L"\\rename-checked-dir";
  PWSTR Old = Directory ? OldDir : OldFile;
  PWSTR New = Directory ? NewDir : NewFile;
  PWSTR Lower = StrCat2(g_LowerRoot, Old);
  PWSTR Upper = StrCat2(g_UpperRoot, Old);
  PWSTR Destination = StrCat2(g_UpperRoot, New);
  if (!Lower || !Upper || !Destination)
    return 56;

  FSP_FSCTL_OPEN_FILE_INFO Info = {0};
  PVOID Context = NULL;
  UnreadableAttributes = Lower;
  NTSTATUS R = OvlOpen(NULL, Old, Directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE,
                       ProbeAccess | (Directory ? 0 : DELETE), &Context, &Info.FileInfo);
  if (!NT_SUCCESS(R) || !Context)
    return 57;
  R = OvlRename(NULL, Context, Old, New, FALSE);
  UnreadableAttributes = NULL;
  BOOLEAN Hidden;
  if (R != W32Err(ERROR_ACCESS_DENIED) || GetFileAttributesW(Upper) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Destination) != INVALID_FILE_ATTRIBUTES ||
      !NT_SUCCESS(QueryWhiteout(Old, &Hidden)) || Hidden) {
    fprintf(stderr, "Rename ignored unknown lower source: directory=%d status=0x%08lX\n", Directory, (ULONG)R);
    return 58;
  }

  R = OvlRename(NULL, Context, Old, New, FALSE);
  OvlClose(NULL, Context);
  if (!NT_SUCCESS(R) || !NT_SUCCESS(QueryWhiteout(Old, &Hidden)) || !Hidden ||
      GetFileAttributesW(Upper) != INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(Destination) == INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Rename retry failed: directory=%d status=0x%08lX\n", Directory, (ULONG)R);
    return 59;
  }
  free(Lower);
  free(Upper);
  free(Destination);
  return 0;
}

static int TestReplacementLowerLookup(void) {
  static WCHAR Old[] = L"\\replace-check-src.txt", New[] = L"\\replace-check-dst.txt";
  PWSTR OldUpper = StrCat2(g_UpperRoot, Old);
  PWSTR NewUpper = StrCat2(g_UpperRoot, New);
  PWSTR Lower = StrCat2(g_LowerRoot, New);
  if (!OldUpper || !NewUpper || !Lower)
    return 60;
  FSP_FSCTL_OPEN_FILE_INFO Info = {0};
  PVOID Context = NULL;
  NTSTATUS R = OvlOpen(NULL, Old, FILE_NON_DIRECTORY_FILE, ProbeAccess | DELETE, &Context, &Info.FileInfo);
  if (!NT_SUCCESS(R) || !Context)
    return 61;

  UnreadableAttributes = Lower;
  R = OvlRename(NULL, Context, Old, New, TRUE);
  UnreadableAttributes = NULL;
  OVL_DESC *Desc = Context;
  if (R != W32Err(ERROR_ACCESS_DENIED) || wcscmp(Desc->RelName, Old) ||
      GetFileAttributesW(OldUpper) == INVALID_FILE_ATTRIBUTES ||
      GetFileAttributesW(NewUpper) == INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Rename replaced a destination with unreadable lower metadata: status=0x%08lX\n", (ULONG)R);
    return 62;
  }

  R = OvlRename(NULL, Context, Old, New, TRUE);
  if (!NT_SUCCESS(R) || wcscmp(Desc->RelName, New) ||
      Desc->LowerAttributes == INVALID_FILE_ATTRIBUTES ||
      !Desc->LowerPath || wcscmp(Desc->LowerPath, Lower))
    return 63;
  OvlClose(NULL, Context);
  free(OldUpper);
  free(NewUpper);
  free(Lower);
  return 0;
}
