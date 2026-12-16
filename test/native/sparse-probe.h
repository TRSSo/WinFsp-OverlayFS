/* 70 separated extents exceed the production query batch size (64). */
#define SPARSE_TEST_EXTENTS 70
#define SPARSE_TEST_STEP (256 * 1024)
#define SPARSE_TEST_SIZE ((SPARSE_TEST_EXTENTS + 3LL) * SPARSE_TEST_STEP)

static BOOL SparseProbeByte(HANDLE File, LONGLONG Offset, BOOL Write, BYTE Value) {
  LARGE_INTEGER Position;
  Position.QuadPart = Offset;
  DWORD Count;
  BYTE Actual;
  return SetFilePointerEx(File, Position, NULL, FILE_BEGIN) &&
      (Write ? WriteFile(File, &Value, 1, &Count, NULL) :
               ReadFile(File, &Actual, 1, &Count, NULL) && Actual == Value) &&
      Count == 1;
}

static BOOL SparseProbeNativeRanges(HANDLE File) {
  FILE_ALLOCATED_RANGE_BUFFER Query = {0}, Ranges[64];
  Query.Length.QuadPart = SPARSE_TEST_SIZE;
  DWORD Bytes = 0;
  BOOL Ok = DeviceIoControl(File, FSCTL_QUERY_ALLOCATED_RANGES, &Query, sizeof Query,
                             Ranges, sizeof Ranges, &Bytes, NULL);
  DWORD Error = Ok ? 0 : GetLastError();
  printf("Native sparse range probe: error=%lu bytes=%lu\n", Error, Bytes);
  return !Ok && Bytes == sizeof Ranges && Error == ERROR_MORE_DATA;
}

static BOOL SparseProbeContents(HANDLE File, BOOL HasExtents, BOOL Modified) {
  LARGE_INTEGER Size;
  if (!GetFileSizeEx(File, &Size) || Size.QuadPart != SPARSE_TEST_SIZE ||
      !SparseProbeByte(File, SPARSE_TEST_SIZE - 1, FALSE, 0))
    return FALSE;
  for (int I = 0; I < SPARSE_TEST_EXTENTS; ++I) {
    LONGLONG Offset = (I + 1LL) * SPARSE_TEST_STEP;
    BYTE Expected = HasExtents ? (BYTE)(I + 1) : 0;
    if (!SparseProbeByte(File, Offset, FALSE, I == 0 && Modified ? 0xA5 : Expected) ||
        !SparseProbeByte(File, Offset + SPARSE_TEST_STEP / 2, FALSE, 0))
      return FALSE;
  }
  return TRUE;
}

static BOOL SparseProbeLayout(HANDLE Source, HANDLE Upper, BOOL HasExtents) {
  FILE_ALLOCATED_RANGE_BUFFER Query = {0}, A[128], B[128];
  Query.Length.QuadPart = SPARSE_TEST_SIZE;
  DWORD LowerBytes = 0, UpperBytes = 0;
  if (!DeviceIoControl(Source, FSCTL_QUERY_ALLOCATED_RANGES, &Query, sizeof Query,
                       A, sizeof A, &LowerBytes, NULL) ||
      !DeviceIoControl(Upper, FSCTL_QUERY_ALLOCATED_RANGES, &Query, sizeof Query,
                       B, sizeof B, &UpperBytes, NULL) ||
      LowerBytes > sizeof A || LowerBytes % sizeof A[0] || LowerBytes != UpperBytes)
    return FALSE;
  LONGLONG Bytes = 0;
  for (DWORD I = 0; I < LowerBytes / sizeof A[0]; ++I) {
    if (A[I].FileOffset.QuadPart != B[I].FileOffset.QuadPart ||
        A[I].Length.QuadPart != B[I].Length.QuadPart)
      return FALSE;
    Bytes += A[I].Length.QuadPart;
  }
  printf("Sparse copy-up layout: %lu matching ranges, %lld allocated-range bytes, EOF=%lld\n",
         LowerBytes / (DWORD)sizeof A[0], Bytes, SPARSE_TEST_SIZE);
  return HasExtents ? LowerBytes >= SPARSE_TEST_EXTENTS * sizeof A[0] &&
                      Bytes > 0 && Bytes < SPARSE_TEST_SIZE : !LowerBytes;
}

/* Compare the stream inventory independently from handle FileStandardInfo,
   which WinFsp may normalize to at least EOF. */
static BOOL SparseProbeStreamAllocation(PCWSTR Path, DWORD Flags, LONGLONG *Allocation) {
  HANDLE File = CreateFileW(Path, FILE_READ_ATTRIBUTES, OVL_SHARE, NULL,
                            OPEN_EXISTING, Flags, NULL);
  if (File == INVALID_HANDLE_VALUE)
    return FALSE;
  UINT64 Buffer[128];
  BOOL Ok = GetFileInformationByHandleEx(File, FileStreamInfo, Buffer, sizeof Buffer);
  CloseHandle(File);
  if (!Ok)
    return FALSE;
  static const WCHAR Target[] = L":payload:$DATA";
  for (DWORD Offset = 0; Offset <= sizeof Buffer - sizeof(FILE_STREAM_INFO);) {
    const FILE_STREAM_INFO *Entry = (const void *)((const BYTE *)Buffer + Offset);
    if (Entry->StreamNameLength == sizeof Target - sizeof(WCHAR) &&
        FIELD_OFFSET(FILE_STREAM_INFO, StreamName) + Entry->StreamNameLength <= sizeof Buffer - Offset &&
        !memcmp(Entry->StreamName, Target, sizeof Target - sizeof(WCHAR))) {
      *Allocation = Entry->StreamAllocationSize.QuadPart;
      return Entry->StreamSize.QuadPart == SPARSE_TEST_SIZE && *Allocation >= 0;
    }
    if (Entry->NextEntryOffset < FIELD_OFFSET(FILE_STREAM_INFO, StreamName) ||
        Entry->NextEntryOffset > sizeof Buffer - Offset)
      break;
    Offset += Entry->NextEntryOffset;
  }
  return FALSE;
}

static BOOL SparseProbeCompareStreamAllocation(PCWSTR Backing, PCWSTR Mount, DWORD Flags, BOOL Dense) {
  LONGLONG BackingBytes = -1, MountedBytes = -1;
  BOOL Ok = SparseProbeStreamAllocation(Backing, Flags, &BackingBytes) &&
      SparseProbeStreamAllocation(Mount, Flags, &MountedBytes);
  printf("Sparse ADS stream inventory: native=%lld mounted=%lld EOF=%lld\n",
         BackingBytes, MountedBytes, SPARSE_TEST_SIZE);
  return Ok && BackingBytes == MountedBytes &&
      (Dense ? BackingBytes >= SPARSE_TEST_SIZE : BackingBytes < SPARSE_TEST_SIZE);
}

static BOOL SparseProbePlainMain(PCWSTR Path, BOOL Seed) {
  HANDLE File = CreateFileW(Path, Seed ? GENERIC_WRITE : GENERIC_READ, OVL_SHARE, NULL,
                            Seed ? CREATE_NEW : OPEN_EXISTING, 0, NULL);
  if (File == INVALID_HANDLE_VALUE)
    return FALSE;
  LARGE_INTEGER Size;
  BY_HANDLE_FILE_INFORMATION Info;
  BOOL Ok = SparseProbeByte(File, 0, Seed, 'm') && GetFileSizeEx(File, &Size) &&
      Size.QuadPart == 1 && GetFileInformationByHandle(File, &Info) &&
      !(Info.dwFileAttributes & FILE_ATTRIBUTE_SPARSE_FILE);
  CloseHandle(File);
  return Ok;
}

static int TestSparseCopyOne(PCWSTR Mounted, PCWSTR Lower, PCWSTR Upper,
                             BOOL Write, BOOL Seed, BOOL Dense, BOOL HasExtents, BOOL Named, BOOL Directory) {
  PCWSTR Leaf = Directory ? L"\\sparse-copy-dir" : Named ? L"\\sparse-copy-ads.bin" :
      HasExtents ? L"\\sparse-copy-ranges.bin" : L"\\sparse-copy-empty.bin";
  PCWSTR UpperLeaf = Directory && !Write ? L"\\sparse-copy-dir-moved" : Leaf;
  DWORD Flags = Directory ? FILE_FLAG_BACKUP_SEMANTICS : 0;
  PWSTR LowerEntry = StrCat2(Lower, Leaf), UpperEntry = StrCat2(Upper, UpperLeaf);
  PWSTR MountedEntry = Named ? StrCat2(Mounted, UpperLeaf) : NULL;
  PWSTR L = StrCat3(Lower, Leaf, Named ? L":payload" : L"");
  PWSTR U = StrCat3(Upper, UpperLeaf, Named ? L":payload" : L"");
  PWSTR M = StrCat3(Mounted, UpperLeaf, Named ? L":payload" : L"");
  HANDLE Source = INVALID_HANDLE_VALUE, Writer = INVALID_HANDLE_VALUE, Copy = INVALID_HANDLE_VALUE;
  FILE_END_OF_FILE_INFO End = {0};
  BY_HANDLE_FILE_INFORMATION Attributes;
  int Step = 1;
  if (!L || !U || !M || !LowerEntry || !UpperEntry || (Named && !MountedEntry) ||
      (Named && !Directory && Seed && !SparseProbePlainMain(LowerEntry, TRUE)))
    goto Done;
  Source = CreateFileW(L, Seed ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ,
                       OVL_SHARE, NULL, Seed ? CREATE_NEW : OPEN_EXISTING, Flags, NULL);
  if (Source == INVALID_HANDLE_VALUE)
    goto Done;
  if (Seed) {
    DWORD Bytes;
    End.EndOfFile.QuadPart = SPARSE_TEST_SIZE;
    if (!DeviceIoControl(Source, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &Bytes, NULL) ||
        !SetFileInformationByHandle(Source, FileEndOfFileInfo, &End, sizeof End))
      goto Done;
    for (int I = 0; HasExtents && I < SPARSE_TEST_EXTENTS; ++I)
      if (!SparseProbeByte(Source, (I + 1LL) * SPARSE_TEST_STEP, TRUE, (BYTE)(I + 1)))
        goto Done;
    CloseHandle(Source);
    Source = CreateFileW(L, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, Flags, NULL);
  }

  if (Source == INVALID_HANDLE_VALUE)
    goto Done;
  if (Write) {
    if (Named && !SparseProbeCompareStreamAllocation(LowerEntry, MountedEntry, Flags, FALSE))
      goto Done;
    DWORD UpperAttr = GetFileAttributesW(UpperEntry);
    if (UpperAttr != INVALID_FILE_ATTRIBUTES || !MissingPath(GetLastError()) ||
        (HasExtents && !SparseProbeNativeRanges(Source)))
      goto Done;
  }
  Step = 2;
  Writer = CreateFileW(M, Write ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ,
                       OVL_SHARE, NULL, OPEN_EXISTING, Flags, NULL);
  if (Writer == INVALID_HANDLE_VALUE || !SparseProbeContents(Writer, HasExtents, !Write && HasExtents) ||
      (Write && HasExtents && !SparseProbeByte(Writer, SPARSE_TEST_STEP, TRUE, 0xA5)))
    goto Done;
  CloseHandle(Writer);
  Writer = INVALID_HANDLE_VALUE;

  Step = 3;
  Copy = CreateFileW(U, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, Flags, NULL);
  if (Copy == INVALID_HANDLE_VALUE ||
      (Named && !Directory && (!SparseProbePlainMain(LowerEntry, FALSE) || !SparseProbePlainMain(UpperEntry, FALSE))) ||
      !SparseProbeContents(Copy, HasExtents, HasExtents) ||
      !SparseProbeContents(Source, HasExtents, FALSE) ||
      !GetFileInformationByHandle(Copy, &Attributes) ||
      (Named && !SparseProbeCompareStreamAllocation(UpperEntry, MountedEntry, Flags, Dense)))
    goto Done;
  if (Dense) {
    FILE_STANDARD_INFO Info;
    if (!(Attributes.dwFileAttributes & FILE_ATTRIBUTE_SPARSE_FILE) &&
        GetFileInformationByHandleEx(Copy, FileStandardInfo, &Info, sizeof Info) &&
        Info.AllocationSize.QuadPart >= SPARSE_TEST_SIZE) {
      printf("Dense sparse-copy fallback %ls%ls: allocation=%lld EOF=%lld\n",
             Leaf, Named ? L":payload" : L"", Info.AllocationSize.QuadPart, Info.EndOfFile.QuadPart);
      Step = 0;
    }
  } else if ((Attributes.dwFileAttributes & FILE_ATTRIBUTE_SPARSE_FILE) &&
             SparseProbeLayout(Source, Copy, HasExtents)) {
    Step = 0;
  }
Done:
  if (Step)
    fprintf(stderr, "Sparse copy-up %ls: step=%d Win32=%lu\n", Leaf, Step, GetLastError());
  if (Copy != INVALID_HANDLE_VALUE) CloseHandle(Copy);
  if (Writer != INVALID_HANDLE_VALUE) CloseHandle(Writer);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  free(M);
  free(U);
  free(L);
  free(MountedEntry);
  free(UpperEntry);
  free(LowerEntry);
  return Step;
}

static int TestSparseCopyUp(PCWSTR Mounted, PCWSTR Lower, PCWSTR Upper, PCWSTR Phase) {
  BOOL Dense = !wcsncmp(Phase, L"dense-", 6);
  BOOL CompressedUpper = !wcsncmp(Phase, L"compressed-", 11);
  if (Dense)
    Phase += 6;
  else if (CompressedUpper)
    Phase += 11;
  BOOL Directory = !wcsncmp(Phase, L"dir-", 4);
  BOOL Write = !wcscmp(Phase, L"write") || !wcscmp(Phase, L"ads-write") ||
      !wcscmp(Phase, L"dir-write");
  BOOL Seed = Write && !Dense && !CompressedUpper;
  if (Directory || !wcsncmp(Phase, L"ads-", 4))
    return TestSparseCopyOne(Mounted, Lower, Upper, Write, Seed, Dense, TRUE, TRUE, Directory);
  int Result = TestSparseCopyOne(Mounted, Lower, Upper, Write, Seed, Dense, TRUE, FALSE, FALSE);
  return Result ? Result : TestSparseCopyOne(Mounted, Lower, Upper, Write, Seed, Dense, FALSE, FALSE, FALSE);
}

static int TestCompressedUpperSetup(PCWSTR Path) {
  HANDLE Directory = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE, NULL,
                                  OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (Directory == INVALID_HANDLE_VALUE)
    return 1;
  USHORT Format = COMPRESSION_FORMAT_DEFAULT;
  DWORD Bytes;
  BOOL Ok = DeviceIoControl(Directory, FSCTL_SET_COMPRESSION, &Format, sizeof Format,
                             NULL, 0, &Bytes, NULL);
  CloseHandle(Directory);
  if (!Ok)
    return 2;

  PWSTR Child = StrCat2(Path, L"\\compression-inheritance-probe");
  HANDLE File = Child ? CreateFileW(Child, GENERIC_READ | GENERIC_WRITE, OVL_SHARE, NULL,
                                    CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
  BY_HANDLE_FILE_INFORMATION Info;
  Ok = File != INVALID_HANDLE_VALUE && GetFileInformationByHandle(File, &Info) &&
       (Info.dwFileAttributes & FILE_ATTRIBUTE_COMPRESSED);
  if (File != INVALID_HANDLE_VALUE) {
    CloseHandle(File);
    DeleteFileW(Child);
  }
  free(Child);
  return Ok ? 0 : 3;
}

/* Shrinking then growing EOF must not bring back the truncated data or ranges. */
static int TestSparseResizeOne(PCWSTR Mounted, PCWSTR Lower, PCWSTR Upper, PCWSTR Leaf) {
  const int Kept = SPARSE_TEST_EXTENTS / 2;
  PWSTR M = StrCat2(Mounted, Leaf), L = StrCat2(Lower, Leaf), U = StrCat2(Upper, Leaf);
  HANDLE Writer = INVALID_HANDLE_VALUE, Source = INVALID_HANDLE_VALUE, Backing = INVALID_HANDLE_VALUE;
  LARGE_INTEGER Size;
  FILE_END_OF_FILE_INFO Eof = {0};
  int Step = 1;
  if (!M || !L || !U)
    goto Done;
  Writer = CreateFileW(M, GENERIC_READ | GENERIC_WRITE, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (Writer == INVALID_HANDLE_VALUE || !SparseProbeContents(Writer, TRUE, TRUE))
    goto Done;

  Step = 2;
  Eof.EndOfFile.QuadPart = Kept * (LONGLONG)SPARSE_TEST_STEP + SPARSE_TEST_STEP / 2;
  if (!SetFileInformationByHandle(Writer, FileEndOfFileInfo, &Eof, sizeof Eof) ||
      !GetFileSizeEx(Writer, &Size) || Size.QuadPart != Eof.EndOfFile.QuadPart)
    goto Done;
  Eof.EndOfFile.QuadPart = SPARSE_TEST_SIZE;
  if (!SetFileInformationByHandle(Writer, FileEndOfFileInfo, &Eof, sizeof Eof) ||
      !GetFileSizeEx(Writer, &Size) || Size.QuadPart != SPARSE_TEST_SIZE)
    goto Done;
  for (int I = 0; I < SPARSE_TEST_EXTENTS; ++I) {
    BYTE Value = I == 0 ? 0xA5 : I < Kept ? (BYTE)(I + 1) : 0;
    if (!SparseProbeByte(Writer, (I + 1LL) * SPARSE_TEST_STEP, FALSE, Value))
      goto Done;
  }
  if (!SparseProbeByte(Writer, SPARSE_TEST_SIZE - 1, FALSE, 0))
    goto Done;
  CloseHandle(Writer);
  Writer = INVALID_HANDLE_VALUE;

  Step = 3;
  Backing = CreateFileW(U, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  Source = CreateFileW(L, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (Backing == INVALID_HANDLE_VALUE || Source == INVALID_HANDLE_VALUE ||
      !SparseProbeContents(Source, TRUE, FALSE))
    goto Done;

  FILE_ALLOCATED_RANGE_BUFFER Query = {0}, Ranges[64];
  DWORD Bytes;
  Query.Length.QuadPart = SPARSE_TEST_SIZE;
  if (!GetFileSizeEx(Backing, &Size) || Size.QuadPart != SPARSE_TEST_SIZE ||
      !DeviceIoControl(Backing, FSCTL_QUERY_ALLOCATED_RANGES, &Query, sizeof Query,
                       Ranges, sizeof Ranges, &Bytes, NULL) ||
      Bytes != Kept * sizeof Ranges[0])
    goto Done;
  for (int I = 0; I < Kept; ++I) {
    LONGLONG Offset = (I + 1LL) * SPARSE_TEST_STEP;
    if (Ranges[I].FileOffset.QuadPart != Offset ||
        Ranges[I].Length.QuadPart <= 0 || Ranges[I].Length.QuadPart > SPARSE_TEST_STEP / 2 ||
        !SparseProbeByte(Backing, Offset, FALSE, I == 0 ? 0xA5 : (BYTE)(I + 1)))
      goto Done;
  }
  printf("Sparse resize %ls: retained %d/%d ranges, EOF=%lld\n", Leaf, Kept,
         SPARSE_TEST_EXTENTS, Size.QuadPart);
  Step = 0;

Done:
  if (Step)
    fprintf(stderr, "Sparse resize %ls: step=%d Win32=%lu\n", Leaf, Step, GetLastError());
  if (Backing != INVALID_HANDLE_VALUE) CloseHandle(Backing);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  if (Writer != INVALID_HANDLE_VALUE) CloseHandle(Writer);
  free(U);
  free(L);
  free(M);
  return Step;
}

static int TestSparseResize(PCWSTR Mounted, PCWSTR Lower, PCWSTR Upper) {
  int Result = TestSparseResizeOne(Mounted, Lower, Upper, L"\\sparse-copy-ranges.bin");
  return Result ? Result : TestSparseResizeOne(Mounted, Lower, Upper, L"\\sparse-copy-ads.bin:payload");
}

static BOOL SparseStageHasNoFile(void) {
  PWSTR Pattern = StrCat2(g_UpperRoot, L"\\" COPY_STAGE_DIR L"\\*.tmp");
  if (!Pattern)
    return FALSE;
  WIN32_FIND_DATAW Data;
  HANDLE H = FindFirstFileW(Pattern, &Data);
  DWORD Error = GetLastError();
  free(Pattern);
  if (H != INVALID_HANDLE_VALUE) {
    FindClose(H);
    return FALSE;
  }
  return MissingPath(Error);
}

static int TestSparseFailureRetry(void) {
  PWSTR Src = StrCat2(g_LowerRoot, L"\\sparse-copy-ranges.bin");
  PWSTR Dst = StrCat2(g_UpperRoot, L"\\sparse-copy-retry.bin");
  HANDLE Lower = INVALID_HANDLE_VALUE, Upper = INVALID_HANDLE_VALUE;
  int Step = 1;
  NTSTATUS R = STATUS_UNSUCCESSFUL;
  if (!Src || !Dst || !SparseStageHasNoFile())
    goto Done;
  DWORD Attr = GetFileAttributesW(Src);
  if (Attr == INVALID_FILE_ATTRIBUTES || !(Attr & FILE_ATTRIBUTE_SPARSE_FILE))
    goto Done;
  Lower = CreateFileW(Src, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (Lower == INVALID_HANDLE_VALUE || !SparseProbeNativeRanges(Lower))
    goto Done;

  /* The first range batch is copied before we fail the second query. */
  Step = 2;
  SparseQueryError = ERROR_READ_FAULT;
  SparseFailAt = 2;
  SparseQueries = 0;
  R = CopyFileRaw(Src, Attr, Dst);
  SparseFailAt = 0;
  DWORD DestAttr = GetFileAttributesW(Dst);
  if (R != W32Err(ERROR_READ_FAULT) || SparseQueries != 2 ||
      DestAttr != INVALID_FILE_ATTRIBUTES || !MissingPath(GetLastError()) ||
      !SparseStageHasNoFile() || !SparseProbeContents(Lower, TRUE, FALSE))
    goto Done;

  Step = 3;
  SparseQueryError = ERROR_NOT_SUPPORTED;
  SparseFailAt = 1;
  SparseQueries = 0;
  R = CopyFileRaw(Src, Attr, Dst);
  SparseFailAt = 0;
  if (!NT_SUCCESS(R) || SparseQueries != 1)
    goto Done;
  Upper = CreateFileW(Dst, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  DestAttr = GetFileAttributesW(Dst);
  if (Upper == INVALID_HANDLE_VALUE || DestAttr == INVALID_FILE_ATTRIBUTES ||
      (DestAttr & FILE_ATTRIBUTE_SPARSE_FILE) || !SparseProbeContents(Upper, TRUE, FALSE))
    goto Done;
  CloseHandle(Upper);
  Upper = INVALID_HANDLE_VALUE;
  if (!DeleteFileW(Dst))
    goto Done;

  Step = 4;
  R = CopyFileRaw(Src, Attr, Dst);
  if (!NT_SUCCESS(R))
    goto Done;
  Upper = CreateFileW(Dst, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (Upper != INVALID_HANDLE_VALUE && SparseProbeContents(Upper, TRUE, FALSE) &&
      SparseProbeLayout(Lower, Upper, TRUE) && SparseStageHasNoFile())
    Step = 0;

Done:
  if (Step)
    fprintf(stderr, "Sparse fallback/retry: step=%d status=%08lX queries=%lu Win32=%lu\n",
            Step, (ULONG)R, SparseQueries, GetLastError());
  if (Upper != INVALID_HANDLE_VALUE) CloseHandle(Upper);
  if (Lower != INVALID_HANDLE_VALUE) CloseHandle(Lower);
  if (Dst) DeleteFileW(Dst);
  free(Dst);
  free(Src);
  return Step;
}
