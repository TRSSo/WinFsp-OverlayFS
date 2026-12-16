/* The two data bytes have identical 32-bit offsets. Any truncation of
   the high bits would address the first extent instead of the second. */
#define LARGE_SPARSE_LOW (65536LL + 7)
#define LARGE_SPARSE_HIGH ((1LL << 32) + LARGE_SPARSE_LOW)
#define LARGE_SPARSE_EOF (LARGE_SPARSE_HIGH + (2LL << 20))

static BOOL LargeSparseContents(HANDLE File, BYTE HighByte) {
  LARGE_INTEGER Size;
  return GetFileSizeEx(File, &Size) && Size.QuadPart == LARGE_SPARSE_EOF &&
         SparseProbeByte(File, LARGE_SPARSE_LOW, FALSE, 'L') &&
         SparseProbeByte(File, LARGE_SPARSE_HIGH, FALSE, HighByte) &&
         SparseProbeByte(File, LARGE_SPARSE_EOF - 1, FALSE, 0);
}

static BOOL LargeSparseLayout(HANDLE File, BOOL ExpectHigh, LONGLONG End) {
  FILE_ALLOCATED_RANGE_BUFFER Query = {0}, Ranges[8];
  Query.Length.QuadPart = End;
  DWORD Bytes = 0;
  if (!DeviceIoControl(File, FSCTL_QUERY_ALLOCATED_RANGES, &Query, sizeof Query,
                       Ranges, sizeof Ranges, &Bytes, NULL) ||
      Bytes > sizeof Ranges || Bytes % sizeof Ranges[0])
    return FALSE;
  LONGLONG Allocated = 0;
  BOOL Low = FALSE, High = FALSE;
  for (DWORD I = 0; I < Bytes / sizeof Ranges[0]; ++I) {
    LONGLONG Start = Ranges[I].FileOffset.QuadPart;
    LONGLONG Length = Ranges[I].Length.QuadPart;
    Allocated += Length;
    Low |= Start <= LARGE_SPARSE_LOW && LARGE_SPARSE_LOW - Start < Length;
    High |= Start <= LARGE_SPARSE_HIGH && LARGE_SPARSE_HIGH - Start < Length;
  }
  return Low && High == ExpectHigh && Allocated < (1LL << 20);
}

static BOOL LargeSparseEnd(HANDLE File, LONGLONG Expected) {
  LARGE_INTEGER Size;
  return GetFileSizeEx(File, &Size) && Size.QuadPart == Expected;
}

static BOOL LargeSparseAppended(HANDLE File) {
  return LargeSparseEnd(File, LARGE_SPARSE_EOF + 1) &&
         SparseProbeByte(File, LARGE_SPARSE_LOW, FALSE, 'L') &&
         SparseProbeByte(File, LARGE_SPARSE_HIGH, FALSE, 'W') &&
         SparseProbeByte(File, LARGE_SPARSE_EOF - 1, FALSE, 0) &&
         SparseProbeByte(File, LARGE_SPARSE_EOF, FALSE, 'A');
}

static BOOL LargeSparseAppend(PCWSTR Path, HANDLE View, HANDLE Copy) {
  /* No FILE_WRITE_DATA. WinFsp and the backing file must resolve append
     to the real 64-bit EOF rather than the current file position. */
  HANDLE Append = CreateFileW(Path, FILE_APPEND_DATA | SYNCHRONIZE, OVL_SHARE,
                              NULL, OPEN_EXISTING, 0, NULL);
  if (Append == INVALID_HANDLE_VALUE)
    return FALSE;
  const BYTE Value = 'A';
  DWORD Bytes;
  BOOL Written = WriteFile(Append, &Value, 1, &Bytes, NULL) && Bytes == 1;
  CloseHandle(Append);
  return Written && LargeSparseAppended(View) && LargeSparseAppended(Copy);
}

static BOOL LargeSparseSetEnd(HANDLE File, LONGLONG Size) {
  LARGE_INTEGER Position;
  Position.QuadPart = Size;
  return SetFilePointerEx(File, Position, NULL, FILE_BEGIN) && SetEndOfFile(File);
}

static BOOL LargeSparseRegrown(HANDLE File) {
  return LargeSparseEnd(File, LARGE_SPARSE_EOF + 1) &&
         SparseProbeByte(File, LARGE_SPARSE_LOW, FALSE, 'L') &&
         SparseProbeByte(File, LARGE_SPARSE_HIGH, FALSE, 0) &&
         SparseProbeByte(File, LARGE_SPARSE_EOF, FALSE, 0);
}

static BOOL LargeSparseShrinkRegrow(PCWSTR Path, HANDLE View, HANDLE Copy) {
  const LONGLONG Short = (1LL << 32) - 1;
  HANDLE File = CreateFileW(Path, GENERIC_WRITE, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (File == INVALID_HANDLE_VALUE)
    return FALSE;
  BOOL Ok = LargeSparseSetEnd(File, Short) && LargeSparseEnd(Copy, Short) &&
            LargeSparseSetEnd(File, LARGE_SPARSE_EOF + 1) && FlushFileBuffers(File);
  CloseHandle(File);
  return Ok && LargeSparseRegrown(View) && LargeSparseRegrown(Copy) &&
         LargeSparseLayout(Copy, FALSE, LARGE_SPARSE_EOF + 1);
}

static PBYTE LargeSparseMapView(HANDLE Section, DWORD Access, LONGLONG Offset, SIZE_T *Index) {
  SYSTEM_INFO System;
  GetSystemInfo(&System);
  UINT64 Start = (UINT64)Offset - (UINT64)Offset % System.dwAllocationGranularity;
  *Index = (SIZE_T)((UINT64)Offset - Start);
  return MapViewOfFile(Section, Access, (DWORD)(Start >> 32), (DWORD)Start, *Index + 1);
}

static BOOL LargeSparseMappedRead(HANDLE File, BYTE HighByte) {
  HANDLE Section = CreateFileMappingW(File, NULL, PAGE_READONLY, 0, 0, NULL);
  if (!Section)
    return FALSE;
  SIZE_T Index;
  PBYTE High = LargeSparseMapView(Section, FILE_MAP_READ, LARGE_SPARSE_HIGH, &Index);
  BOOL Ok = High && High[Index] == HighByte;
  if (High)
    UnmapViewOfFile(High);
  CloseHandle(Section);
  return Ok;
}

static BOOL LargeSparseMappedWrite(PCWSTR Path, HANDLE Copy) {
  HANDLE File = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE, NULL,
                            OPEN_EXISTING, 0, NULL);
  if (File == INVALID_HANDLE_VALUE)
    return FALSE;
  HANDLE Section = CreateFileMappingW(File, NULL, PAGE_READWRITE, 0, 0, NULL);
  SIZE_T Index;
  PBYTE High = Section ? LargeSparseMapView(Section, FILE_MAP_WRITE, LARGE_SPARSE_HIGH, &Index) : NULL;
  BOOL Ok = High && High[Index] == 0;
  if (Ok) {
    High[Index] = 'M';
    Ok = FlushViewOfFile(High, Index + 1);
  }
  if (High)
    UnmapViewOfFile(High);
  if (Section)
    CloseHandle(Section);
  Ok = Ok && FlushFileBuffers(File);
  CloseHandle(File);
  return Ok && LargeSparseEnd(Copy, LARGE_SPARSE_EOF + 1) &&
         SparseProbeByte(Copy, LARGE_SPARSE_HIGH, FALSE, 'M') &&
         SparseProbeByte(Copy, LARGE_SPARSE_LOW, FALSE, 'L') &&
         SparseProbeByte(Copy, LARGE_SPARSE_EOF, FALSE, 0) &&
         LargeSparseLayout(Copy, TRUE, LARGE_SPARSE_EOF + 1);
}

static int TestLargeSparseOffset(PCWSTR Mounted, PCWSTR Lower, PCWSTR Upper,
                                 BOOL Write, BOOL Named) {
  PCWSTR Leaf = Named ? L"\\sparse-high-offset-ads.bin" : L"\\sparse-high-offset.bin";
  PCWSTR Suffix = Named ? L":payload" : L"";
  PWSTR L = StrCat3(Lower, Leaf, Suffix), U = StrCat3(Upper, Leaf, Suffix);
  PWSTR M = StrCat3(Mounted, Leaf, Suffix);
  PWSTR LowerMain = Named ? StrCat2(Lower, Leaf) : NULL;
  PWSTR UpperMain = Named ? StrCat2(Upper, Leaf) : NULL;
  HANDLE Source = INVALID_HANDLE_VALUE, View = INVALID_HANDLE_VALUE, Copy = INVALID_HANDLE_VALUE;
  int Step = 1;
  if (!L || !U || !M ||
      (Named && (!LowerMain || !UpperMain || !SparseProbePlainMain(LowerMain, Write))))
    goto Exit;
  Source = CreateFileW(L, Write ? GENERIC_READ | GENERIC_WRITE : GENERIC_READ, OVL_SHARE,
                       NULL, Write ? CREATE_NEW : OPEN_EXISTING, 0, NULL);
  if (Source == INVALID_HANDLE_VALUE)
    goto Exit;
  if (Write) {
    FILE_END_OF_FILE_INFO End = {0};
    End.EndOfFile.QuadPart = LARGE_SPARSE_EOF;
    DWORD Bytes;
    Step = 2;
    if (!DeviceIoControl(Source, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &Bytes, NULL) ||
        !SetFileInformationByHandle(Source, FileEndOfFileInfo, &End, sizeof End) ||
        !SparseProbeByte(Source, LARGE_SPARSE_LOW, TRUE, 'L') ||
        !SparseProbeByte(Source, LARGE_SPARSE_HIGH, TRUE, 'H') ||
        !FlushFileBuffers(Source))
      goto Exit;
  }
  Step = 3;
  if (!LargeSparseContents(Source, 'H') || !LargeSparseLayout(Source, TRUE, LARGE_SPARSE_EOF))
    goto Exit;
  View = CreateFileW(M, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  Step = 4;
  if (View == INVALID_HANDLE_VALUE || !LargeSparseContents(View, Write ? 'H' : 'W') ||
      !LargeSparseMappedRead(View, Write ? 'H' : 'W'))
    goto Exit;
  if (Write) {
    /* A read-only mapped view of lower data must not publish an upper object. */
    if (GetFileAttributesW(Named ? UpperMain : U) != INVALID_FILE_ATTRIBUTES ||
        !MissingPath(GetLastError()))
      goto Exit;
    CloseHandle(View);
    View = CreateFileW(M, GENERIC_READ | GENERIC_WRITE, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
    Step = 5;
    if (View == INVALID_HANDLE_VALUE || !SparseProbeByte(View, LARGE_SPARSE_HIGH, TRUE, 'W') ||
        !FlushFileBuffers(View) || !LargeSparseContents(View, 'W'))
      goto Exit;
  }
  Step = 6;
  Copy = CreateFileW(U, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (Copy == INVALID_HANDLE_VALUE || !LargeSparseContents(Copy, 'W') ||
      !LargeSparseLayout(Copy, TRUE, LARGE_SPARSE_EOF) || !LargeSparseContents(Source, 'H') ||
      (Named && !SparseProbePlainMain(UpperMain, FALSE)))
    goto Exit;
  Step = 7;
  if (!Write && (!LargeSparseAppend(M, View, Copy) || !LargeSparseContents(Source, 'H')))
    goto Exit;
  Step = 8;
  if (!Write && (!LargeSparseShrinkRegrow(M, View, Copy) || !LargeSparseContents(Source, 'H') ||
                 (Named && !SparseProbePlainMain(UpperMain, FALSE))))
    goto Exit;
  Step = 9;
  if (!Write && (!LargeSparseMappedWrite(M, Copy) || !LargeSparseContents(Source, 'H') ||
                 (Named && !SparseProbePlainMain(UpperMain, FALSE))))
    goto Exit;
  Step = 0;

Exit:
  if (Step)
    fprintf(stderr, "Large sparse offset probe failed at step %d, Win32 %lu\n", Step, GetLastError());
  if (Copy != INVALID_HANDLE_VALUE) CloseHandle(Copy);
  if (View != INVALID_HANDLE_VALUE) CloseHandle(View);
  if (Source != INVALID_HANDLE_VALUE) CloseHandle(Source);
  free(L);
  free(U);
  free(M);
  free(LowerMain);
  free(UpperMain);
  return Step;
}

/* mkdwarfs packs this sparse NTFS seed into a small real DwarFS image. */
static int SeedDwarfsLargeFile(PCWSTR Path) {
  HANDLE File = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE,
                            NULL, CREATE_NEW, 0, NULL);
  if (File == INVALID_HANDLE_VALUE)
    return 1;
  DWORD Bytes;
  BOOL Ok = DeviceIoControl(File, FSCTL_SET_SPARSE, NULL, 0, NULL, 0, &Bytes, NULL) &&
            LargeSparseSetEnd(File, LARGE_SPARSE_EOF) &&
            SparseProbeByte(File, LARGE_SPARSE_LOW, TRUE, 'L') &&
            SparseProbeByte(File, LARGE_SPARSE_HIGH, TRUE, 'H') &&
            FlushFileBuffers(File) && LargeSparseLayout(File, TRUE, LARGE_SPARSE_EOF);
  CloseHandle(File);
  return Ok ? 0 : 2;
}

static BOOL CheckDwarfsLargeView(PCWSTR Path, BYTE Expected, BYTE *MappedByte) {
  HANDLE File = CreateFileW(Path, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (File == INVALID_HANDLE_VALUE)
    return FALSE;
  BOOL ReadOk = LargeSparseContents(File, Expected);
  HANDLE Section = CreateFileMappingW(File, NULL, PAGE_READONLY, 0, 0, NULL);
  SIZE_T Index;
  PBYTE High = Section ? LargeSparseMapView(Section, FILE_MAP_READ, LARGE_SPARSE_HIGH, &Index) : NULL;
  BOOL MapOk = High && High[Index] == Expected;
  if (High && MappedByte)
    *MappedByte = High[Index];
  if (High)
    UnmapViewOfFile(High);
  if (Section)
    CloseHandle(Section);
  if (!ReadOk || !MapOk) {
    LARGE_INTEGER Size = {0}, Position;
    BYTE Actual = 0;
    DWORD Bytes = 0;
    Position.QuadPart = LARGE_SPARSE_HIGH;
    GetFileSizeEx(File, &Size);
    if (SetFilePointerEx(File, Position, NULL, FILE_BEGIN))
      ReadFile(File, &Actual, 1, &Bytes, NULL);
    fprintf(stderr, "DwarFS view %ls: EOF=%lld high=%u expected=%u read=%d map=%d bytes=%lu\n",
            Path, Size.QuadPart, Actual, Expected, ReadOk, MapOk, Bytes);
  }
  CloseHandle(File);
  /* For the live write case only, the caller checks the exact mapped byte
     separately from successful ordinary reads. Failure to map is still fatal. */
  return ReadOk && (MapOk || (High && MappedByte));
}

static BOOL WriteLargeMappedControl(PCWSTR Path) {
  HANDLE File = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE,
                            NULL, OPEN_EXISTING, 0, NULL);
  if (File == INVALID_HANDLE_VALUE)
    return FALSE;
  BOOL Ok = SparseProbeByte(File, LARGE_SPARSE_HIGH, TRUE, 'W') && FlushFileBuffers(File);
  CloseHandle(File);
  return Ok;
}

static int TestNativeLargeMappedControl(PCWSTR Path) {
  return SeedDwarfsLargeFile(Path) == 0 &&
         CheckDwarfsLargeView(Path, 'H', NULL) &&
         WriteLargeMappedControl(Path) &&
         CheckDwarfsLargeView(Path, 'W', NULL) ? 0 : 1;
}

/* Record either of the two valid diagnostic outcomes; ordinary reads and
   backing data must be correct regardless of the section-cache result. */
static int TestNtfsCopyUpMappedControl(PCWSTR Mounted, PCWSTR Lower, PCWSTR Backing, BOOL Purge) {
  BYTE Mapped = 0;
  if (!CheckDwarfsLargeView(Mounted, 'H', NULL) ||
      !WriteLargeMappedControl(Mounted) ||
      !CheckDwarfsLargeView(Mounted, 'W', &Mapped) ||
      !CheckDwarfsLargeView(Lower, 'H', NULL) ||
      !CheckDwarfsLargeView(Backing, 'W', NULL) ||
      (Mapped != 'W' && Mapped != 'H'))
    return 1;
  printf("NTFS overlay warmed mapping after copy-up (%s): %s\n",
         Purge ? "purge on cleanup" : "default", Mapped == 'W' ? "new upper byte" : "old lower byte");
  return 0;
}

static int TestDwarfsLargeWrite(PCWSTR Mounted, PCWSTR Lower, PCWSTR Backing, BOOL Write, BOOL Warm, BOOL Purge) {
  if (!CheckDwarfsLargeView(Lower, 'H', NULL) ||
      ((!Write || Warm) && !CheckDwarfsLargeView(Mounted, Write ? 'H' : 'W', NULL)))
    return 1;
  if (Write && !WriteLargeMappedControl(Mounted))
    return 3;
  BYTE Mapped = 0;
  BOOL MountedOk = CheckDwarfsLargeView(Mounted, 'W', &Mapped);
  BOOL BackingOk = CheckDwarfsLargeView(Backing, 'W', NULL);
  BOOL LowerOk = CheckDwarfsLargeView(Lower, 'H', NULL);
  if (!MountedOk || !BackingOk || !LowerOk || (Mapped != 'W' && (!Write || !Warm || Mapped != 'H')))
    return 4;
  if (Purge)
    printf("DwarFS overlay warmed mapping after copy-up (purge on cleanup): %s\n",
           Mapped == 'W' ? "new upper byte" : "old lower byte");
  if (!Purge && Mapped != 'W') {
    /* The WinFsp view can retain the page from before copy-up. Only this
       exact old byte is reported as a warning; a new mount must read W. */
    puts("::warning::DwarFS live mapping retained the old lower byte after copy-up; regular and native upper reads are correct");
  }

  /* The Windows DwarFS mount cannot advertise holes. Copy-up may stream the
     full logical length; the compressed NTFS fixture keeps disk usage small. */
  DWORD High = 0;
  DWORD Low = GetCompressedFileSizeW(Backing, &High);
  UINT64 Bytes = ((UINT64)High << 32) | Low;
  printf("DwarFS NTFS upper physical bytes=%llu logical bytes=%lld\n", Bytes, LARGE_SPARSE_EOF);
  return Bytes > 0 && Bytes < 64 * 1024 * 1024 ? 0 : 5;
}
