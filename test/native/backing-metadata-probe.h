/* Backing ADS, EA, reparse records, and preallocation probes. */
static int TestStreamCopy(BOOL Publish) {
  PWSTR Src = StrCat2(g_LowerRoot, L"\\stream-copy-probe.bin");
  PWSTR Dst = StrCat2(g_UpperRoot, L"\\stream-copy-probe.bin");
  PWSTR Stream = Src ? StrCat2(Src, L":Zone.Identifier:$DATA") : NULL;
  if (!Src || !Dst || !Stream || !g_LowerHasStreams)
    return 128;
  DWORD Attr = GetFileAttributesW(Src);
  if (Attr == INVALID_FILE_ATTRIBUTES)
    return 129;
  if (!Publish)
    FailedStreamPath = Stream;
  NTSTATUS R = CopyFileRaw(Src, Attr, Dst);
  FailedStreamPath = NULL;
  BOOL Good = Publish ? NT_SUCCESS(R) :
      R == W32Err(ERROR_READ_FAULT) && GetFileAttributesW(Dst) == INVALID_FILE_ATTRIBUTES;
  if (!Good)
    fprintf(stderr, "Stream copy test failed: publish=%d status=%08lX\n", Publish, (ULONG)R);
  free(Stream);
  free(Dst);
  free(Src);
  return Good ? 0 : 130;
}

static int TestGuidIdentity(PCWSTR Path) {
  HANDLE H = CreateFileW(Path, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES,
                          OVL_SHARE, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return 120;
  static const GUID Id = {0x1326825f, 0x184a, 0x4b61, {0xa2, 0x4e, 0xb8, 0x91, 0xff, 0x9b, 0x42, 0xd0}};
  LINK_BUFFER Raw = {0}, Output;
  REPARSE_GUID_DATA_BUFFER *Data = (PVOID)&Raw;
  Data->ReparseTag = 0x1234;
  Data->ReparseGuid = Id;
  Data->ReparseDataLength = 3;
  memcpy(Raw.Bytes + OPAQUE_HEADER, "abc", 3);
  DWORD Bytes;
  if (!DeviceIoControl(H, FSCTL_SET_REPARSE_POINT, &Raw, OPAQUE_HEADER + 3,
                        NULL, 0, &Bytes, NULL)) {
    fprintf(stderr, "Could not set GUID data: %lu\n", GetLastError());
    return 121;
  }
  Data->ReparseGuid.Data1 ^= 1;
  if (DeviceIoControl(H, FSCTL_SET_REPARSE_POINT, &Raw, OPAQUE_HEADER + 3,
                       NULL, 0, &Bytes, NULL) ||
      GetLastError() != ERROR_REPARSE_ATTRIBUTE_CONFLICT) {
    fprintf(stderr, "Wrong GUID replacement was not rejected: %lu\n", GetLastError());
    return 122;
  }
  Data->ReparseDataLength = 0;
  if (DeviceIoControl(H, FSCTL_DELETE_REPARSE_POINT, &Raw, OPAQUE_HEADER,
                       NULL, 0, &Bytes, NULL) ||
      GetLastError() != ERROR_REPARSE_ATTRIBUTE_CONFLICT) {
    fprintf(stderr, "Wrong GUID removal was not rejected: %lu\n", GetLastError());
    return 123;
  }
  Data->ReparseGuid = Id;
  Data->ReparseDataLength = 3;
  if (!DeviceIoControl(H, FSCTL_GET_REPARSE_POINT, NULL, 0, &Output,
                        sizeof Output, &Bytes, NULL) ||
      Bytes != OPAQUE_HEADER + 3 || memcmp(&Raw, &Output, Bytes))
    return 125;
  /* NTFS can defer the directory entry's reparse attribute until the
     modifying handle is closed, even though GET sees the new record. */
  CloseHandle(H);
  WIN32_FIND_DATAW Entry = {0};
  HANDLE Find = FindFirstFileW(Path, &Entry);
  if (Find == INVALID_HANDLE_VALUE || Entry.dwReserved0 != Data->ReparseTag) {
    fprintf(stderr, "GUID enumeration returned tag=%08lX attrs=%08lX error=%lu\n",
            Entry.dwReserved0, Entry.dwFileAttributes,
            Find == INVALID_HANDLE_VALUE ? GetLastError() : 0);
    return 124;
  }
  FindClose(Find);
  H = CreateFileW(Path, FILE_WRITE_ATTRIBUTES, OVL_SHARE, NULL, OPEN_EXISTING,
                  FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return 126;
  Data->ReparseDataLength = 0;
  if (!DeviceIoControl(H, FSCTL_DELETE_REPARSE_POINT, &Raw, OPAQUE_HEADER,
                        NULL, 0, &Bytes, NULL))
    return 126;
  CloseHandle(H);
  return DeleteFileW(Path) ? 0 : 127;
}

static int DirectoryStreamProbe(PCWSTR Mode, PCWSTR Directory, PCWSTR Stream,
                                PCWSTR Expected) {
  PWSTR Path = StrCat3(Directory, L":", Stream);
  if (!Path)
    return 131;
  BOOL Set = !wcscmp(Mode, L"set"), Remove = !wcscmp(Mode, L"delete");
  SIZE_T Length = wcslen(Expected) * sizeof(WCHAR);
  DWORD Count = 0;
  BOOL Ok;
  if (Remove)
    Ok = DeleteFileW(Path);
  else {
    HANDLE H = CreateFileW(Path, Set ? GENERIC_WRITE : GENERIC_READ, OVL_SHARE,
                            NULL, Set ? CREATE_ALWAYS : OPEN_EXISTING, 0, NULL);
    if (H == INVALID_HANDLE_VALUE) {
      fprintf(stderr, "Directory stream open failed: %ls %ls, error=%lu\n",
              Mode, Stream, GetLastError());
      free(Path);
      return 132;
    }
    BYTE Data[1024];
    Ok = Set ? WriteFile(H, Expected, (DWORD)Length, &Count, NULL) && Count == Length
             : ReadFile(H, Data, sizeof Data, &Count, NULL) && Count == Length &&
                 !memcmp(Data, Expected, Length);
    CloseHandle(H);
  }
  free(Path);
  if (!Ok) {
    fprintf(stderr, "Directory stream operation failed: %ls %ls, error=%lu\n",
            Mode, Stream, GetLastError());
    return 133;
  }
  if (Set)
    return 0;
  PWSTR Wanted = StrCat3(L":", Stream, L":$DATA");
  if (!Wanted)
    return 134;
  WIN32_FIND_STREAM_DATA Entry;
  HANDLE Find = FindFirstStreamW(Directory, FindStreamInfoStandard, &Entry, 0);
  DWORD Error = Find == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
  BOOL Listed = FALSE;
  if (Find != INVALID_HANDLE_VALUE) {
    do {
      if (!_wcsicmp(Entry.cStreamName, Wanted))
        Listed = TRUE;
    } while (FindNextStreamW(Find, &Entry));
    Error = GetLastError();
    FindClose(Find);
  }
  free(Wanted);
  if (Error != ERROR_HANDLE_EOF || Listed == Remove) {
    fprintf(stderr, "Directory stream list failed: %ls %ls, found=%d error=%lu\n",
            Mode, Stream, Listed, Error);
    return 135;
  }
  return 0;
}

static int NativeEaProbe(PCWSTR Mode, PCWSTR Path) {
  BYTE Entry[] = {
    0,0,0,0, 0,8,4,0, 'A','P','P','.','T','E','S','T',0, 0,0x13,0x37,0xff
  };
  BOOLEAN Updated = !wcscmp(Mode, L"update") || !wcscmp(Mode, L"updated");
  BOOLEAN Write = !wcscmp(Mode, L"set") || !wcscmp(Mode, L"update");
  if (Updated)
    Entry[sizeof Entry - 1] = 0x5a;
  HANDLE H = CreateFileW(Path, FILE_READ_EA | (Write ? FILE_WRITE_EA : 0),
                         OVL_SHARE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return 151;
  IO_STATUS_BLOCK Io = {0};
  BYTE Buffer[256] = {0};
  NTSTATUS R = Write ? g_SetEa(H, &Io, Entry, sizeof Entry) : STATUS_SUCCESS;
  if (NT_SUCCESS(R))
    R = g_QueryEa(H, &Io, Buffer, sizeof Buffer, FALSE, NULL, 0, NULL, TRUE);
  CloseHandle(H);
  BOOL Good = !wcscmp(Mode, L"empty") ?
      R == STATUS_NO_EAS_ON_FILE || (NT_SUCCESS(R) && !Io.Information) :
      NT_SUCCESS(R) && Io.Information >= sizeof Entry &&
      !memcmp(Buffer, Entry, sizeof Entry);
  if (!Good)
    fprintf(stderr, "EA %ls %ls: status=%08lX bytes=%llu\n",
            Mode, Path, (ULONG)R, (unsigned long long)Io.Information);
  return Good ? 0 : 152;
}

static int TestNativeLinkEa(PCWSTR Path) {
  BYTE Entry[] = {0,0,0,0, 0,3,1,0, 'E','A','1',0, 42};
  HANDLE H = CreateFileW(Path, FILE_READ_ATTRIBUTES | FILE_READ_EA | FILE_WRITE_EA,
                          OVL_SHARE, NULL, OPEN_EXISTING,
                          FILE_FLAG_OPEN_REPARSE_POINT | FILE_FLAG_BACKUP_SEMANTICS, NULL);
  if (H == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "Cannot open NTFS link itself for EA: %lu\n", GetLastError());
    return 225;
  }
  FILE_ATTRIBUTE_TAG_INFO Tag;
  IO_STATUS_BLOCK Io = {0};
  BYTE Buffer[256] = {0};
  NTSTATUS Set = g_SetEa(H, &Io, Entry, sizeof Entry);
  Io.Information = 0;
  NTSTATUS Query = g_QueryEa(H, &Io, Buffer, sizeof Buffer, FALSE, NULL, 0, NULL, TRUE);
  BOOL Good = NT_SUCCESS(Set) && NT_SUCCESS(Query) && Io.Information >= sizeof Entry &&
      !memcmp(Entry, Buffer, sizeof Entry) &&
      GetFileInformationByHandleEx(H, FileAttributeTagInfo, &Tag, sizeof Tag) &&
      Tag.ReparseTag == IO_REPARSE_TAG_SYMLINK;
  printf("Native NTFS link EA: set=%08lX query=%08lX bytes=%llu\n",
         (ULONG)Set, (ULONG)Query, (unsigned long long)Io.Information);
  CloseHandle(H);
  return Good ? 0 : 226;
}

/* The DwarFS fixture has one or more real entries. Match the full list
   length and bytes, using zeroed buffers for backing alignment padding. */
static int MatchBackingEas(PCWSTR Source, PCWSTR Copy, BOOL Link) {
  DWORD Flags = FILE_FLAG_BACKUP_SEMANTICS | (Link ? FILE_FLAG_OPEN_REPARSE_POINT : 0);
  HANDLE L = CreateFileW(Source, FILE_READ_EA, OVL_SHARE, NULL, OPEN_EXISTING, Flags, NULL);
  HANDLE U = CreateFileW(Copy, FILE_READ_EA, OVL_SHARE, NULL, OPEN_EXISTING, Flags, NULL);
  BOOL Same = FALSE;
  if (L != INVALID_HANDLE_VALUE && U != INVALID_HANDLE_VALUE) {
    IO_STATUS_BLOCK A = {0}, B = {0};
    ULONG Left[1024] = {0}, Right[1024] = {0};
    NTSTATUS La = g_QueryEa(L, &A, Left, sizeof Left, FALSE, NULL, 0, NULL, TRUE);
    NTSTATUS Ra = g_QueryEa(U, &B, Right, sizeof Right, FALSE, NULL, 0, NULL, TRUE);
    Same = NT_SUCCESS(La) && NT_SUCCESS(Ra) && A.Information && A.Information <= sizeof Left &&
           A.Information == B.Information && !memcmp(Left, Right, A.Information);
    if (!Same)
      fprintf(stderr, "EA match failed: %08lX/%llu -> %08lX/%llu\n",
              (ULONG)La, (unsigned long long)A.Information,
              (ULONG)Ra, (unsigned long long)B.Information);
  }
  if (U != INVALID_HANDLE_VALUE)
    CloseHandle(U);
  if (L != INVALID_HANDLE_VALUE)
    CloseHandle(L);
  return Same ? 0 : 155;
}

static NTSTATUS NTAPI DenyEaRead(HANDLE H, PIO_STATUS_BLOCK Io, PVOID B, ULONG L,
                                BOOLEAN Single, PVOID Names, ULONG NamesLength,
                                PULONG Index, BOOLEAN Restart) {
  (void)H; (void)Io; (void)B; (void)L; (void)Single; (void)Names;
  (void)NamesLength; (void)Index; (void)Restart;
  return STATUS_ACCESS_DENIED;
}

static NTSTATUS NTAPI DenyEaWrite(HANDLE H, PIO_STATUS_BLOCK Io, PVOID B, ULONG L) {
  (void)H; (void)Io; (void)B; (void)L;
  return STATUS_ACCESS_DENIED;
}

static int TestEaCopy(BOOLEAN Directory) {
  PCWSTR Name = Directory ? L"\\ea-copy-dir-probe" : L"\\ea-copy-probe.bin";
  PWSTR Src = StrCat2(g_LowerRoot, Name);
  PWSTR Dst = StrCat2(g_UpperRoot, Name);
  NTSTATUS (*Copy)(PCWSTR, DWORD, PCWSTR) = Directory ? CopyUpperDirectory : CopyFileRaw;
  if (!g_LowerHasEas || !Src || !Dst)
    return 153;
  const DWORD Attr = GetFileAttributesW(Src);
  OVL_QUERY_EA Query = g_QueryEa;
  OVL_SET_EA Set = g_SetEa;
  g_QueryEa = DenyEaRead;
  NTSTATUS R = Copy(Src, Attr, Dst);
  g_QueryEa = Query;
  BOOL Good = R == STATUS_ACCESS_DENIED && GetFileAttributesW(Dst) == INVALID_FILE_ATTRIBUTES;
  g_SetEa = DenyEaWrite;
  R = Copy(Src, Attr, Dst);
  g_SetEa = Set;
  Good = Good && R == STATUS_ACCESS_DENIED && GetFileAttributesW(Dst) == INVALID_FILE_ATTRIBUTES;
  R = Copy(Src, Attr, Dst);
  Good = Good && NT_SUCCESS(R) && !NativeEaProbe(L"check", Src) && !NativeEaProbe(L"check", Dst);
  free(Dst);
  free(Src);
  return Good ? 0 : 154;
}

static int TestEaCreate(PCWSTR Path, BOOLEAN Directory) {
  BYTE Entry[] = {
    0,0,0,0, 0,8,4,0, 'A','P','P','.','T','E','S','T',0, 0,0x13,0x37,0xff
  };
  PWSTR Normalized = NormalizeRootDir(Path);
  if (!Normalized || !LoadEaFunctions()) {
    free(Normalized);
    return 156;
  }
  UINT32 Options = Directory ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE;
  HANDLE H = INVALID_HANDLE_VALUE;
  Entry[8] = ':';
  NTSTATUS R = CreateBackingFile(Normalized, Options, GENERIC_READ | GENERIC_WRITE,
                              FILE_ATTRIBUTE_NORMAL, NULL, 0, Entry, sizeof Entry, OVL_SHARE, &H);
  if (NT_SUCCESS(R))
    CloseHandle(H);
  if (R != STATUS_INVALID_EA_NAME || GetFileAttributesW(Normalized) != INVALID_FILE_ATTRIBUTES) {
    fprintf(stderr, "Invalid create EA published a name: %08lX\n", (ULONG)R);
    free(Normalized);
    return 157;
  }

  Entry[8] = 'A';
  R = CreateBackingFile(Normalized, Options, GENERIC_READ | GENERIC_WRITE,
                      FILE_ATTRIBUTE_NORMAL, NULL, Directory ? 0 : 65536, Entry, sizeof Entry, OVL_SHARE, &H);
  if (NT_SUCCESS(R))
    CloseHandle(H);
  int Result = NT_SUCCESS(R) ? NativeEaProbe(L"check", Normalized) : 158;
  if (Result)
    fprintf(stderr, "EA create failed: directory=%d, status=%08lX\n", Directory, (ULONG)R);
  free(Normalized);
  return Result;
}

static BOOL TestDirectoryAllocation(PCWSTR Mounted, PCWSTR Upper, LONGLONG Expected);

static int TestPreallocatedCreate(PCWSTR Root, BOOL TestLimit, PCWSTR Upper) {
  if (!LoadEaFunctions())
    return 156;
  PWSTR Base = NormalizeRootDir(Root);
  if (!Base)
    return 156;
  /* Include a directory's ADS: it must allocate the stream, not its host. */
  static PCWSTR Leaves[] = {
    L"\\preallocate-probe.bin", L"\\preallocate-stream-host:probe",
    L"\\preallocate-dir-host:probe"
  };
  PWSTR Host = StrCat2(Base, L"\\preallocate-stream-host");
  PWSTR Directory = StrCat2(Base, L"\\preallocate-dir-host");
  HANDLE H = Host ? CreateFileW(Host, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                                FILE_ATTRIBUTE_NORMAL, NULL) : INVALID_HANDLE_VALUE;
  if (H == INVALID_HANDLE_VALUE || !Directory || !CreateDirectoryW(Directory, NULL))
    return 156;
  CloseHandle(H);
  DWORD Access = FILE_GENERIC_READ | FILE_GENERIC_WRITE;
  for (SIZE_T I = 0; I < ARRAYSIZE(Leaves); ++I) {
    PWSTR Path = StrCat2(Base, Leaves[I]);
    if (!Path)
      return 156;
    if (TestLimit) {
      NTSTATUS R = CreateBackingFile(Path, FILE_NON_DIRECTORY_FILE, Access,
          I ? FILE_ATTRIBUTE_NORMAL : FILE_ATTRIBUTE_READONLY, NULL,
          268435456ull + 4096, NULL, 0, OVL_SHARE, &H);
      if (NT_SUCCESS(R))
        CloseHandle(H);
      HANDLE Leftover = OpenUnderlying(Path, I == 2, FILE_READ_ATTRIBUTES | SYNCHRONIZE, 0);
      DWORD E = GetLastError();
      if (Leftover != INVALID_HANDLE_VALUE)
        CloseHandle(Leftover);
      if (R != STATUS_DISK_FULL || Leftover != INVALID_HANDLE_VALUE || !MissingPath(E)) {
        fprintf(stderr, "Preallocation failure leaked a name: kind=%zu status=%08lX lookup=%lu\n",
                I, (ULONG)R, E);
        return 157;
      }
    }
    NTSTATUS R = CreateBackingFile(Path, FILE_NON_DIRECTORY_FILE, Access, FILE_ATTRIBUTE_NORMAL,
                                    NULL, 65536, NULL, 0, OVL_SHARE, &H);
    FILE_STANDARD_INFO Info = {0};
    if (!NT_SUCCESS(R) ||
        !GetFileInformationByHandleEx(H, FileStandardInfo, &Info, sizeof Info) ||
        Info.EndOfFile.QuadPart || Info.AllocationSize.QuadPart < 65536) {
      fprintf(stderr, "Initial preallocation incorrect: kind=%zu status=%08lX EOF=%lld allocation=%lld error=%lu\n",
              I, (ULONG)R, Info.EndOfFile.QuadPart, Info.AllocationSize.QuadPart, GetLastError());
      return 158;
    }
    BOOL Listed = I || TestDirectoryAllocation(Root, Upper, Info.AllocationSize.QuadPart);
    CloseHandle(H);
    free(Path);
    if (!Listed)
      return 159;
  }
  free(Directory);
  free(Host);
  free(Base);
  return 0;
}

static int TestMountedEaOverwrite(PCWSTR Root) {
  BYTE Ea[] = {
    0,0,0,0, 0,8,4,0, 'N','E','W','.','T','E','S','T',0, 0,0x13,0x37,0xff
  };
  static const WCHAR Leaf[] = L"ea-overwrite-fixture.bin";
  PWSTR Path = StrCat3(Root, L"\\", Leaf);
  PWSTR Stream = Path ? StrCat2(Path, L":keep") : NULL;
  if (!Path || !Stream || !LoadEaFunctions())
    return 161;
  HANDLE Parent = CreateFileW(Root, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS, NULL);
  HANDLE Old = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, NULL);
  HANDLE Ads = CreateFileW(Stream, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, NULL);
  DWORD Transferred;
  if (Parent == INVALID_HANDLE_VALUE || Old == INVALID_HANDLE_VALUE || Ads == INVALID_HANDLE_VALUE ||
      !WriteFile(Old, "original", 8, &Transferred, NULL) ||
      !WriteFile(Ads, "kept", 4, &Transferred, NULL) || NativeEaProbe(L"set", Path))
    return 162;
  CloseHandle(Ads);
  UNICODE_STRING Name;
  Name.Buffer = (PWSTR)Leaf;
  Name.Length = (USHORT)(wcslen(Leaf) * sizeof(WCHAR));
  Name.MaximumLength = Name.Length + sizeof(WCHAR);
  OBJECT_ATTRIBUTES Obj;
  InitializeObjectAttributes(&Obj, &Name, OBJ_CASE_INSENSITIVE, Parent, NULL);
  LARGE_INTEGER Allocation = {0}, Size;
  IO_STATUS_BLOCK Io = {0};
  HANDLE Out = INVALID_HANDLE_VALUE;
  /* Invalid input must not truncate the original data or touch its EAs. */
  Ea[8] = ':';
  NTSTATUS R = g_NtCreate(&Out, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &Obj, &Io,
                          &Allocation, FILE_ATTRIBUTE_NORMAL, OVL_SHARE, FILE_OVERWRITE,
                          FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, Ea, sizeof Ea);
  if (R != STATUS_INVALID_EA_NAME || !GetFileSizeEx(Old, &Size) ||
      Size.QuadPart != 8 || NativeEaProbe(L"check", Path)) {
    fprintf(stderr, "Invalid mounted EA overwrite changed the file: %08lX\n", (ULONG)R);
    return 163;
  }
  Ea[8] = 'N';
  R = g_NtCreate(&Out, GENERIC_READ | GENERIC_WRITE | SYNCHRONIZE, &Obj, &Io,
                  &Allocation, FILE_ATTRIBUTE_NORMAL, OVL_SHARE, FILE_OVERWRITE,
                  FILE_NON_DIRECTORY_FILE | FILE_SYNCHRONOUS_IO_NONALERT, Ea, sizeof Ea);
  ULONG Result[64] = {0};
  if (!NT_SUCCESS(R) || !GetFileSizeEx(Out, &Size) || Size.QuadPart != 0 ||
      !NT_SUCCESS(g_QueryEa(Out, &Io, Result, sizeof Result, FALSE, NULL, 0, NULL, TRUE)) ||
      Io.Information != sizeof Ea || memcmp(Result, Ea, sizeof Ea)) {
    fprintf(stderr, "Mounted overwrite did not replace EOF and EA list: %08lX, bytes=%llu\n",
            (ULONG)R, (unsigned long long)Io.Information);
    return 164;
  }
  CloseHandle(Out);
  CloseHandle(Old);
  Ads = CreateFileW(Stream, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  DWORD StreamError = GetLastError();
  printf("EA overwrite: backing stream %s (error=%lu)\n",
         Ads != INVALID_HANDLE_VALUE ? "retained" : "removed", StreamError);
  if (Ads != INVALID_HANDLE_VALUE)
    CloseHandle(Ads);
  else if (StreamError != ERROR_FILE_NOT_FOUND)
    return 165;
  CloseHandle(Parent);
  free(Stream);
  free(Path);
  return 0;
}
