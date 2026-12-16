/* A stream handle and a second file at the old name must stay separate. */
static BOOL StreamIdentityCreate(PCWSTR Path, CHAR Byte) {
  HANDLE H = CreateFileW(Path, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW, 0, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return FALSE;
  DWORD Bytes;
  BOOL Ok = WriteFile(H, &Byte, 1, &Bytes, NULL) && Bytes == 1;
  CloseHandle(H);
  return Ok;
}

static BOOL StreamIdentityInventory(HANDLE H, PCWSTR Present, PCWSTR Absent) {
  PVOID List = NULL;
  DWORD Capacity = 0;
  NTSTATUS R = QueryBackingStreams(H, &List, &Capacity);
  BOOL Found = FALSE, Foreign = FALSE;
  DWORD Header = FIELD_OFFSET(FILE_STREAM_INFO, StreamName);
  DWORD Want = (DWORD)(wcslen(Present) * sizeof(WCHAR));
  DWORD NotWanted = (DWORD)(wcslen(Absent) * sizeof(WCHAR));
  if (NT_SUCCESS(R) && List) {
    for (DWORD Offset = 0; Offset <= Capacity && Capacity - Offset >= Header;) {
      const FILE_STREAM_INFO *Info = (const void *)((const BYTE *)List + Offset);
      DWORD N = Info->StreamNameLength;
      DWORD Span = Info->NextEntryOffset ? Info->NextEntryOffset : Capacity - Offset;
      if (Span < Header || Span > Capacity - Offset || N > Span - Header)
        break;
      if (N == Want && !memcmp(Info->StreamName, Present, N) && Info->StreamSize.QuadPart == 1)
        Found = TRUE;
      if (N == NotWanted && !memcmp(Info->StreamName, Absent, N))
        Foreign = TRUE;
      if (!Info->NextEntryOffset)
        break;
      Offset += Span;
    }
  }
  free(List);
  if (!Found || Foreign)
    fprintf(stderr, "Open ADS inventory expected %ls, not %ls: status=%08lX found=%d foreign=%d\n",
            Present, Absent, (ULONG)R, Found, Foreign);
  return Found && !Foreign;
}

static int TestStreamHandleIdentity(PCWSTR Root, PCWSTR Backing, BOOL Rename) {
  PWSTR Base = StrCat2(Root, L"\\base.bin");
  PWSTR BackingBase = StrCat2(Backing, L"\\base.bin");
  PWSTR Moved = StrCat2(Backing, L"\\moved.bin");
  PWSTR Payload = Base ? StrCat2(Base, L":payload") : NULL;
  PWSTR Before = Base ? StrCat2(Base, L":before") : NULL;
  PWSTR NewPayload = BackingBase ? StrCat2(BackingBase, L":payload") : NULL;
  PWSTR After = BackingBase ? StrCat2(BackingBase, L":after") : NULL;
  HANDLE Old = INVALID_HANDLE_VALUE, Fresh = INVALID_HANDLE_VALUE;
  int Step = 1;
  if (!Base || !BackingBase || !Moved || !Payload || !Before || !NewPayload || !After ||
      !CreateDirectoryW(Root, NULL) ||
      !StreamIdentityCreate(Base, 'b') || !StreamIdentityCreate(Payload, 'o') ||
      !StreamIdentityCreate(Before, '1'))
    goto Done;

  Step = 2;
  Old = CreateFileW(Payload, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
  if (Old == INVALID_HANDLE_VALUE)
    goto Done;
  /* WinFsp rejects the normal rename when an ADS handle is live. For the
     NTFS control, move the object on its backing FS, not through WinFsp. */
  if (Rename) {
    if (!MoveFileExW(BackingBase, Moved, 0))
      goto Done;
    Step = 3;
    if (!StreamIdentityCreate(BackingBase, 'b') || !StreamIdentityCreate(NewPayload, 'n') ||
        !StreamIdentityCreate(After, '2'))
      goto Done;
    Fresh = CreateFileW(NewPayload, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, 0, NULL);
    if (Fresh == INVALID_HANDLE_VALUE ||
        !StreamIdentityInventory(Fresh, L":after:$DATA", L":before:$DATA"))
      goto Done;
  }

  Step = 4;
  CHAR Byte;
  DWORD Bytes;
  if (!ReadFile(Old, &Byte, 1, &Bytes, NULL) || Bytes != 1 || Byte != 'o' ||
      !StreamIdentityInventory(Old, L":before:$DATA", L":after:$DATA"))
    goto Done;
  Step = 0;

Done:
  if (Step)
    fprintf(stderr, "Stream handle identity %ls: step=%d Win32=%lu\n", Root, Step, GetLastError());
  if (Fresh != INVALID_HANDLE_VALUE) CloseHandle(Fresh);
  if (Old != INVALID_HANDLE_VALUE) CloseHandle(Old);
  free(After);
  free(NewPayload);
  free(Before);
  free(Payload);
  free(Moved);
  free(BackingBase);
  free(Base);
  return Step;
}
