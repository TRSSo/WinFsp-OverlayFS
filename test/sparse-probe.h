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

static int TestSparseCopyOne(PCWSTR Mounted, PCWSTR Lower, PCWSTR Upper,
                             BOOL Write, BOOL Dense, BOOL HasExtents) {
  PCWSTR Leaf = HasExtents ? L"\\sparse-copy-ranges.bin" : L"\\sparse-copy-empty.bin";
  PWSTR L = StrCat2(Lower, Leaf), U = StrCat2(Upper, Leaf), M = StrCat2(Mounted, Leaf);
  HANDLE Source = INVALID_HANDLE_VALUE, Writer = INVALID_HANDLE_VALUE, Copy = INVALID_HANDLE_VALUE;
  FILE_END_OF_FILE_INFO End = {0};
  BY_HANDLE_FILE_INFORMATION Attributes;
  int Step = 1;
  if (!L || !U || !M)
    goto Done;
  Source = CreateFileW(L, Write && !Dense ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ,
                       OVL_SHARE, NULL, Write && !Dense ? CREATE_NEW : OPEN_EXISTING, 0, NULL);
  if (Source == INVALID_HANDLE_VALUE)
    goto Done;
  if (Write && !Dense) {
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
  }

  if (Source == INVALID_HANDLE_VALUE)
    goto Done;
  if (Write) {
    DWORD UpperAttr = GetFileAttributesW(U);
    if (UpperAttr != INVALID_FILE_ATTRIBUTES || !MissingPath(GetLastError()) ||
        (HasExtents && !SparseProbeNativeRanges(Source)))
      goto Done;
  }
  Step = 2;
  Writer = CreateFileW(M, Write ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ,
                       OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (Writer == INVALID_HANDLE_VALUE || !SparseProbeContents(Writer, HasExtents, !Write && HasExtents) ||
      (Write && HasExtents && !SparseProbeByte(Writer, SPARSE_TEST_STEP, TRUE, 0xA5)))
    goto Done;
  CloseHandle(Writer);
  Writer = INVALID_HANDLE_VALUE;

  Step = 3;
  Copy = CreateFileW(U, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (Copy == INVALID_HANDLE_VALUE || !SparseProbeContents(Copy, HasExtents, HasExtents) ||
      !SparseProbeContents(Source, HasExtents, FALSE) ||
      !GetFileInformationByHandle(Copy, &Attributes))
    goto Done;
  if (Dense) {
    FILE_STANDARD_INFO Info;
    if (!(Attributes.dwFileAttributes & FILE_ATTRIBUTE_SPARSE_FILE) &&
        GetFileInformationByHandleEx(Copy, FileStandardInfo, &Info, sizeof Info) &&
        Info.AllocationSize.QuadPart >= SPARSE_TEST_SIZE) {
      printf("Dense sparse-copy fallback %ls: allocation=%lld EOF=%lld\n", Leaf,
             Info.AllocationSize.QuadPart, Info.EndOfFile.QuadPart);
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
  return Step;
}

static int TestSparseCopyUp(PCWSTR Mounted, PCWSTR Lower, PCWSTR Upper, PCWSTR Phase) {
  BOOL Dense = !wcscmp(Phase, L"dense-write");
  BOOL Write = Dense || !wcscmp(Phase, L"write");
  int Result = TestSparseCopyOne(Mounted, Lower, Upper, Write, Dense, TRUE);
  return Result ? Result : TestSparseCopyOne(Mounted, Lower, Upper, Write, Dense, FALSE);
}
