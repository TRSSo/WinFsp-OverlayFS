/* Native timestamps, directory listing allocation, EA size and case probes. */
static int TestChangeTime(PCWSTR Mounted, PCWSTR Backing, PCWSTR Native, BOOL CheckOnly) {
  DWORD Access = FILE_READ_ATTRIBUTES | (CheckOnly ? 0 : FILE_WRITE_ATTRIBUTES);
  HANDLE B = CreateFileW(Backing, Access, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  HANDLE M = INVALID_HANDLE_VALUE, N = INVALID_HANDLE_VALUE;
  FILE_BASIC_INFO b, m, n, Set = {0};
  BOOL Initial = TRUE, Metadata = TRUE;
  int Result = 235;
  if (B == INVALID_HANDLE_VALUE)
    goto done;
  if (!CheckOnly) {
    N = CreateFileW(Native, Access, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
    Set.LastWriteTime.QuadPart = TEST_LAST_WRITE;
    Set.ChangeTime.QuadPart = TEST_FIRST_CHANGE;
    if (N == INVALID_HANDLE_VALUE ||
        !SetFileInformationByHandle(N, FileBasicInfo, &Set, sizeof Set) ||
        !SetFileInformationByHandle(B, FileBasicInfo, &Set, sizeof Set) ||
        !ReadBasic(N, &n) || n.ChangeTime.QuadPart != TEST_FIRST_CHANGE)
      goto done;
    /* NTFS can suppress automatic timestamp updates on the handle that
       explicitly set the timestamp. Match the fresh mounted handle. */
    CloseHandle(N);
    N = CreateFileW(Native, Access, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
    if (N == INVALID_HANDLE_VALUE)
      goto done;
  }
  M = CreateFileW(Mounted, Access, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (M == INVALID_HANDLE_VALUE || !ReadBasic(M, &m) || !ReadBasic(B, &b))
    goto done;

  if (!CheckOnly) {
    Initial = m.ChangeTime.QuadPart == b.ChangeTime.QuadPart &&
        b.ChangeTime.QuadPart == TEST_FIRST_CHANGE &&
        m.LastWriteTime.QuadPart == TEST_LAST_WRITE;
    printf("ChangeTime initial native=%lld backing=%lld mounted=%lld\n",
           n.ChangeTime.QuadPart, b.ChangeTime.QuadPart, m.ChangeTime.QuadPart);

    memset(&Set, 0, sizeof Set);
    Set.FileAttributes = FILE_ATTRIBUTE_HIDDEN;
    if (!SetFileInformationByHandle(N, FileBasicInfo, &Set, sizeof Set) ||
        !SetFileInformationByHandle(M, FileBasicInfo, &Set, sizeof Set) ||
        !ReadBasic(N, &n) || !ReadBasic(M, &m) || !ReadBasic(B, &b))
      goto done;
    printf("ChangeTime after attributes native=%lld backing=%lld mounted=%lld\n",
           n.ChangeTime.QuadPart, b.ChangeTime.QuadPart, m.ChangeTime.QuadPart);
    Metadata = (n.ChangeTime.QuadPart != TEST_FIRST_CHANGE) ==
               (b.ChangeTime.QuadPart != TEST_FIRST_CHANGE) &&
        m.ChangeTime.QuadPart == b.ChangeTime.QuadPart &&
        m.FileAttributes == n.FileAttributes && m.LastWriteTime.QuadPart == TEST_LAST_WRITE;

    memset(&Set, 0, sizeof Set);
    Set.ChangeTime.QuadPart = TEST_FINAL_CHANGE;
    if (!SetFileInformationByHandle(N, FileBasicInfo, &Set, sizeof Set) ||
        !SetFileInformationByHandle(M, FileBasicInfo, &Set, sizeof Set) ||
        !ReadBasic(N, &n) || n.ChangeTime.QuadPart != TEST_FINAL_CHANGE ||
        !ReadBasic(M, &m) || !ReadBasic(B, &b))
      goto done;
  }
  printf("ChangeTime final backing=%lld mounted=%lld last-write=%lld\n",
         b.ChangeTime.QuadPart, m.ChangeTime.QuadPart, m.LastWriteTime.QuadPart);
  if (Initial && Metadata &&
      b.ChangeTime.QuadPart == TEST_FINAL_CHANGE && m.ChangeTime.QuadPart == TEST_FINAL_CHANGE &&
      b.LastWriteTime.QuadPart == TEST_LAST_WRITE && m.LastWriteTime.QuadPart == TEST_LAST_WRITE)
    Result = 0;

done:
  if (Result)
    fprintf(stderr, "ChangeTime comparison failed: %lu\n", GetLastError());
  if (M != INVALID_HANDLE_VALUE)
    CloseHandle(M);
  if (N != INVALID_HANDLE_VALUE)
    CloseHandle(N);
  if (B != INVALID_HANDLE_VALUE)
    CloseHandle(B);
  return Result;
}

static BOOL DirectoryRecord(PCWSTR Path, PCWSTR Name, PLONGLONG Time, PLONGLONG Allocation, PDWORD EaSize) {
  HANDLE H = CreateFileW(Path, FILE_LIST_DIRECTORY, OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  BYTE Buffer[8192];
  SIZE_T NameBytes = wcslen(Name) * sizeof(WCHAR);
  BOOL Found = FALSE;
  FILE_INFO_BY_HANDLE_CLASS Class = FileFullDirectoryRestartInfo;
  while (!Found && GetFileInformationByHandleEx(H, Class, Buffer, sizeof Buffer)) {
    Class = FileFullDirectoryInfo;
    FILE_FULL_DIR_INFO *Entry = (PVOID)Buffer;
    for (;;) {
      if (Entry->FileNameLength == NameBytes && !memcmp(Entry->FileName, Name, NameBytes)) {
        if (Time)
          *Time = Entry->ChangeTime.QuadPart;
        if (Allocation)
          *Allocation = Entry->AllocationSize.QuadPart;
        if (EaSize)
          *EaSize = Entry->EaSize;
        Found = TRUE;
        break;
      }
      if (!Entry->NextEntryOffset)
        break;
      Entry = (PVOID)((PBYTE)Entry + Entry->NextEntryOffset);
    }
  }
  CloseHandle(H);
  return Found;
}

static BOOL ExactDirectoryRecordEx(PCWSTR Path, PCWSTR Name, PLONGLONG Time,
                                   PLONGLONG Allocation, PDWORD EaSize, PWSTR ReturnedName) {
  HANDLE H = CreateFileW(Path, FILE_LIST_DIRECTORY, OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  SIZE_T Length = wcslen(Name) * sizeof(WCHAR);
  UNICODE_STRING Exact = {(USHORT)Length, (USHORT)(Length + sizeof(WCHAR)), (PWSTR)Name};
  IO_STATUS_BLOCK Io = {0};
  UINT64 Buffer[128];
  NTSTATUS R = g_QueryDirectory(H, NULL, NULL, NULL, &Io, Buffer, sizeof Buffer,
                               (FILE_INFORMATION_CLASS)2, TRUE, &Exact, TRUE);
  CloseHandle(H);
  const FILE_FULL_DIR_INFO *Entry = (PVOID)Buffer;
  /* These probes compare metadata through case-insensitive mounts;
     exact queries can return a different spelling of the same name. */
  if (!NT_SUCCESS(R) || Io.Information < FIELD_OFFSET(FILE_FULL_DIR_INFO, FileName) + Length ||
      Entry->FileNameLength != Length ||
      CompareStringOrdinal(Entry->FileName, (int)(Length / sizeof(WCHAR)),
                           Name, (int)(Length / sizeof(WCHAR)), TRUE) != CSTR_EQUAL) {
    if (EaSize)
      fprintf(stderr, "Exact directory EA %ls [%ls]: status=%08lX bytes=%llu\n",
              Path, Name, (ULONG)R, (unsigned long long)Io.Information);
    return FALSE;
  }
  if (Time)
    *Time = Entry->ChangeTime.QuadPart;
  if (Allocation)
    *Allocation = Entry->AllocationSize.QuadPart;
  if (EaSize)
    *EaSize = Entry->EaSize;
  if (ReturnedName) {
    memcpy(ReturnedName, Entry->FileName, Length);
    ReturnedName[Length / sizeof(WCHAR)] = 0;
  }
  return TRUE;
}

static BOOL ExactDirectoryRecord(PCWSTR Path, PCWSTR Name, PLONGLONG Time,
                                 PLONGLONG Allocation, PDWORD EaSize) {
  return ExactDirectoryRecordEx(Path, Name, Time, Allocation, EaSize, NULL);
}

static int TestDirectoryNameCasing(PCWSTR Mounted, PCWSTR Backing) {
  static PCWSTR Inputs[] = {L"CaseNeedle.TxT", L"caseneedle.txt", L"CASENEEDLE.TXT"};
  WCHAR NativeUpper[MAX_PATH] = L"";
  BOOL Good = DirectoryRecord(Backing, Inputs[0], NULL, NULL, NULL) &&
      DirectoryRecord(Mounted, Inputs[0], NULL, NULL, NULL) &&
      ExactDirectoryRecordEx(Backing, Inputs[2], NULL, NULL, NULL, NativeUpper);
  for (SIZE_T I = 0; I < ARRAYSIZE(Inputs); ++I) {
    WCHAR Native[MAX_PATH] = L"", Overlay[MAX_PATH] = L"";
    BOOL Found = ExactDirectoryRecordEx(Backing, Inputs[I], NULL, NULL, NULL, Native) &&
        ExactDirectoryRecordEx(Mounted, Inputs[I], NULL, NULL, NULL, Overlay);
    printf("Directory name query: input=%ls native=%ls mounted=%ls bulk=%ls\n",
           Inputs[I], Native, Overlay, Inputs[0]);
    /* WinFsp upcases exact requests before sending them to OverlayFS.
       Honor a canonical name where the backing filesystem supplies one;
       an input echo from FUSE must not break the original spelling in bulk. */
    Good = Good && Found && (!wcscmp(Overlay, Inputs[0]) ||
                            (!wcscmp(NativeUpper, Inputs[2]) && !wcscmp(Overlay, NativeUpper)));
  }
  return Good ? 0 : 240;
}

static int TestExactChangeTime(PCWSTR Mounted, PCWSTR Upper) {
  static const WCHAR Name[] = L"change-time-upper-only.txt";
  LONGLONG Native = 0, Overlay = 0;
  BOOL Found = ExactDirectoryRecord(Upper, Name, &Native, NULL, NULL) &&
      ExactDirectoryRecord(Mounted, Name, &Overlay, NULL, NULL);
  printf("Exact-name ChangeTime native=%lld mounted=%lld\n", Native, Overlay);
  return Found && Native == TEST_FINAL_CHANGE && Overlay == Native ? 0 : 237;
}

static int TestEnumeratedChangeTime(PCWSTR Mounted, PCWSTR Upper) {
  static const WCHAR Name[] = L"change-time-upper-only.txt";
  LONGLONG Native = 0, Overlay = 0;
  BOOL Found = DirectoryRecord(Upper, Name, &Native, NULL, NULL) &&
      DirectoryRecord(Mounted, Name, &Overlay, NULL, NULL);
  printf("Directory ChangeTime native=%lld mounted=%lld\n", Native, Overlay);
  return Found && Native == TEST_FINAL_CHANGE && Overlay == Native ? 0 : 236;
}

static BOOL TestDirectoryAllocation(PCWSTR Mounted, PCWSTR Upper, LONGLONG Expected) {
  static const WCHAR Name[] = L"preallocate-probe.bin";
  /* Query while the creator still holds the reservation, before NTFS can trim it. */
  LONGLONG NativeBulk = 0, NativeExact = 0, MountedBulk = 0, MountedExact = 0;
  BOOL Listed = DirectoryRecord(Upper, Name, NULL, &NativeBulk, NULL) &&
      ExactDirectoryRecord(Upper, Name, NULL, &NativeExact, NULL) &&
      DirectoryRecord(Mounted, Name, NULL, &MountedBulk, NULL) &&
      ExactDirectoryRecord(Mounted, Name, NULL, &MountedExact, NULL);
  printf("Directory allocation: handle=%lld native=%lld/%lld mounted=%lld/%lld\n",
         Expected, NativeBulk, NativeExact, MountedBulk, MountedExact);
  return Listed && Expected >= 65536 && NativeBulk == Expected && NativeExact == NativeBulk &&
      MountedBulk == NativeBulk && MountedExact == NativeExact;
}

static int TestDirectoryEaSizes(PCWSTR Mounted, PCWSTR Upper) {
  static PCWSTR Names[] = {L"ea-new-file", L"ea-new-directory", L"change-time-upper-only.txt"};
  BOOL Same = TRUE;
  for (SIZE_T I = 0; I < ARRAYSIZE(Names); ++I) {
    DWORD NativeBulk = 0, NativeExact = 0, MountedBulk = 0, MountedExact = 0;
    PCWSTR Name = Names[I];
    BOOL Found = DirectoryRecord(Upper, Name, NULL, NULL, &NativeBulk) &&
        ExactDirectoryRecord(Upper, Name, NULL, NULL, &NativeExact) &&
        DirectoryRecord(Mounted, Name, NULL, NULL, &MountedBulk) &&
        ExactDirectoryRecord(Mounted, Name, NULL, NULL, &MountedExact);
    printf("Directory EA %ls: native=%lu/%lu mounted=%lu/%lu\n",
           Name, NativeBulk, NativeExact, MountedBulk, MountedExact);
    if (!Found || (I < 2 ? (!NativeBulk || !NativeExact) : NativeBulk || NativeExact) ||
        MountedBulk != NativeBulk || MountedExact != NativeExact)
      Same = FALSE;
  }
  return Same ? 0 : 238;
}

/* Seed the sparse file directly on NTFS: this does not require OverlayFS
   to implement FSCTL_SET_SPARSE. Compare the same native query on both handles. */
static int TestSparseAllocation(PCWSTR Mounted, PCWSTR Upper, BOOL Seed) {
  HANDLE Backing = INVALID_HANDLE_VALUE, Overlay = INVALID_HANDLE_VALUE;
  PWSTR NativePath = StrCat2(Upper, L"\\allocation-sparse.bin");
  PWSTR MountedPath = StrCat2(Mounted, L"\\allocation-sparse.bin");
  const LONGLONG Size = 4 * 1024 * 1024;
  FILE_STANDARD_INFO A = {0}, B = {0};
  DWORD Bytes, Error = ERROR_SUCCESS;
  int Result = 231;
  if (!NativePath || !MountedPath)
    goto Done;
  Backing = CreateFileW(NativePath, Seed ? GENERIC_READ | GENERIC_WRITE : FILE_READ_ATTRIBUTES,
                        OVL_SHARE, NULL, Seed ? CREATE_NEW : OPEN_EXISTING, 0, NULL);
  if (Backing == INVALID_HANDLE_VALUE)
    goto Fail;
  if (Seed) {
    LARGE_INTEGER End;
    End.QuadPart = Size;
    if (!DeviceIoControl(Backing, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &Bytes, NULL) ||
        !SetFilePointerEx(Backing, End, NULL, FILE_BEGIN) || !SetEndOfFile(Backing))
      goto Fail;
    CloseHandle(Backing);
    Backing = CreateFileW(NativePath, FILE_READ_ATTRIBUTES, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  }
  if (Backing == INVALID_HANDLE_VALUE ||
      !GetFileInformationByHandleEx(Backing, FileStandardInfo, &A, sizeof A))
    goto Fail;
  Overlay = CreateFileW(MountedPath, FILE_READ_ATTRIBUTES, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (Overlay == INVALID_HANDLE_VALUE ||
      !GetFileInformationByHandleEx(Overlay, FileStandardInfo, &B, sizeof B))
    goto Fail;
  printf("Sparse allocation: native=%lld/%lld mounted=%lld/%lld\n",
         A.AllocationSize.QuadPart, A.EndOfFile.QuadPart,
         B.AllocationSize.QuadPart, B.EndOfFile.QuadPart);
  LONGLONG NativeBulk = -1, NativeExact = -1, MountedBulk = -1, MountedExact = -1;
  PCWSTR Name = L"allocation-sparse.bin";
  BOOL Listed = DirectoryRecord(Upper, Name, NULL, &NativeBulk, NULL) &&
      ExactDirectoryRecord(Upper, Name, NULL, &NativeExact, NULL) &&
      DirectoryRecord(Mounted, Name, NULL, &MountedBulk, NULL) &&
      ExactDirectoryRecord(Mounted, Name, NULL, &MountedExact, NULL);
  printf("Sparse directory allocation: native=%lld/%lld mounted=%lld/%lld\n",
         NativeBulk, NativeExact, MountedBulk, MountedExact);
  /* WinFsp normalizes handle allocation to at least EOF in its file node.
     Directory responses are separate and can expose the native result. */
  if (Listed && NativeBulk >= 0 && NativeExact >= 0 &&
      MountedBulk == NativeBulk && MountedExact == NativeExact &&
      A.EndOfFile.QuadPart == Size && B.EndOfFile.QuadPart == Size)
    Result = 0;
  goto Done;
Fail:
  Error = GetLastError();
  fprintf(stderr, "Sparse allocation probe: Win32 error=%lu\n", Error);
Done:
  if (Overlay != INVALID_HANDLE_VALUE)
    CloseHandle(Overlay);
  if (Backing != INVALID_HANDLE_VALUE)
    CloseHandle(Backing);
  free(MountedPath);
  free(NativePath);
  return Result;
}
