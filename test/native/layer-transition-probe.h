/* Directory EA and file ID consistency through copy-up and remount. */
static int TestLowerDirectoryEaSizes(PCWSTR Mounted, PCWSTR Lower, PCWSTR Upper, BOOL FirstMount) {
  BOOL Good = TRUE;
  const PCWSTR Names[] = {L"file.bin", L"sub"};
  for (SIZE_T I = 0; I < ARRAYSIZE(Names); ++I) {
    PCWSTR Name = Names[I];
    PWSTR UpperPath = StrCat3(Upper, L"\\", Name);
    PWSTR MountedPath = StrCat3(Mounted, L"\\", Name);
    DWORD LowerSize[2] = {0}, Before[2] = {0}, UpperSize[2] = {0}, After[2] = {0}, Original[2] = {0};
    DWORD CurrentSize = 0;
    BOOL Ok = UpperPath && MountedPath && ReadDirectoryEaPair(Lower, Name, LowerSize);
    if (Ok && FirstMount) {
      BOOL Listed = ReadDirectoryEaPair(Mounted, Name, Before);
      DWORD UpperAttributes = GetFileAttributesW(UpperPath);
      DWORD UpperError = UpperAttributes == INVALID_FILE_ATTRIBUTES ? GetLastError() : 0;
      Ok = Listed && !memcmp(LowerSize, Before, sizeof Before) && MissingPath(UpperError);
      if (!Ok)
        fprintf(stderr, "Lower EA fixture %ls: mounted listed=%d upper attr=%08lX Win32=%lu\n",
                Name, Listed, UpperAttributes, UpperError);
      printf("Lower directory EA %ls: native=%lu/%lu mounted=%lu/%lu\n",
             Name, LowerSize[0], LowerSize[1], Before[0], Before[1]);
      Ok = Ok && SetDirectoryProbeEa(MountedPath);
    }
    /* NTFS bulk enumeration can report the pre-edit size for a just
       copied directory. Use a fresh backing handle as the reference, and
       independently require both mounted query paths to be current. */
    Ok = Ok && ReadEaSizeFromHandle(UpperPath, &CurrentSize) && CurrentSize &&
        ReadDirectoryEaPair(Upper, Name, UpperSize) && UpperSize[1] == CurrentSize &&
        (!FirstMount || CurrentSize != Before[1]) &&
        ReadDirectoryEaPair(Mounted, Name, After) &&
        After[0] == CurrentSize && After[1] == CurrentSize &&
        ReadDirectoryEaPair(Lower, Name, Original) && !memcmp(LowerSize, Original, sizeof Original);
    printf("Copied directory EA %ls: upper handle=%lu bulk/exact=%lu/%lu mounted=%lu/%lu lower=%lu/%lu\n",
           Name, CurrentSize, UpperSize[0], UpperSize[1], After[0], After[1], Original[0], Original[1]);
    Good = Good && Ok;
    free(MountedPath);
    free(UpperPath);
  }
  return Good ? 0 : 239;
}

static BOOL QueryDirectoryId(PCWSTR Root, PCWSTR Name, BOOL Exact, ULONGLONG *Id) {
  HANDLE H = CreateFileW(Root, FILE_LIST_DIRECTORY | SYNCHRONIZE, OVL_SHARE, NULL, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  UINT64 Buffer[1024];
  SIZE_T Bytes = wcslen(Name) * sizeof(WCHAR);
  UNICODE_STRING Filter = {(USHORT)Bytes, (USHORT)(Bytes + sizeof(WCHAR)), (PWSTR)Name};
  IO_STATUS_BLOCK Io = {0};
  BOOL Found = FALSE;
  FILE_INFO_BY_HANDLE_CLASS Class = FileIdBothDirectoryRestartInfo;
  for (;;) {
    if (Exact) {
      NTSTATUS R = g_QueryDirectory(H, NULL, NULL, NULL, &Io, Buffer, sizeof Buffer,
                                   (FILE_INFORMATION_CLASS)37, TRUE, &Filter, TRUE);
      if (!NT_SUCCESS(R) || Io.Information < FIELD_OFFSET(FILE_ID_BOTH_DIR_INFO, FileName) + Bytes)
        break;
    } else if (!GetFileInformationByHandleEx(H, Class, Buffer, sizeof Buffer)) {
      break;
    }
    Class = FileIdBothDirectoryInfo;
    const FILE_ID_BOTH_DIR_INFO *Entry = (PVOID)Buffer;
    for (;;) {
      if (Entry->FileNameLength == Bytes &&
          CompareStringOrdinal(Entry->FileName, (int)(Bytes / sizeof(WCHAR)),
                               Name, (int)(Bytes / sizeof(WCHAR)), TRUE) == CSTR_EQUAL) {
        *Id = Entry->FileId.QuadPart;
        Found = TRUE;
        break;
      }
      if (Exact || !Entry->NextEntryOffset)
        break;
      Entry = (PVOID)((PBYTE)Entry + Entry->NextEntryOffset);
    }
    if (Exact || Found)
      break;
  }
  CloseHandle(H);
  return Found;
}

static BOOL QueryFileId(PCWSTR Root, PCWSTR Name, ULONGLONG *Id) {
  PWSTR Path = StrCat3(Root, L"\\", Name);
  if (!Path)
    return FALSE;
  HANDLE H = CreateFileW(Path, FILE_READ_ATTRIBUTES, OVL_SHARE, NULL, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS, NULL);
  free(Path);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  BOOL Result = ProbeHandleId(H, Id);
  CloseHandle(H);
  return Result;
}

static int TestDirectoryFileIds(PCWSTR Mount, PCWSTR Lower, PCWSTR Upper) {
  const PCWSTR Names[] = {L"ea-new-file", L"ea-new-directory", L"ea-directory-view", L"CaseNeedle.TxT"};
  PWSTR LowerDir = StrCat2(Lower, L"\\ea-directory-view");
  PWSTR MountedDir = StrCat2(Mount, L"\\ea-directory-view");
  if (!LowerDir || !MountedDir) {
    free(MountedDir);
    free(LowerDir);
    return 241;
  }
  BOOL Good = TRUE;
  /* ea-directory-view itself was copied up while installing the earlier fixture. */
  for (SIZE_T I = 0; I < ARRAYSIZE(Names); ++I) {
    PCWSTR Backing = I == 3 ? LowerDir : Upper, Merged = I == 3 ? MountedDir : Mount;
    PCWSTR Name = Names[I];
    ULONGLONG NativeBulk = 0, NativeExact = 0, NativeHandle = 0;
    ULONGLONG Bulk = 0, Exact = 0, Handle = 0;
    BOOL Found = QueryDirectoryId(Backing, Name, FALSE, &NativeBulk) &&
        QueryDirectoryId(Backing, Name, TRUE, &NativeExact) &&
        QueryFileId(Backing, Name, &NativeHandle) &&
        QueryDirectoryId(Merged, Name, FALSE, &Bulk) &&
        QueryDirectoryId(Merged, Name, TRUE, &Exact) &&
        QueryFileId(Merged, Name, &Handle);
    printf("File ID %ls (bulk/exact/handle): native=%llx/%llx/%llx mounted=%llx/%llx/%llx\n",
           Name, NativeBulk, NativeExact, NativeHandle, Bulk, Exact, Handle);
    Good = Good && Found && NativeHandle && NativeBulk == NativeHandle &&
        NativeExact == NativeHandle && Bulk == NativeHandle && Exact == NativeHandle &&
        Handle == NativeHandle;
  }
  free(MountedDir);
  free(LowerDir);
  return Good ? 0 : 241;
}

static int TestFileIdsAfterCopy(PCWSTR Mount, PCWSTR Lower, PCWSTR Upper, BOOL First) {
  static const WCHAR Name[] = L"id-copy-live.txt";
  PWSTR Path = StrCat3(Mount, L"\\", Name);
  HANDLE Old = INVALID_HANDLE_VALUE, Writer = INVALID_HANDLE_VALUE;
  ULONGLONG LowerId = 0, OldId = 0, UpperId = 0, OldAfter = 0, WriterId = 0;
  ULONGLONG Exact = 0, Bulk = 0, Fresh = 0;
  BOOL LiveIdsMatch = TRUE;
  int Step = 1;
  if (!Path || !QueryFileId(Lower, Name, &LowerId))
    goto Done;
  if (First) {
    Old = OpenPosixProbeFile(Path, GENERIC_READ, OPEN_EXISTING);
    if (!ReadPosixProbeByte(Old, 'l') || !ProbeHandleId(Old, &OldId) || OldId != LowerId)
      goto Done;
    Step = 2;
    Writer = OpenPosixProbeFile(Path, GENERIC_READ | GENERIC_WRITE, OPEN_EXISTING);
    if (!WritePosixProbeByte(Writer, 'u') || !ReadPosixProbeByte(Writer, 'u') ||
        !ReadPosixProbeByte(Old, 'l') || !QueryFileId(Upper, Name, &UpperId) ||
        !ProbeHandleId(Writer, &WriterId) || !ProbeHandleId(Old, &OldAfter))
      goto Done;
    printf("Copy-up with open handles: lower=%llx upper=%llx old=%llx writer=%llx\n",
           LowerId, UpperId, OldAfter, WriterId);
    /* WinFsp can reuse the live name's file node and thus its lower ID.
       Still require distinct backing data and validate both directory queries. */
    LiveIdsMatch = OldAfter == LowerId && (WriterId == LowerId || WriterId == UpperId);
    if (!QueryDirectoryId(Mount, Name, TRUE, &Exact) ||
        !QueryDirectoryId(Mount, Name, FALSE, &Bulk) || UpperId != Exact || UpperId != Bulk)
      goto Done;
    printf("Copy-up directory IDs with handles held: bulk/exact=%llx/%llx\n", Bulk, Exact);
    CloseHandle(Writer);
    CloseHandle(Old);
    Writer = Old = INVALID_HANDLE_VALUE;
  }
  Step = 3;
  if (!QueryFileId(Upper, Name, &UpperId) || !QueryFileId(Mount, Name, &Fresh) ||
      !QueryDirectoryId(Mount, Name, TRUE, &Exact) ||
      !QueryDirectoryId(Mount, Name, FALSE, &Bulk) || !PosixPathIs(Path, 'u'))
    goto Done;
  printf("Copy-up after reopening: native upper=%llx mounted bulk/exact/handle=%llx/%llx/%llx\n",
         UpperId, Bulk, Exact, Fresh);
  if (LiveIdsMatch && UpperId == Bulk && UpperId == Exact && UpperId == Fresh)
    Step = 0;
Done:
  if (Writer != INVALID_HANDLE_VALUE)
    CloseHandle(Writer);
  if (Old != INVALID_HANDLE_VALUE)
    CloseHandle(Old);
  if (Step)
    fprintf(stderr, "Copy-up ID probe failed at step %d\n", Step);
  free(Path);
  return Step ? 242 : 0;
}
