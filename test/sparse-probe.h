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

static void SparseProbeNativeRanges(HANDLE File) {
  FILE_ALLOCATED_RANGE_BUFFER Query = {0}, Ranges[64];
  Query.Length.QuadPart = SPARSE_TEST_SIZE;
  DWORD Bytes = 0;
  BOOL Ok = DeviceIoControl(File, FSCTL_QUERY_ALLOCATED_RANGES, &Query, sizeof Query,
                             Ranges, sizeof Ranges, &Bytes, NULL);
  printf("Native sparse range probe: error=%lu bytes=%lu\n", Ok ? 0 : GetLastError(), Bytes);
  for (DWORD I = 0; I < Bytes / sizeof Ranges[0] && I < ARRAYSIZE(Ranges); ++I)
    if (!Ranges[I].Length.QuadPart)
      printf("Native sparse range probe: record %lu is zero-length\n", I);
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

static int TestSparseCopyOne(PCWSTR Mounted, PCWSTR Lower, PCWSTR Upper,
                             BOOL Seed, BOOL HasExtents) {
  PCWSTR Leaf = HasExtents ? L"\\sparse-copy-ranges.bin" : L"\\sparse-copy-empty.bin";
  PWSTR L = StrCat2(Lower, Leaf), U = StrCat2(Upper, Leaf), M = StrCat2(Mounted, Leaf);
  HANDLE Source = INVALID_HANDLE_VALUE, Writer = INVALID_HANDLE_VALUE, Copy = INVALID_HANDLE_VALUE;
  FILE_END_OF_FILE_INFO End = {0};
  FILE_STANDARD_INFO SourceInfo = {0}, UpperInfo = {0};
  BY_HANDLE_FILE_INFORMATION Attributes;
  int Step = 1;
  if (!L || !U || !M)
    goto Done;
  Source = CreateFileW(L, Seed ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ,
                       OVL_SHARE, NULL, Seed ? CREATE_NEW : OPEN_EXISTING, 0, NULL);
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
    Source = CreateFileW(L, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
    DWORD UpperAttr = GetFileAttributesW(U);
    if (Source == INVALID_HANDLE_VALUE || UpperAttr != INVALID_FILE_ATTRIBUTES ||
        !MissingPath(GetLastError()))
      goto Done;
  }

  if (Seed && HasExtents) SparseProbeNativeRanges(Source);
  Step = 2;
  Writer = CreateFileW(M, Seed ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ,
                       OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (Writer == INVALID_HANDLE_VALUE || !SparseProbeContents(Writer, HasExtents, !Seed && HasExtents) ||
      (Seed && HasExtents && !SparseProbeByte(Writer, SPARSE_TEST_STEP, TRUE, 0xA5)))
    goto Done;
  CloseHandle(Writer);
  Writer = INVALID_HANDLE_VALUE;

  Step = 3;
  Copy = CreateFileW(U, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (Copy == INVALID_HANDLE_VALUE || !SparseProbeContents(Copy, HasExtents, HasExtents) ||
      !SparseProbeContents(Source, HasExtents, FALSE) ||
      !GetFileInformationByHandle(Copy, &Attributes) ||
      !GetFileInformationByHandleEx(Source, FileStandardInfo, &SourceInfo, sizeof SourceInfo) ||
      !GetFileInformationByHandleEx(Copy, FileStandardInfo, &UpperInfo, sizeof UpperInfo))
    goto Done;
  printf("Sparse copy-up %ls: native allocation lower=%lld upper=%lld EOF=%lld\n", Leaf,
         SourceInfo.AllocationSize.QuadPart, UpperInfo.AllocationSize.QuadPart,
         UpperInfo.EndOfFile.QuadPart);
  if ((Attributes.dwFileAttributes & FILE_ATTRIBUTE_SPARSE_FILE) &&
      UpperInfo.AllocationSize.QuadPart == SourceInfo.AllocationSize.QuadPart &&
      UpperInfo.AllocationSize.QuadPart < SPARSE_TEST_SIZE)
    Step = 0;
Done:
  if (Step)
    fprintf(stderr, "Sparse copy-up %ls: step=%d Win32=%lu\n", Leaf, Step, GetLastError());
  if (Copy != INVALID_HANDLE_VALUE) CloseHandle(Copy);
  if (Writer != INVALID_HANDLE_VALUE) CloseHandle(Writer);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  free(M);
  free(U);
  free(L);
  return Step;
}

static int TestSparseCopyUp(PCWSTR Mounted, PCWSTR Lower, PCWSTR Upper, BOOL Seed) {
  int Result = TestSparseCopyOne(Mounted, Lower, Upper, Seed, TRUE);
  return Result ? Result : TestSparseCopyOne(Mounted, Lower, Upper, Seed, FALSE);
}
