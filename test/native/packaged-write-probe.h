/* Use real mounted Win32 requests, not an injected copy-up callback. */
static int TestBoundedWrite(PCWSTR Path) {
  static BYTE Chunk[32768];
  HANDLE File = CreateFileW(Path, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
  if (File == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "Cannot create limit fixture: Win32 %lu\n", GetLastError());
    return 1;
  }

  DWORD Error = ERROR_SUCCESS, Count, Written = 0;
  for (unsigned I = 0; I != 4; ++I) {
    if (!WriteFile(File, Chunk, sizeof Chunk, &Count, NULL)) {
      Error = GetLastError();
      break;
    }
    if (Count != sizeof Chunk)
      break;
    Written += Count;
  }
  CloseHandle(File);
  printf("Bounded write: %lu bytes completed before Win32 %lu\n", Written, Error);
  return Written > 0 && Error == ERROR_DISK_FULL ? 0 : 2;
}

static int TestBoundedCopyUp(PCWSTR Path) {
  HANDLE File = CreateFileW(Path, GENERIC_WRITE, OVL_SHARE, NULL, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, NULL);
  DWORD Error = File == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
  if (File != INVALID_HANDLE_VALUE)
    CloseHandle(File);
  printf("Bounded lower write-open: Win32 %lu\n", Error);
  return Error == ERROR_DISK_FULL ? 0 : 3;
}

static int TestRetrySmallSave(PCWSTR Temp, PCWSTR Target) {
  static const char Bytes[] = "saved-after-limit";
  if (!DeleteFileW(Temp)) {
    fprintf(stderr, "Cannot remove failed save temp: Win32 %lu\n", GetLastError());
    return 1;
  }
  HANDLE File = CreateFileW(Temp, GENERIC_WRITE, OVL_SHARE, NULL, CREATE_NEW,
                            FILE_ATTRIBUTE_NORMAL, NULL);
  if (File == INVALID_HANDLE_VALUE)
    return 2;
  DWORD Count;
  BOOL Ok = WriteFile(File, Bytes, sizeof Bytes - 1, &Count, NULL) &&
            Count == sizeof Bytes - 1 && FlushFileBuffers(File);
  CloseHandle(File);
  if (!Ok || !MoveFileExW(Temp, Target, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
    fprintf(stderr, "Cannot retry small config save: Win32 %lu\n", GetLastError());
    return 3;
  }
  return 0;
}

/* Gates are host kernel events; no synchronization file touches the mount. */
static int TestFirstWriter(PCWSTR Path, PCWSTR Gate, PCWSTR Ready, PCWSTR Opened,
                           PCWSTR WriteGate, BOOL Last) {
  HANDLE Start = OpenEventW(SYNCHRONIZE, FALSE, Gate);
  HANDLE Before = OpenEventW(EVENT_MODIFY_STATE, FALSE, Ready);
  HANDLE After = OpenEventW(EVENT_MODIFY_STATE, FALSE, Opened);
  HANDLE Write = OpenEventW(SYNCHRONIZE, FALSE, WriteGate);
  HANDLE File = INVALID_HANDLE_VALUE;
  int Result = 1;
  if (!Start || !Before || !After || !Write || !SetEvent(Before) ||
      WaitForSingleObject(Start, 15000) != WAIT_OBJECT_0)
    goto Done;
  Result = 2;
  File = CreateFileW(Path, GENERIC_WRITE, OVL_SHARE, NULL, OPEN_EXISTING,
                     FILE_ATTRIBUTE_NORMAL, NULL);
  if (File == INVALID_HANDLE_VALUE || !SetEvent(After) ||
      WaitForSingleObject(Write, 15000) != WAIT_OBJECT_0)
    goto Done;
  Result = 3;
  LARGE_INTEGER Offset;
  DWORD Count;
  char Byte = Last ? 'R' : 'L';
  Offset.QuadPart = Last ? 1048575 : 0;
  if (SetFilePointerEx(File, Offset, NULL, FILE_BEGIN) &&
      WriteFile(File, &Byte, 1, &Count, NULL) && Count == 1 && FlushFileBuffers(File))
    Result = 0;
Done:
  if (Result)
    fprintf(stderr, "First writer (%s) failed at %d: Win32 %lu\n", Last ? "right" : "left", Result, GetLastError());
  if (File != INVALID_HANDLE_VALUE)
    CloseHandle(File);
  if (Write)
    CloseHandle(Write);
  if (After)
    CloseHandle(After);
  if (Before)
    CloseHandle(Before);
  if (Start)
    CloseHandle(Start);
  return Result;
}

static int TestLockedSave(PCWSTR Temp, PCWSTR Target, PCWSTR Backup, PCWSTR Mode) {
  BOOL Ok = Backup ?
      ReplaceFileW(Target, Temp, Backup, 0, NULL, NULL) :
      MoveFileExW(Temp, Target, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH);
  DWORD Error = Ok ? ERROR_SUCCESS : GetLastError();
  printf("Config publication via %s: Win32 %lu\n", Backup ? "ReplaceFileW" : "MoveFileExW", Error);
  /* MoveFileExW can translate a busy destination into ACCESS_DENIED (including on NTFS).
   * The caller verifies no publication before retrying without the conflicting handle. */
  if (!wcscmp(Mode, L"observe"))
    return (int)Error;
  return !wcscmp(Mode, L"blocked") ?
      (Error != ERROR_SHARING_VIOLATION && Error != ERROR_ACCESS_DENIED) : !Ok;
}
