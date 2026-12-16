static HANDLE OpenRetainedDirectory(PCWSTR Path) {
  return CreateFileW(Path, FILE_LIST_DIRECTORY | FILE_TRAVERSE, OVL_SHARE, NULL, OPEN_EXISTING,
                     FILE_FLAG_BACKUP_SEMANTICS, NULL);
}

static BOOL DirectoryContentsMatch(HANDLE Directory, unsigned Expected, const char *Label) {
  static PCWSTR Names[] = {L"first.txt", L"second.txt", L"arrived.txt", L"replacement.txt"};
  union {
    FILE_ID_BOTH_DIR_INFO Align;
    BYTE Bytes[4096];
  } Buffer;
  unsigned Found = 0;
  for (UINT Batch = 0; Batch != 8; ++Batch) {
    FILE_INFO_BY_HANDLE_CLASS Class = Batch ? FileIdBothDirectoryInfo : FileIdBothDirectoryRestartInfo;
    if (!GetFileInformationByHandleEx(Directory, Class, Buffer.Bytes, sizeof Buffer.Bytes)) {
      DWORD Error = GetLastError();
      BOOL Match = (Error == ERROR_NO_MORE_FILES || Error == ERROR_FILE_NOT_FOUND) && Found == Expected;
      if (!Match)
        fprintf(stderr, "Directory contents (%s): expected mask 0x%x, got 0x%x (Win32 %lu)\n",
                Label, Expected, Found, Error);
      return Match;
    }
    for (DWORD Offset = 0;;) {
      const DWORD Header = FIELD_OFFSET(FILE_ID_BOTH_DIR_INFO, FileName);
      const FILE_ID_BOTH_DIR_INFO *Entry = (const void *)(Buffer.Bytes + Offset);
      DWORD Size = Entry->NextEntryOffset ? Entry->NextEntryOffset : sizeof Buffer.Bytes - Offset;
      DWORD Len = Entry->FileNameLength;
      if (Size < Header || Size > sizeof Buffer.Bytes - Offset || Len % sizeof(WCHAR) || Len > Size - Header)
        return FALSE;
      if (!(Len == sizeof(WCHAR) && Entry->FileName[0] == L'.') &&
          !(Len == 2 * sizeof(WCHAR) && !wmemcmp(Entry->FileName, L"..", 2))) {
        UINT I;
        for (I = 0; I != ARRAYSIZE(Names); ++I)
          if (Len == wcslen(Names[I]) * sizeof(WCHAR) && !wmemcmp(Entry->FileName, Names[I], Len / sizeof(WCHAR)))
            break;
        if (I == ARRAYSIZE(Names) || (Found & (1u << I))) {
          fprintf(stderr, "Unexpected or duplicate directory entry (%s): %.*ls\n", Label,
                  (int)(Len / sizeof(WCHAR)), Entry->FileName);
          return FALSE;
        }
        Found |= 1u << I;
      }
      if (!Entry->NextEntryOffset)
        break;
      if (Size % 8 || Size >= sizeof Buffer.Bytes - Offset - Header)
        return FALSE;
      Offset += Size;
    }
  }
  return FALSE;
}

static BOOL CreateRetainedDirectoryEntry(PCWSTR Parent, PCWSTR Name) {
  PWSTR Path = StrCat3(Parent, L"\\", Name);
  if (!Path)
    return FALSE;
  HANDLE File = CreateFileW(Path, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
  free(Path);
  return File != INVALID_HANDLE_VALUE && CloseHandle(File);
}

static NTSTATUS OpenRelativeProbeChild(HANDLE Directory, PCWSTR Leaf, ACCESS_MASK Access,
                                       ULONG Disposition, PHANDLE Child) {
  USHORT Bytes = (USHORT)(wcslen(Leaf) * sizeof(WCHAR));
  UNICODE_STRING Name = {Bytes, Bytes, (PWSTR)Leaf};
  OBJECT_ATTRIBUTES Obj;
  InitializeObjectAttributes(&Obj, &Name, OBJ_CASE_INSENSITIVE, Directory, NULL);
  IO_STATUS_BLOCK Io = {0};
  *Child = INVALID_HANDLE_VALUE;
  return g_NtCreate(Child, Access | SYNCHRONIZE, &Obj, &Io, NULL, FILE_ATTRIBUTE_NORMAL,
                    OVL_SHARE, Disposition, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                    NULL, 0);
}

static BOOL ReadRelativeProbeChild(HANDLE Directory, PCWSTR Leaf, const char *Expected) {
  HANDLE H;
  NTSTATUS Status = OpenRelativeProbeChild(Directory, Leaf, FILE_READ_DATA, FILE_OPEN, &H);
  if (!NT_SUCCESS(Status)) {
    fprintf(stderr, "Relative open for %ls returned NTSTATUS 0x%08lX\n", Leaf, (ULONG)Status);
    return FALSE;
  }
  char Bytes[32];
  DWORD Count;
  BOOL Ok = ReadFile(H, Bytes, sizeof Bytes, &Count, NULL) &&
            Count == strlen(Expected) && !memcmp(Bytes, Expected, Count);
  CloseHandle(H);
  return Ok;
}

static BOOL WriteRelativeProbeChild(HANDLE Directory, PCWSTR Leaf, ULONG Disposition, const char *Content) {
  HANDLE H;
  NTSTATUS Status = OpenRelativeProbeChild(Directory, Leaf, FILE_WRITE_DATA, Disposition, &H);
  if (!NT_SUCCESS(Status)) {
    fprintf(stderr, "Relative write-open for %ls returned NTSTATUS 0x%08lX\n", Leaf, (ULONG)Status);
    return FALSE;
  }
  DWORD Count, Length = (DWORD)strlen(Content);
  BOOL Ok = WriteFile(H, Content, Length, &Count, NULL) && Count == Length;
  CloseHandle(H);
  return Ok;
}

static BOOL RenameProbeChildIntoHeldDirectory(HANDLE SourceDirectory, HANDLE Held) {
  typedef NTSTATUS (NTAPI *SET_PROBE_INFO)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG, FILE_INFORMATION_CLASS);
  static const WCHAR NewName[] = L"root-renamed.txt";
  struct {
    BOOLEAN ReplaceIfExists;
    HANDLE RootDirectory;
    ULONG FileNameLength;
    WCHAR FileName[ARRAYSIZE(NewName)];
  } Info = {0};
  SET_PROBE_INFO SetInfo = (SET_PROBE_INFO)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSetInformationFile");
  if (!SetInfo || !WriteRelativeProbeChild(SourceDirectory, L"incoming.tmp", FILE_CREATE, "relocated-child"))
    return FALSE;
  HANDLE H;
  NTSTATUS Status = OpenRelativeProbeChild(SourceDirectory, L"incoming.tmp", DELETE, FILE_OPEN, &H);
  if (!NT_SUCCESS(Status))
    return FALSE;
  Info.RootDirectory = Held;
  Info.FileNameLength = sizeof NewName - sizeof(WCHAR);
  memcpy(Info.FileName, NewName, Info.FileNameLength);
  IO_STATUS_BLOCK Io = {0};
  Status = SetInfo(H, &Io, &Info, sizeof Info, (FILE_INFORMATION_CLASS)10 /* FileRenameInformation */);
  CloseHandle(H);
  if (!NT_SUCCESS(Status))
    fprintf(stderr, "Rename into retained directory returned NTSTATUS 0x%08lX\n", (ULONG)Status);
  return NT_SUCCESS(Status) && ReadRelativeProbeChild(Held, NewName, "relocated-child");
}

static BOOL TestRetainedRelativeChildren(HANDLE Held) {
  HANDLE H;
  NTSTATUS Status = OpenRelativeProbeChild(Held, L"replacement.txt", FILE_READ_DATA, FILE_OPEN, &H);
  if (NT_SUCCESS(Status))
    CloseHandle(H);
  if (Status != STATUS_OBJECT_NAME_NOT_FOUND && Status != STATUS_OBJECT_PATH_NOT_FOUND) {
    fprintf(stderr, "Relative open of replacement-only child: NTSTATUS 0x%08lX\n", (ULONG)Status);
    return FALSE;
  }

  return ReadRelativeProbeChild(Held, L"first.txt", "first") &&
         WriteRelativeProbeChild(Held, L"arrived.txt", FILE_OPEN, "moved-child") &&
         WriteRelativeProbeChild(Held, L"root-relative.txt", FILE_CREATE, "new-child");
}

static int TestRetainedDirectoryRename(PCWSTR Source, PCWSTR Destination, BOOL MoveParent) {
  PWSTR SourceDir = MoveParent ? StrCat2(Source, L"\\child") : StrDup(Source);
  PWSTR DestinationDir = MoveParent ? StrCat2(Destination, L"\\child") : StrDup(Destination);
  HANDLE Held = SourceDir ? OpenRetainedDirectory(SourceDir) : INVALID_HANDLE_VALUE;
  HANDLE FreshSource = INVALID_HANDLE_VALUE, FreshDestination = INVALID_HANDLE_VALUE;
  int Step = 1;
  if (!SourceDir || !DestinationDir || !LoadEaFunctions() || Held == INVALID_HANDLE_VALUE ||
      !DirectoryContentsMatch(Held, 3, "initial") || !ReadRelativeProbeChild(Held, L"first.txt", "first"))
    goto Done;
  Step = 2;
  if (!MoveFileExW(Source, Destination, MOVEFILE_WRITE_THROUGH)) {
    DWORD Error = GetLastError();
    if (!MoveParent || (Error != ERROR_ACCESS_DENIED && Error != ERROR_SHARING_VIOLATION) ||
        GetFileAttributesW(Source) == INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(Destination) != INVALID_FILE_ATTRIBUTES ||
        !DirectoryContentsMatch(Held, 3, "blocked parent rename"))
      goto Done;
    CloseHandle(Held);
    Held = INVALID_HANDLE_VALUE;
    if (MoveFileExW(Source, Destination, MOVEFILE_WRITE_THROUGH)) {
      FreshDestination = OpenRetainedDirectory(DestinationDir);
      if (FreshDestination != INVALID_HANDLE_VALUE &&
          DirectoryContentsMatch(FreshDestination, 3, "parent rename after release") &&
          ReadRelativeProbeChild(FreshDestination, L"first.txt", "first"))
        Step = 50; /* Distinct observed behavior, compared with native NTFS. */
    }
    goto Done;
  }
  if (!CreateDirectoryW(Source, NULL) || (MoveParent && !CreateDirectoryW(SourceDir, NULL)) ||
      !CreateRetainedDirectoryEntry(SourceDir, L"replacement.txt") ||
      !CreateRetainedDirectoryEntry(DestinationDir, L"arrived.txt"))
    goto Done;
  Step = 3;
  FreshSource = OpenRetainedDirectory(SourceDir);
  FreshDestination = OpenRetainedDirectory(DestinationDir);
  if (FreshSource == INVALID_HANDLE_VALUE || FreshDestination == INVALID_HANDLE_VALUE ||
      !DirectoryContentsMatch(FreshSource, 8, "fresh old name") ||
      !DirectoryContentsMatch(FreshDestination, 7, "fresh destination"))
    goto Done;
  Step = 4;
  /* The new child was added after the first enumeration, so cached old results cannot pass. */
  if (!DirectoryContentsMatch(Held, 7, "retained after rename"))
    goto Done;
  Step = 5;
  if (!TestRetainedRelativeChildren(Held))
    goto Done;
  Step = 6;
  if (RenameProbeChildIntoHeldDirectory(FreshSource, Held))
    Step = 0;
Done:
  if (Step && Step != 50)
    fprintf(stderr, "Retained directory rename failed at step %d: Win32 %lu\n", Step, GetLastError());
  if (FreshDestination != INVALID_HANDLE_VALUE)
    CloseHandle(FreshDestination);
  if (FreshSource != INVALID_HANDLE_VALUE)
    CloseHandle(FreshSource);
  if (Held != INVALID_HANDLE_VALUE)
    CloseHandle(Held);
  free(SourceDir);
  free(DestinationDir);
  return Step;
}
