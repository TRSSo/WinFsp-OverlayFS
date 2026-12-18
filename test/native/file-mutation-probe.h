/* Explicit NT disposition, unlike Win32 TRUNCATE_EXISTING on this runner. */
static int MeasureNativeOverwrite(PCWSTR Path) {
  PWSTR Native = StrCat2(L"\\??\\", Path);
  if (!Native)
    return 1;
  SIZE_T Bytes = wcslen(Native) * sizeof(WCHAR);
  if (Bytes > USHRT_MAX) {
    free(Native);
    return 2;
  }
  UNICODE_STRING Name = { (USHORT)Bytes, (USHORT)Bytes, Native };
  OBJECT_ATTRIBUTES Object;
  InitializeObjectAttributes(&Object, &Name, OBJ_CASE_INSENSITIVE, NULL, NULL);
  IO_STATUS_BLOCK Io = {0};
  LARGE_INTEGER Qpf, Start, End;
  QueryPerformanceFrequency(&Qpf);
  QueryPerformanceCounter(&Start);
  HANDLE H;
  NTSTATUS R = g_NtCreate(&H, FILE_GENERIC_WRITE | FILE_READ_ATTRIBUTES, &Object, &Io,
      NULL, FILE_ATTRIBUTE_NORMAL, OVL_SHARE, FILE_OVERWRITE,
      FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, NULL, 0);
  if (NT_SUCCESS(R))
    CloseHandle(H);
  QueryPerformanceCounter(&End);
  free(Native);
  if (!NT_SUCCESS(R)) {
    fprintf(stderr, "Mounted NtCreateFile(FILE_OVERWRITE) failed: 0x%08lX\n", (ULONG)R);
    return 3;
  }
  printf("%lld\n", (End.QuadPart - Start.QuadPart) * 1000000 / Qpf.QuadPart);
  return 0;
}

static OVL_NT_CREATE RealOverwriteCreate;
static BOOL SawRejectedStagedOverwrite;
static BOOL RejectStagedOverwrite;

static NTSTATUS NTAPI FailStagedOverwrite(PHANDLE Handle, ACCESS_MASK Access,
    POBJECT_ATTRIBUTES Object, PIO_STATUS_BLOCK Io, PLARGE_INTEGER Allocation,
    ULONG Attr, ULONG Share, ULONG Disposition, ULONG Options, PVOID Ea, ULONG Length) {
  if (Object->RootDirectory && !Object->ObjectName->Length && Disposition == FILE_OVERWRITE) {
    if (RejectStagedOverwrite) {
      SawRejectedStagedOverwrite = TRUE;
      return STATUS_DISK_FULL;
    }
    NTSTATUS R = RealOverwriteCreate(Handle, Access, Object, Io, Allocation, Attr, Share,
                                     Disposition, Options, Ea, Length);
    if (!NT_SUCCESS(R))
      fprintf(stderr, "Backing staged overwrite: 0x%08lX\n", (ULONG)R);
    return R;
  }
  return RealOverwriteCreate(Handle, Access, Object, Io, Allocation, Attr, Share,
                             Disposition, Options, Ea, Length);
}

static int TestStagedOverwrite(void) {
  const WCHAR Name[] = L"\\overwrite-lower.txt";
  const ULONG Options = (FILE_OVERWRITE << 24) | FILE_NON_DIRECTORY_FILE |
                        FILE_SYNCHRONOUS_IO_NONALERT;
  PWSTR Upper = StrCat2(g_UpperRoot, Name), Lower = StrCat2(g_LowerRoot, Name);
  PWSTR Pattern = StrCat3(g_UpperRoot, L"\\" COPY_STAGE_DIR, L"\\*.tmp");
  OVL_DESC *Desc = NULL;
  FSP_FSCTL_OPEN_FILE_INFO OpenInfo = {0};
  FSP_FSCTL_FILE_INFO Info = {0};
  int Result = 1;
  NTSTATUS R = STATUS_NO_MEMORY;
  if (!Upper || !Lower || !Pattern)
    goto done;
  WIN32_FILE_ATTRIBUTE_DATA Original;
  Result = 2;
  if (!GetFileAttributesExW(Lower, GetFileExInfoStandard, &Original) || !Original.nFileSizeLow ||
      GetFileAttributesW(Upper) != INVALID_FILE_ATTRIBUTES)
    goto done;

  Result = 3;
  R = OvlOpen(NULL, Name, Options, FILE_GENERIC_WRITE, (PVOID *)&Desc, &OpenInfo.FileInfo);
  if (!NT_SUCCESS(R) || !Desc || !Desc->PendingOverwrite ||
      OpenInfo.FileInfo.FileSize != Original.nFileSizeLow ||
      GetFileAttributesW(Upper) != INVALID_FILE_ATTRIBUTES)
    goto done;
  /* Cancellation between the two WinFsp callbacks never publishes. */
  OvlClose(NULL, Desc);
  Desc = NULL;
  R = OvlOpen(NULL, Name, Options, FILE_GENERIC_WRITE, (PVOID *)&Desc, &OpenInfo.FileInfo);
  if (!NT_SUCCESS(R) || !Desc || !Desc->PendingOverwrite)
    goto done;

  Result = 4;
  RealOverwriteCreate = g_NtCreate;
  SawRejectedStagedOverwrite = FALSE;
  RejectStagedOverwrite = TRUE;
  g_NtCreate = FailStagedOverwrite;
  R = OvlOverwrite(NULL, Desc, FILE_ATTRIBUTE_NORMAL, FALSE, 4096, &Info);
  g_NtCreate = RealOverwriteCreate;
  OvlClose(NULL, Desc);
  Desc = NULL;
  WIN32_FIND_DATAW Data;
  HANDLE Find = FindFirstFileW(Pattern, &Data);
  if (Find != INVALID_HANDLE_VALUE) {
    fwprintf(stderr, L"Unexpected leftover during staged overwrite rollback: %ls\n", Data.cFileName);
    FindClose(Find);
  }
  if (!SawRejectedStagedOverwrite || R != STATUS_DISK_FULL ||
      GetFileAttributesW(Upper) != INVALID_FILE_ATTRIBUTES || Find != INVALID_HANDLE_VALUE)
    goto done;

  Result = 5;
  R = OvlOpen(NULL, Name, Options, FILE_GENERIC_WRITE, (PVOID *)&Desc, &OpenInfo.FileInfo);
  if (!NT_SUCCESS(R) || !Desc || !Desc->PendingOverwrite)
    goto done;
  Result = 6;
  RejectStagedOverwrite = FALSE;
  g_NtCreate = FailStagedOverwrite;
  R = OvlOverwrite(NULL, Desc, FILE_ATTRIBUTE_NORMAL, FALSE, 4096, &Info);
  g_NtCreate = RealOverwriteCreate;
  if (!NT_SUCCESS(R) || !Desc->UpperExists || Info.FileSize || Info.AllocationSize < 4096) {
    fprintf(stderr, "Staged retry: published=%d size=%llu allocation=%llu\n",
            Desc->UpperExists, Info.FileSize, Info.AllocationSize);
    goto done;
  }
  OvlClose(NULL, Desc);
  Desc = NULL;
  WIN32_FILE_ATTRIBUTE_DATA After, Output;
  Result = 7;
  if (!GetFileAttributesExW(Lower, GetFileExInfoStandard, &After) ||
      After.nFileSizeLow != Original.nFileSizeLow ||
      CompareFileTime(&Original.ftLastWriteTime, &After.ftLastWriteTime) ||
      !GetFileAttributesExW(Upper, GetFileExInfoStandard, &Output) ||
      Output.nFileSizeLow || Output.nFileSizeHigh || !DeleteFileW(Upper))
    goto done;
  Result = 0;
done:
  if (Desc)
    OvlClose(NULL, Desc);
  if (Result)
    fprintf(stderr, "Staged overwrite probe %d: status=0x%08lX\n", Result, (ULONG)R);
  free(Pattern);
  free(Lower);
  free(Upper);
  return Result;
}

static BOOL ReadFirstUnbufferedBlock(HANDLE H, PVOID Buffer) {
  LARGE_INTEGER Offset = {0};
  DWORD Read;
  return SetFilePointerEx(H, Offset, NULL, FILE_BEGIN) &&
         ReadFile(H, Buffer, 4096, &Read, NULL) && Read == 4096;
}

static int TestLazyRetainedReader(PCWSTR Path) {
  DWORD Share = FILE_SHARE_READ | FILE_SHARE_WRITE;
  HANDLE Old = INVALID_HANDLE_VALUE, Writer = INVALID_HANDLE_VALUE, New = INVALID_HANDLE_VALUE;
  BYTE *Data = VirtualAlloc(NULL, 8192, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
  int Result = 1;
  if (!Data)
    goto done;
  BYTE *Check = Data + 4096;
  Result = 2;
  Old = CreateFileW(Path, GENERIC_READ, Share, NULL, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, NULL);
  if (Old == INVALID_HANDLE_VALUE || !ReadFirstUnbufferedBlock(Old, Data))
    goto done;
  Result = 3;
  Writer = CreateFileW(Path, GENERIC_WRITE, Share, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  if (Writer == INVALID_HANDLE_VALUE)
    goto done;
  BYTE Mark = Data[0] ^ 0xff;
  DWORD Written;
  if (!WriteFile(Writer, &Mark, 1, &Written, NULL) || Written != 1 || !FlushFileBuffers(Writer))
    goto done;
  CloseHandle(Writer);
  Writer = INVALID_HANDLE_VALUE;
  Result = 4;
  if (!ReadFirstUnbufferedBlock(Old, Check) || memcmp(Data, Check, 4096))
    goto done;
  Result = 5;
  New = CreateFileW(Path, GENERIC_READ, Share, NULL, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING, NULL);
  if (New == INVALID_HANDLE_VALUE || !ReadFirstUnbufferedBlock(New, Check) ||
      Check[0] != Mark || memcmp(Data + 1, Check + 1, 4095))
    goto done;
  Result = 0;
done:
  if (Result) fprintf(stderr, "Retained-reader probe %d: Win32 %lu\n", Result, GetLastError());
  if (New != INVALID_HANDLE_VALUE) CloseHandle(New);
  if (Writer != INVALID_HANDLE_VALUE) CloseHandle(Writer);
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  if (Data) VirtualFree(Data, 0, MEM_RELEASE);
  return Result;
}

typedef struct {
  HANDLE Start, File;
  LONGLONG Offset;
} LAZY_WRITER;

static DWORD WINAPI RunLazyWriter(PVOID Argument) {
  static const char Bytes[] = "OverlayFS retained write";
  const LAZY_WRITER *Writer = Argument;
  LARGE_INTEGER Offset;
  Offset.QuadPart = Writer->Offset;
  DWORD Transferred;
  if (WaitForSingleObject(Writer->Start, 10000) != WAIT_OBJECT_0 ||
      !SetFilePointerEx(Writer->File, Offset, NULL, FILE_BEGIN) ||
      !WriteFile(Writer->File, Bytes, sizeof Bytes - 1, &Transferred, NULL) ||
      Transferred != sizeof Bytes - 1 || !FlushFileBuffers(Writer->File))
    return 1;
  return 0;
}

static int TestMountedLazyWriters(PCWSTR Path) {
  HANDLE Start = CreateEventW(NULL, TRUE, FALSE, NULL);
  LAZY_WRITER Writers[2] = {{Start, INVALID_HANDLE_VALUE, 4 * 1024 * 1024},
                           {Start, INVALID_HANDLE_VALUE, 8 * 1024 * 1024}};
  HANDLE Threads[2] = {0};
  int Result = Start ? 0 : 1;
  for (int I = 0; !Result && I < 2; ++I) {
    Writers[I].File = CreateFileW(Path, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                                  NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (Writers[I].File == INVALID_HANDLE_VALUE)
      Result = 2;
  }
  for (int I = 0; !Result && I < 2; ++I) {
    Threads[I] = CreateThread(NULL, 0, RunLazyWriter, &Writers[I], 0, NULL);
    if (!Threads[I])
      Result = 3;
  }
  if (Start)
    SetEvent(Start);
  for (int I = 0; I < 2; ++I) {
    if (Threads[I]) {
      DWORD Code = 1;
      if (WaitForSingleObject(Threads[I], 15000) != WAIT_OBJECT_0)
        ExitProcess(4); /* Keep stack and file handles alive until the process stops. */
      if (!GetExitCodeThread(Threads[I], &Code) || Code)
        Result = 5;
      CloseHandle(Threads[I]);
    }
    if (Writers[I].File != INVALID_HANDLE_VALUE)
      CloseHandle(Writers[I].File);
  }
  if (Start)
    CloseHandle(Start);
  return Result;
}

/* File overwrite, write, timestamps and create rollback probes. */
static int TestOverwriteAllocation(BOOL RealLimit) {
  PWSTR Path = StrCat2(g_UpperRoot, L"\\overwrite-allocation-probe");
  if (!Path)
    return 64;
  HANDLE Writer = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE,
                              NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (Writer == INVALID_HANDLE_VALUE)
    return 65;
  const char Payload[] = "do not truncate on failed reservation";
  DWORD Count;
  if (!WriteFile(Writer, Payload, sizeof Payload, &Count, NULL) || Count != sizeof Payload)
    return 66;
  OVL_DESC Desc = {0};
  Desc.UpperExists = TRUE;
  Desc.UpperPath = Path;
  Desc.Handle = Writer;
  Desc.GrantedAccess = FILE_GENERIC_READ | FILE_GENERIC_WRITE | DELETE;
  FSP_FSCTL_FILE_INFO Info = {0};
  if (RealLimit) {
    const UINT64 Requested = 268435456ull + 4096;
    UNICODE_STRING Name = {0};
    Name.Buffer = L"";
    OBJECT_ATTRIBUTES Obj;
    InitializeObjectAttributes(&Obj, &Name, OBJ_CASE_INSENSITIVE, Writer, NULL);
    IO_STATUS_BLOCK Io = {0};
    LARGE_INTEGER Allocation, DirectSize, OverlaySize, Zero = {0};
    Allocation.QuadPart = (LONGLONG)Requested;
    HANDLE Native;
    NTSTATUS Direct = g_NtCreate(&Native, Desc.GrantedAccess, &Obj, &Io, &Allocation,
        FILE_ATTRIBUTE_NORMAL, OVL_SHARE, FILE_OVERWRITE,
        FILE_NON_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT | FILE_SYNCHRONOUS_IO_NONALERT,
        NULL, 0);
    if (NT_SUCCESS(Direct))
      CloseHandle(Native);
    if (Direct != STATUS_DISK_FULL || !GetFileSizeEx(Writer, &DirectSize) ||
        !SetFilePointerEx(Writer, Zero, NULL, FILE_BEGIN) ||
        !WriteFile(Writer, Payload, sizeof Payload, &Count, NULL) || Count != sizeof Payload ||
        !SetEndOfFile(Writer))
      return 67;
    NTSTATUS R = OvlOverwrite(NULL, &Desc, FILE_ATTRIBUTE_NORMAL, FALSE, Requested, &Info);
    if (R != Direct || Desc.Handle != Writer || !GetFileSizeEx(Writer, &OverlaySize) ||
        OverlaySize.QuadPart != DirectSize.QuadPart) {
      fprintf(stderr, "Backing allocation mismatch: direct=0x%08lX overlay=0x%08lX\n",
              (ULONG)Direct, (ULONG)R);
      return 67;
    }
    printf("Allocation limit: native and overlay return 0x%08lX, EOF=%lld\n",
           (ULONG)Direct, DirectSize.QuadPart);
  }

  NTSTATUS R = OvlOverwrite(NULL, &Desc, FILE_ATTRIBUTE_HIDDEN, FALSE, 65536, &Info);
  if (!NT_SUCCESS(R) || Info.FileSize != 0 || Info.AllocationSize < 65536 ||
      !(Info.FileAttributes & FILE_ATTRIBUTE_HIDDEN)) {
    fprintf(stderr, "Backing overwrite lost its reservation: status=0x%08lX size=%llu allocation=%llu\n",
            (ULONG)R, Info.FileSize, Info.AllocationSize);
    return 68;
  }
  /* Native supersede cannot omit an existing hidden/system attribute. */
  R = OvlOverwrite(NULL, &Desc, FILE_ATTRIBUTE_HIDDEN, TRUE, 0, &Info);
  if (!NT_SUCCESS(R) ||
      (Info.FileAttributes & (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE)) !=
          (FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_ARCHIVE)) {
    fprintf(stderr, "Backing supersede failed: status=0x%08lX attributes=0x%lx\n",
            (ULONG)R, Info.FileAttributes);
    return 68;
  }
  CloseHandle(Desc.Handle);
  BOOL Removed = DeleteFileW(Path);
  free(Path);
  return Removed ? 0 : 69;
}

static int TestCopyDirectoryMetadata(void) {
  const WCHAR Name[] = L"\\copy-directory-time";
  const WCHAR Child[] = L"\\copy-directory-time\\child";
  PWSTR Dst = StrCat2(g_UpperRoot, Name);
  if (!Dst)
    return 93;

  FailCopySourceTime = TRUE;
  NTSTATUS R = EnsureUpperParents(Child);
  FailCopySourceTime = FALSE;
  if (R != W32Err(ERROR_READ_FAULT) || GetFileAttributesW(Dst) != INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Read failure published a copied directory: status=0x%08lX\n", (ULONG)R);
    return 94;
  }

  DirectoryCollisionPath = Dst;
  DirectoryCollisionFile = TRUE;
  R = EnsureUpperParents(Child);
  DirectoryCollisionPath = NULL;
  if (R != STATUS_OBJECT_PATH_NOT_FOUND || !DeleteFileW(Dst)) {
    fprintf(stderr, "Directory copy-up accepted a colliding upper file: status=0x%08lX\n", (ULONG)R);
    return 95;
  }

  DirectoryCollisionPath = Dst;
  DirectoryCollisionFile = FALSE;
  R = EnsureUpperParents(Child);
  DirectoryCollisionPath = NULL;
  DWORD Attr = GetFileAttributesW(Dst);
  if (!NT_SUCCESS(R) || Attr == INVALID_FILE_ATTRIBUTES || !(Attr & FILE_ATTRIBUTE_HIDDEN) ||
      !RemoveDirectoryW(Dst)) {
    fprintf(stderr, "Directory copy-up changed the winning directory: status=0x%08lX\n", (ULONG)R);
    return 96;
  }
  free(Dst);
  /* Drive roots end in a slash; exercise StrCat2's shared separator
     against the same backing directory without needing a spare drive. */
  PWSTR OriginalRoot = g_UpperRoot;
  PWSTR WithSlash = StrCat2(OriginalRoot, L"\\");
  if (!WithSlash)
    return 97;
  g_UpperRoot = WithSlash;
  R = EnsureUpperParents(Child);
  g_UpperRoot = OriginalRoot;
  free(WithSlash);
  return NT_SUCCESS(R) ? 0 : 97;
}

static int TestCopySourceTimeError(void) {
  const WCHAR Name[] = L"\\copy-source-time.txt";
  PWSTR Src = StrCat2(g_LowerRoot, Name);
  PWSTR Dst = StrCat2(g_UpperRoot, Name);
  PWSTR Link = StrCat2(g_LowerRoot, L"\\alias-file");
  PWSTR LinkDestination = StrCat2(g_UpperRoot, L"\\copy-source-stale-hint.txt");
  int Result = 0;
  if (!Src || !Dst || !Link || !LinkDestination) {
    Result = 89;
    goto done;
  }

  /* A once-regular pathname can now refer to a reparse point. Do not
     materialize the link or its target based on the stale classification. */
  NTSTATUS R = CopyUpOne(Link, LinkDestination, TRUE);
  if (R != STATUS_NOT_SUPPORTED || GetFileAttributesW(LinkDestination) != INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Copy-up accepted a reparse source with a regular hint: status=0x%08lX\n", (ULONG)R);
    Result = 90;
    goto done;
  }

  FailCopySourceBasic = FailCopySourceTime = TRUE;
  R = CopyUpOne(Src, Dst, TRUE);
  FailCopySourceBasic = FALSE;
  if (R != W32Err(ERROR_READ_FAULT) || GetFileAttributesW(Dst) != INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Copy-up published a file without its source timestamps: status=0x%08lX\n", (ULONG)R);
    Result = 91;
    goto done;
  }
  /* Leave only GetFileTime faulted: retry must get timestamps from the
     already opened handle rather than using the legacy timestamp call. */
  R = CopyUpOne(Src, Dst, TRUE);
  if (!NT_SUCCESS(R)) {
    fprintf(stderr, "Copy-up handle-metadata retry failed: status=0x%08lX\n", (ULONG)R);
    Result = 92;
  }
done:
  FailCopySourceBasic = FailCopySourceTime = FALSE;
  free(LinkDestination);
  free(Link);
  free(Dst);
  free(Src);
  return Result;
}

static int TestAppendInterleaving(BOOL Async) {
  PWSTR Path = StrCat2(g_UpperRoot, L"\\append-interleaving-probe");
  if (!Path)
    return 83;
  HANDLE Writer = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE,
                              NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (Writer == INVALID_HANDLE_VALUE)
    return 84;
  DWORD Count;
  if (!WriteFile(Writer, "seed", 4, &Count, NULL) || Count != 4)
    return 85;
  HANDLE Appender = CreateFileW(Path, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES |
                                (Async ? 0 : SYNCHRONIZE), OVL_SHARE, NULL, OPEN_EXISTING,
                                Async ? FILE_FLAG_OVERLAPPED : FILE_ATTRIBUTE_NORMAL, NULL);
  if (Appender == INVALID_HANDLE_VALUE)
    return 86;

  OVL_DESC Desc = {0};
  Desc.Handle = Appender;
  Desc.GrantedAccess = Async ? 0 : SYNCHRONIZE;
  FSP_FSCTL_FILE_INFO Info = {0};
  ULONG Transferred;
  char Data[] = "overlay";
  AppendProbeFile = Appender;
  InterleavedWriter = Writer;
  NTSTATUS R = OvlWrite(NULL, &Desc, Data, (UINT64)-1, 7, TRUE, FALSE, &Transferred, &Info);
  AppendProbeFile = InterleavedWriter = NULL;
  const LARGE_INTEGER Zero = {0};
  char Snapshot[17] = {0};
  if (!NT_SUCCESS(R) || Transferred != 7 || Info.FileSize != 16 ||
      !SetFilePointerEx(Writer, Zero, NULL, FILE_BEGIN) ||
      !ReadFile(Writer, Snapshot, sizeof Snapshot, &Count, NULL) || Count != 16 ||
      memcmp(Snapshot, "seedotheroverlay", 16)) {
    fprintf(stderr, "Interleaved append lost data: async=%d status=0x%08lX size=%llu\n",
            Async, (ULONG)R, Info.FileSize);
    return 87;
  }
  CloseHandle(Appender);
  CloseHandle(Writer);
  BOOL Removed = DeleteFileW(Path);
  free(Path);
  return Removed ? 0 : 88;
}

static int TestConstrainedWrites(void) {
  PWSTR Path = StrCat2(g_UpperRoot, L"\\constrained-write-probe");
  if (!Path)
    return 78;
  HANDLE File = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE,
                            NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (File == INVALID_HANDLE_VALUE)
    return 79;

  DWORD Count = 0;
  if (!WriteFile(File, "12345", 5, &Count, NULL) || Count != 5)
    return 80;
  OVL_DESC Desc = {0};
  Desc.Handle = File;
  Desc.GrantedAccess = SYNCHRONIZE;
  FSP_FSCTL_FILE_INFO Info;
  char Payload[] = "abcdefgh";
  const struct {
    UINT64 Offset;
    ULONG Length;
    BOOLEAN Append, Constrained;
    ULONG Written, Size;
    const char *Contents;
  } Cases[] = {
    {0, 8, FALSE, TRUE, 5, 5, "abcde"},
    {3, 4, FALSE, TRUE, 2, 5, "abcab"},
    {5, 1, FALSE, TRUE, 0, 5, "abcab"},
    {7, 1, FALSE, TRUE, 0, 5, "abcab"},
    {(UINT64)-1, 1, TRUE, TRUE, 0, 5, "abcab"},
    {(UINT64)-1, 1, TRUE, FALSE, 1, 6, "abcaba"},
  };
  const LARGE_INTEGER Zero = {0};
  for (SIZE_T I = 0; I < sizeof Cases / sizeof Cases[0]; ++I) {
    ULONG Transferred;
    char Data[sizeof Payload] = {0};
    NTSTATUS R = OvlWrite(NULL, &Desc, Payload, Cases[I].Offset, Cases[I].Length,
                          Cases[I].Append, Cases[I].Constrained, &Transferred, &Info);
    if (!NT_SUCCESS(R) || Transferred != Cases[I].Written || Info.FileSize != Cases[I].Size ||
        !SetFilePointerEx(File, Zero, NULL, FILE_BEGIN) ||
        !ReadFile(File, Data, sizeof Data, &Count, NULL) || Count != Cases[I].Size ||
        memcmp(Data, Cases[I].Contents, Count)) {
      fprintf(stderr, "Write at EOF boundary: case=%zu status=0x%08lX bytes=%lu\n",
              I, (ULONG)R, Transferred);
      return 81;
    }
  }

  CloseHandle(File);
  BOOL Removed = DeleteFileW(Path);
  free(Path);
  return Removed ? 0 : 82;
}

static int TestBasicInfoUpdate(void) {
  PWSTR Path = StrCat2(g_UpperRoot, L"\\basic-info-probe");
  if (!Path)
    return 72;
  HANDLE File = CreateFileW(Path, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                            OVL_SHARE, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (File == INVALID_HANDLE_VALUE)
    return 73;

  OVL_DESC Desc = {0};
  Desc.Handle = File;
  Desc.UpperPath = Path;
  Desc.UpperExists = TRUE;
  FSP_FSCTL_FILE_INFO Before, After;
  if (!NT_SUCCESS(OvlGetFileInfo(NULL, &Desc, &Before)))
    return 74;
  const UINT64 Time = 132539328000000000ull;
  FailedBasicInfoHandle = File;
  NTSTATUS R = OvlSetBasicInfo(NULL, &Desc, FILE_ATTRIBUTE_HIDDEN, 0, 0, Time, 0, &After);
  FailedBasicInfoHandle = NULL;
  if (R != W32Err(ERROR_WRITE_FAULT) ||
      !NT_SUCCESS(OvlGetFileInfo(NULL, &Desc, &After)) ||
      After.FileAttributes != Before.FileAttributes || After.LastWriteTime != Before.LastWriteTime) {
    fprintf(stderr, "Failed timestamp update changed file metadata: status=0x%08lX\n", (ULONG)R);
    return 75;
  }
  if (!NT_SUCCESS(OvlSetBasicInfo(NULL, &Desc, FILE_ATTRIBUTE_HIDDEN, 0, 0, Time, 0, &After)) ||
      !(After.FileAttributes & FILE_ATTRIBUTE_HIDDEN) || After.LastWriteTime != Time ||
      !NT_SUCCESS(OvlSetBasicInfo(NULL, &Desc, INVALID_FILE_ATTRIBUTES, 0, 0, Time + 10000000, 0, &After)) ||
      !(After.FileAttributes & FILE_ATTRIBUTE_HIDDEN) || After.LastWriteTime != Time + 10000000 ||
      !NT_SUCCESS(OvlSetBasicInfo(NULL, &Desc, 0, 0, 0, 0, 0, &After)) ||
      (After.FileAttributes & FILE_ATTRIBUTE_HIDDEN) || After.LastWriteTime != Time + 10000000) {
    fprintf(stderr, "Metadata retry or partial update did not preserve the requested fields\n");
    return 76;
  }
  CloseHandle(File);
  BOOL Removed = DeleteFileW(Path);
  free(Path);
  return Removed ? 0 : 77;
}

static int TestCreateRollback(BOOL Directory) {
  static WCHAR FileName[] = L"\\create-rollback.txt", DirName[] = L"\\create-rollback-dir";
  PWSTR Name = Directory ? DirName : FileName;
  PWSTR Upper = StrCat2(g_UpperRoot, Name);
  if (!Upper || !NT_SUCCESS(MakeWhiteout(Name)))
    return 70;

  for (int I = 0; I < 2; ++I) {
    PVOID Context = NULL;
    FSP_FSCTL_OPEN_FILE_INFO Info = {0};
    FailAllocationOfSize = I ? 0 : sizeof(OVL_DESC);
    FailNewFileInfo = I != 0;
    NTSTATUS R = OvlCreate(NULL, Name, Directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE,
                           ProbeAccess, FILE_ATTRIBUTE_NORMAL, NULL, 0, &Context, &Info.FileInfo);
    FailAllocationOfSize = 0;
    FailNewFileInfo = FALSE;
    if (Context)
      OvlClose(NULL, Context);
    BOOLEAN Hidden;
    if (R != (I ? W32Err(ERROR_READ_FAULT) : STATUS_NO_MEMORY) || Context ||
        GetFileAttributesW(Upper) != INVALID_FILE_ATTRIBUTES ||
        !NT_SUCCESS(QueryWhiteout(Name, &Hidden)) || !Hidden) {
      fprintf(stderr, "Create failure changed backing state: directory=%d phase=%d status=0x%08lX\n",
              Directory, I, (ULONG)R);
      return 71;
    }
  }

  free(Upper);
  return 0;
}
