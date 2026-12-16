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
