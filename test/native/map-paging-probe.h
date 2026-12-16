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

/* Publish a different file object rather than changing the backing of the mapped one. */
static int TestPublishWithLiveMap(PCWSTR Path, PCWSTR Lower, PCWSTR Backing, PCWSTR Label,
                                  BOOL InPlaceFirst) {
  PWSTR Staged = StrCat2(Path, L".stage");
  HANDLE Old = OpenProbeSection(Path);
  SIZE_T IndexA = 0, IndexB = 0;
  PBYTE A = Old ? LargeSparseMapView(Old, FILE_MAP_READ, MapOffsets[0], &IndexA) : NULL;
  PBYTE B = Old ? LargeSparseMapView(Old, FILE_MAP_READ, MapOffsets[1], &IndexB) : NULL;
  BYTE Warm = 0, Cold = 0, BeforeWarm = 'L', BeforeCold = 'L';
  BYTE PreviousFile = InPlaceFirst ? 'P' : 'L';
  int Step = 1;
  if (!Staged || !B || !ReadProbePage(A, IndexA, &Warm) || Warm != 'L')
    goto Done;
  if (Lower && (GetFileAttributesW(Backing) != INVALID_FILE_ATTRIBUTES || !MissingPath(GetLastError())))
    goto Done;

  Step = 2;
  if (InPlaceFirst && (!WriteMapProbeBytes(Path, OPEN_EXISTING, PreviousFile) ||
      !ReadMapProbeBytes(Path, PreviousFile) || !ReadProbePage(A, IndexA, &BeforeWarm) ||
      !ReadProbePage(B, IndexB, &BeforeCold)))
    goto Done;
  if (!WriteMapProbeBytes(Staged, CREATE_NEW, 'W'))
    goto Done;

  Step = 3;
  if (!MoveFileExW(Staged, Path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
    goto Done;

  Step = 4;
  if (!ReadProbePage(A, IndexA, &Warm) || Warm != BeforeWarm ||
      !ReadProbePage(B, IndexB, &Cold) || Cold != BeforeCold ||
      VerifyMapPaging(Path) || !ReadMapProbeBytes(Backing, 'W') ||
      (Lower && !ReadMapProbeBytes(Lower, 'L')) ||
      GetFileAttributesW(Staged) != INVALID_FILE_ATTRIBUTES || !MissingPath(GetLastError()))
    goto Done;
  Step = 0;
Done:
  if (Step)
    fprintf(stderr, "Mapped publish %ls failed at step %d: Win32 %lu\n",
            Label, Step, GetLastError());
  if (A) UnmapViewOfFile(A);
  if (B) UnmapViewOfFile(B);
  if (Old) CloseHandle(Old);
  if (!Step)
    printf("Mapped publish %ls: one-step replace, retained=%c/%c, fresh=W/W/W\n", Label, Warm, Cold);
  free(Staged);
  return Step;
}

/* Mix an ordinary write and a mapped write into adjacent bytes of one page.
   Two distant pages tell us whether writeback changed anything outside it. */
static BOOL ReadWritableProbePair(PCWSTR Path, BYTE Pair[2], BYTE Distant) {
  HANDLE H = CreateFileW(Path, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  BYTE B, C;
  BOOL Ok = MapByteIo(H, MapOffsets[0], Pair, FALSE) &&
            MapByteIo(H, MapOffsets[0] + 1, Pair + 1, FALSE) &&
            MapByteIo(H, MapOffsets[1], &B, FALSE) && MapByteIo(H, MapOffsets[2], &C, FALSE);
  DWORD Error = Ok ? ERROR_SUCCESS : GetLastError();
  if (Ok && (B != Distant || C != Distant))
    Error = ERROR_INVALID_DATA;
  CloseHandle(H);
  SetLastError(Error);
  return Error == ERROR_SUCCESS;
}

static int CheckWritableProbeAfterRemount(PCWSTR Path, PCWSTR Hex) {
  BYTE Pair[2];
  unsigned First, Second;
  if (swscanf_s(Hex, L"%2x%2x", &First, &Second) != 2 ||
      !ReadWritableProbePair(Path, Pair, 'P') || Pair[0] != First || Pair[1] != Second)
    return 1;
  HANDLE Section = OpenProbeSection(Path);
  SIZE_T Index = 0;
  PBYTE View = Section ? LargeSparseMapView(Section, FILE_MAP_READ, MapOffsets[0] + 1, &Index) : NULL;
  BYTE A, B;
  BOOL Ok = ReadProbePage(View, Index - 1, &A) && A == First &&
            ReadProbePage(View, Index, &B) && B == Second;
  if (View) UnmapViewOfFile(View);
  if (Section) CloseHandle(Section);
  return !Ok;
}

static int ProbeWritableMapping(PCWSTR Path, PCWSTR Lower, PCWSTR Backing, PCWSTR Label,
                                BOOL Strict, BOOL Prime, BOOL WritableFirst) {
  HANDLE Writer = INVALID_HANDLE_VALUE, Old = NULL, Writable = NULL;
  PBYTE A = NULL, B = NULL;
  SIZE_T IndexA = 0, IndexB = 0;
  DWORD FlushViewError = 0, FlushFileError = 0;
  BYTE Warm, Before = 0, Upper[2] = {0}, Mounted[2] = {0}, Original[2] = {0};
  int Step = 1;
  if (Prime) {
    HANDLE H = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
    if (H == INVALID_HANDLE_VALUE)
      goto Done;
    CloseHandle(H);
  }
  if (WritableFirst) {
    HANDLE First = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
    if (First == INVALID_HANDLE_VALUE)
      goto Done;
    Old = CreateFileMappingW(First, NULL, PAGE_READWRITE, 0, 0, NULL);
    CloseHandle(First);
  } else {
    Old = OpenProbeSection(Path);
  }
  A = Old ? LargeSparseMapView(Old, FILE_MAP_READ, MapOffsets[0], &IndexA) : NULL;
  if (!ReadProbePage(A, IndexA, &Warm) || Warm != 'L' ||
      (Lower && !Prime && !WritableFirst &&
       (GetFileAttributesW(Backing) != INVALID_FILE_ATTRIBUTES || !MissingPath(GetLastError()))))
    goto Done;
  Step = 2;
  if (!WriteMapProbeBytes(Path, OPEN_EXISTING, 'P'))
    goto Done;

  Step = 3;
  Writer = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (Writer == INVALID_HANDLE_VALUE)
    goto Done;
  Writable = CreateFileMappingW(Writer, NULL, PAGE_READWRITE, 0, 0, NULL);
  B = Writable ? LargeSparseMapView(Writable, FILE_MAP_WRITE, MapOffsets[0] + 1, &IndexB) : NULL;
  if (!ReadProbePage(B, IndexB - 1, &Before) || (Before != 'P' && Before != 'L'))
    goto Done;
  __try {
    ((volatile BYTE *)B)[IndexB] = 'M';
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    goto Done;
  }

  Step = 4;
  if (!FlushViewOfFile(B, IndexB + 1))
    FlushViewError = GetLastError();
  if (!FlushFileBuffers(Writer))
    FlushFileError = GetLastError();
  Step = 0;
Done:
  if (Step)
    fprintf(stderr, "Writable mapping probe %ls failed at step %d: Win32 %lu\n", Label, Step, GetLastError());
  if (B) UnmapViewOfFile(B);
  if (A) UnmapViewOfFile(A);
  if (Writable) CloseHandle(Writable);
  if (Old) CloseHandle(Old);
  if (Writer != INVALID_HANDLE_VALUE) CloseHandle(Writer);
  if (Step)
    return Step;
  BOOL BackingOk = ReadWritableProbePair(Backing, Upper, 'P');
  BOOL MountedOk = ReadWritableProbePair(Path, Mounted, 'P');
  DWORD MountedError = MountedOk ? ERROR_SUCCESS : GetLastError();
  BOOL LowerOk = !Lower || (ReadWritableProbePair(Lower, Original, 'L') && Original[0] == 'L' && Original[1] == 0);
  printf("Writable map %ls: mapped-before=%02X flush-view=%lu flush-file=%lu backing=%02X%02X mounted=%02X%02X mounted-error=%lu backing-ok=%d lower-ok=%d\n",
         Label, Before, FlushViewError, FlushFileError, Upper[0], Upper[1], Mounted[0], Mounted[1],
         MountedError, BackingOk, LowerOk);
  if (!BackingOk || !LowerOk)
    return 5;
  if (Strict || WritableFirst)
    return !(Before == 'P' && !FlushViewError && !FlushFileError && MountedOk &&
             Upper[0] == 'P' && Upper[1] == 'M' && Mounted[0] == 'P' && Mounted[1] == 'M');
  /* The first read-only section controls paging writeback even on a primed upper. */
  return !(Before == (Prime ? 'P' : 'L') && FlushViewError == ERROR_ACCESS_DENIED &&
           FlushFileError == ERROR_ACCESS_DENIED && Upper[0] == 'P' && Upper[1] == 0);
}
