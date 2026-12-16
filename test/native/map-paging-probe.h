/* Independent allocation-granularity views, far enough apart to see actual backing reads. */
static const LONGLONG MapOffsets[] = {65537, 4194305, 8388609};

static VOID LogMapTransfer(PCSTR Direction, OVL_DESC *Desc, UINT64 Offset, ULONG Length, NTSTATUS Status) {
  PCWSTR Leaf = Desc && Desc->RelName ? wcsrchr(Desc->RelName, L'\\') : NULL;
  if (Leaf && !wcscmp(Leaf + 1, L"map-paging.bin")) {
    fprintf(stderr, "Map trace %s %s offset=%llu length=%lu status=%08lX\n", Direction,
            Desc->UpperExists ? "upper" : "lower", (unsigned long long)Offset, Length, (ULONG)Status);
    fflush(stderr);
  }
}

static NTSTATUS TraceMapRead(FSP_FILE_SYSTEM *Fs, PVOID Context, PVOID Buffer,
                             UINT64 Offset, ULONG Length, PULONG Transferred) {
  NTSTATUS R = OriginalMapRead(Fs, Context, Buffer, Offset, Length, Transferred);
  LogMapTransfer("read", Context, Offset, Length, R);
  return R;
}

static NTSTATUS TraceMapWrite(FSP_FILE_SYSTEM *Fs, PVOID Context, PVOID Buffer,
                              UINT64 Offset, ULONG Length, BOOLEAN End, BOOLEAN Constrained,
                              PULONG Transferred, FSP_FSCTL_FILE_INFO *Info) {
  NTSTATUS R = OriginalMapWrite(Fs, Context, Buffer, Offset, Length, End, Constrained, Transferred, Info);
  LogMapTransfer("write", Context, Offset, Length, R);
  return R;
}

static BOOL MapByteIo(HANDLE File, LONGLONG Position, BYTE *Value, BOOL Write) {
  LARGE_INTEGER Offset;
  DWORD Count;
  Offset.QuadPart = Position;
  return SetFilePointerEx(File, Offset, NULL, FILE_BEGIN) &&
         (Write ? WriteFile(File, Value, 1, &Count, NULL) : ReadFile(File, Value, 1, &Count, NULL)) &&
         Count == 1;
}

static BOOL WriteMapProbeBytes(PCWSTR Path, DWORD Disposition, BYTE Value) {
  HANDLE H = CreateFileW(Path, GENERIC_WRITE, OVL_SHARE, NULL, Disposition,
                         FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
  BOOL Ok = H != INVALID_HANDLE_VALUE;
  for (UINT I = 0; Ok && I < ARRAYSIZE(MapOffsets); ++I)
    Ok = MapByteIo(H, MapOffsets[I], &Value, TRUE);
  if (Ok)
    Ok = FlushFileBuffers(H);
  if (H != INVALID_HANDLE_VALUE)
    CloseHandle(H);
  return Ok;
}

static BOOL ReadMapProbeBytes(PCWSTR Path, BYTE Expected) {
  HANDLE H = CreateFileW(Path, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  BOOL Ok = H != INVALID_HANDLE_VALUE;
  for (UINT I = 0; Ok && I < ARRAYSIZE(MapOffsets); ++I) {
    BYTE Value;
    Ok = MapByteIo(H, MapOffsets[I], &Value, FALSE) && Value == Expected;
  }
  if (H != INVALID_HANDLE_VALUE)
    CloseHandle(H);
  return Ok;
}

static HANDLE OpenProbeSection(PCWSTR Path) {
  HANDLE H = CreateFileW(Path, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return NULL;
  HANDLE Section = CreateFileMappingW(H, NULL, PAGE_READONLY, 0, 0, NULL);
  CloseHandle(H);
  return Section;
}

static BOOL ReadProbePage(const volatile BYTE *View, SIZE_T Index, BYTE *Value) {
  if (!View)
    return FALSE;
  __try {
    *Value = View[Index];
    return TRUE;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return FALSE;
  }
}

static int SeedMapPaging(PCWSTR Path) {
  return !WriteMapProbeBytes(Path, CREATE_NEW, 'L');
}

static int VerifyMapPaging(PCWSTR Path) {
  HANDLE Section = OpenProbeSection(Path);
  BOOL Ok = Section != NULL;
  for (UINT I = 0; Ok && I < ARRAYSIZE(MapOffsets); ++I) {
    BYTE Byte;
    SIZE_T Index;
    PBYTE View = LargeSparseMapView(Section, FILE_MAP_READ, MapOffsets[I], &Index);
    Ok = ReadProbePage(View, Index, &Byte) && Byte == 'W';
    if (View)
      UnmapViewOfFile(View);
  }
  if (Section)
    CloseHandle(Section);
  return !Ok;
}

static int ProbeMapPaging(PCWSTR Path, PCWSTR Lower, PCWSTR Backing, PCWSTR Label,
                          BOOL Strict, BOOL Prime) {
  if (Prime) {
    HANDLE H = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
    if (H == INVALID_HANDLE_VALUE)
      return 1;
    CloseHandle(H);
  }

  HANDLE Old = OpenProbeSection(Path), Fresh = NULL;
  BYTE Warm = 0, Cold = 0, New = 0;
  SIZE_T IndexA = 0, IndexB = 0, IndexC = 0;
  PBYTE A = Old ? LargeSparseMapView(Old, FILE_MAP_READ, MapOffsets[0], &IndexA) : NULL;
  PBYTE B = Old ? LargeSparseMapView(Old, FILE_MAP_READ, MapOffsets[1], &IndexB) : NULL;
  PBYTE C = NULL;
  BOOL Ok = B && ReadProbePage(A, IndexA, &Warm) && Warm == 'L';
  if (Ok && Lower && !Prime)
    Ok = GetFileAttributesW(Backing) == INVALID_FILE_ATTRIBUTES && MissingPath(GetLastError());
  if (Ok)
    Ok = WriteMapProbeBytes(Path, OPEN_EXISTING, 'W'); /* Includes FlushFileBuffers before page-ins. */
  if (Ok) {
    Fresh = OpenProbeSection(Path);
    C = Fresh ? LargeSparseMapView(Fresh, FILE_MAP_READ, MapOffsets[2], &IndexC) : NULL;
    Ok = ReadProbePage(A, IndexA, &Warm) && ReadProbePage(B, IndexB, &Cold) &&
         ReadProbePage(C, IndexC, &New);
  }
  if (C) UnmapViewOfFile(C);
  if (B) UnmapViewOfFile(B);
  if (A) UnmapViewOfFile(A);
  if (Fresh) CloseHandle(Fresh);
  if (Old) CloseHandle(Old);
  Ok = Ok && ReadMapProbeBytes(Path, 'W') && ReadMapProbeBytes(Backing, 'W') &&
       (!Lower || ReadMapProbeBytes(Lower, 'L'));
  printf("Mapped page comparison %ls: warm=%c cold-old=%c cold-new=%c\n", Label,
         Warm ? Warm : '?', Cold ? Cold : '?', New ? New : '?');
  if (Strict || Prime)
    Ok = Ok && Warm == 'W' && Cold == 'W' && New == 'W';
  else
    Ok = Ok && (Warm == 'L' || Warm == 'W') &&
               (Cold == 'L' || Cold == 'W') && (New == 'L' || New == 'W');
  return !Ok;
}
