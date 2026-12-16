typedef struct {
  HANDLE Directory;
  OVERLAPPED Request;
  DWORD Buffer[4096];
  BOOL Pending;
} NOTIFY_PROBE;

static BOOL ArmDirectoryNotify(NOTIFY_PROBE *Watch) {
  HANDLE Event = Watch->Request.hEvent;
  ZeroMemory(&Watch->Request, sizeof Watch->Request);
  Watch->Request.hEvent = Event;
  ResetEvent(Event);
  Watch->Pending = ReadDirectoryChangesW(
      Watch->Directory, Watch->Buffer, sizeof Watch->Buffer, TRUE,
      FILE_NOTIFY_CHANGE_FILE_NAME | FILE_NOTIFY_CHANGE_DIR_NAME |
      FILE_NOTIFY_CHANGE_LAST_WRITE | FILE_NOTIFY_CHANGE_SIZE,
      NULL, &Watch->Request, NULL);
  if (!Watch->Pending)
    fprintf(stderr, "Cannot arm directory watcher: Win32 %lu\n", GetLastError());
  return Watch->Pending;
}

static VOID CancelDirectoryNotify(NOTIFY_PROBE *Watch) {
  if (Watch->Pending) {
    DWORD Ignored;
    CancelIoEx(Watch->Directory, &Watch->Request);
    GetOverlappedResult(Watch->Directory, &Watch->Request, &Ignored, TRUE);
    Watch->Pending = FALSE;
  }
}

static BOOL ExpectDirectoryNotify(NOTIFY_PROBE *Watch, PCWSTR Expected, DWORD Action) {
  ULONGLONG Deadline = GetTickCount64() + 4000;
  BOOL Seen = FALSE;
  while (GetTickCount64() < Deadline) {
    DWORD Wait = WaitForSingleObject(Watch->Request.hEvent, Seen ? 120 : 100);
    if (Wait == WAIT_TIMEOUT) {
      if (!Seen)
        continue;
      CancelDirectoryNotify(Watch);
      return TRUE;
    }
    if (Wait != WAIT_OBJECT_0)
      return FALSE;
    DWORD Bytes = 0;
    BOOL Ok = GetOverlappedResult(Watch->Directory, &Watch->Request, &Bytes, FALSE);
    Watch->Pending = FALSE;
    if (!Ok || !Bytes || Bytes > sizeof Watch->Buffer) {
      fprintf(stderr, "Invalid or overflowed directory notification batch: bytes=%lu, Win32 %lu\n",
              Bytes, Ok ? 0 : GetLastError());
      return FALSE;
    }
    for (DWORD Offset = 0;;) {
      const DWORD Header = FIELD_OFFSET(FILE_NOTIFY_INFORMATION, FileName);
      if (Bytes - Offset < Header)
        return FALSE;
      const FILE_NOTIFY_INFORMATION *Info = (const void *)((const BYTE *)Watch->Buffer + Offset);
      WCHAR Name[1024];
      DWORD Len = Info->FileNameLength;
      if (Len % sizeof(WCHAR) || Len >= sizeof Name || Len > Bytes - Offset - Header)
        return FALSE;
      memcpy(Name, Info->FileName, Len);
      Name[Len / sizeof(WCHAR)] = L'\0';
      printf("Directory notification %lu: %ls\n", Info->Action, Name);

      if (wcsstr(Name, L"\xF03A" L"copy-up" L"\xF02E") ||
          wcsstr(Name, L"\xF03A" L"whiteout" L"\xF02E")) {
        fprintf(stderr, "Internal OverlayFS path reported to watcher: %ls\n", Name);
        return FALSE;
      }
      if (!_wcsicmp(Name, Expected) &&
          (Info->Action == Action ||
           (Action == FILE_ACTION_RENAMED_NEW_NAME &&
            (Info->Action == FILE_ACTION_ADDED || Info->Action == FILE_ACTION_MODIFIED))))
        Seen = TRUE;
      DWORD Next = Info->NextEntryOffset;
      if (!Next)
        break;
      if (Next < Header + Len || Next % sizeof(DWORD) || Next >= Bytes - Offset)
        return FALSE;
      Offset += Next;
    }
    if (!ArmDirectoryNotify(Watch))
      return FALSE;
  }
  fprintf(stderr, "No matching directory change (action %lu) for %ls\n", Action, Expected);
  return FALSE;
}

static BOOL WriteWatchedFile(PCWSTR Path, DWORD Disposition, const char *Value) {
  HANDLE File = CreateFileW(Path, GENERIC_WRITE, OVL_SHARE, NULL, Disposition, FILE_ATTRIBUTE_NORMAL, NULL);
  if (File == INVALID_HANDLE_VALUE)
    return FALSE;
  DWORD Bytes, Length = (DWORD)strlen(Value);
  BOOL Ok = WriteFile(File, Value, Length, &Bytes, NULL) && Bytes == Length && FlushFileBuffers(File);
  DWORD Error = Ok ? ERROR_SUCCESS : GetLastError();
  CloseHandle(File);
  SetLastError(Error);
  return Ok;
}

static int TestDirectoryNotifications(PCWSTR Root, PCWSTR Folder) {
  WCHAR Edit[MAX_PATH], Config[MAX_PATH], Temp[MAX_PATH], Remove[MAX_PATH], FinalName[MAX_PATH], DeletedName[MAX_PATH], EditName[MAX_PATH];
  PCWSTR Separator = Root[wcslen(Root) - 1] == L'\\' ? L"" : L"\\";
  if (swprintf_s(EditName, ARRAYSIZE(EditName), L"%ls\\edited.ini", Folder) < 0 ||
      swprintf_s(FinalName, ARRAYSIZE(FinalName), L"%ls\\replaced.ini", Folder) < 0 ||
      swprintf_s(DeletedName, ARRAYSIZE(DeletedName), L"%ls\\deleted.ini", Folder) < 0 ||
      swprintf_s(Edit, ARRAYSIZE(Edit), L"%ls%ls%ls", Root, Separator, EditName) < 0 ||
      swprintf_s(Config, ARRAYSIZE(Config), L"%ls%ls%ls", Root, Separator, FinalName) < 0 ||
      swprintf_s(Remove, ARRAYSIZE(Remove), L"%ls%ls%ls", Root, Separator, DeletedName) < 0 ||
      swprintf_s(Temp, ARRAYSIZE(Temp), L"%ls%ls%ls\\editor.tmp", Root, Separator, Folder) < 0)
    return 1;

  NOTIFY_PROBE Watch = {0};
  Watch.Directory = CreateFileW(Root, FILE_LIST_DIRECTORY, OVL_SHARE, NULL, OPEN_EXISTING,
                                FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OVERLAPPED, NULL);
  Watch.Request.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
  int Result = 2;
  if (Watch.Directory == INVALID_HANDLE_VALUE || !Watch.Request.hEvent)
    goto Done;

  Result = 3;
  if (!ArmDirectoryNotify(&Watch) || !WriteWatchedFile(Edit, TRUNCATE_EXISTING, "edited-by-watcher-probe") ||
      !ExpectDirectoryNotify(&Watch, EditName, FILE_ACTION_MODIFIED))
    goto Done;

  Result = 4;
  if (!ArmDirectoryNotify(&Watch) || !WriteWatchedFile(Temp, CREATE_NEW, "new-config-from-temp") ||
      !MoveFileExW(Temp, Config, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) ||
      !ExpectDirectoryNotify(&Watch, FinalName, FILE_ACTION_RENAMED_NEW_NAME))
    goto Done;

  Result = 5;
  if (!ArmDirectoryNotify(&Watch) || !DeleteFileW(Remove) ||
      !ExpectDirectoryNotify(&Watch, DeletedName, FILE_ACTION_REMOVED))
    goto Done;
  Result = 0;
Done:
  if (Result)
    fprintf(stderr, "Directory watcher failed at step %d: Win32 %lu\n", Result, GetLastError());
  CancelDirectoryNotify(&Watch);
  if (Watch.Request.hEvent)
    CloseHandle(Watch.Request.hEvent);
  if (Watch.Directory != INVALID_HANDLE_VALUE)
    CloseHandle(Watch.Directory);
  return Result;
}
