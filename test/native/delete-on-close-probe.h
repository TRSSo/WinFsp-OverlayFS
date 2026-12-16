static HANDLE OpenDeleteOnCloseMarker(PCWSTR Path) {
  return CreateFileW(Path, GENERIC_WRITE | DELETE, OVL_SHARE, NULL, CREATE_NEW,
                     FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, NULL);
}

static int TestHoldDeleteOnClose(PCWSTR Path, PCWSTR ReadyName, BOOL Existing) {
  HANDLE Ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, ReadyName);
  HANDLE File = Existing ?
      CreateFileW(Path, GENERIC_READ | DELETE, OVL_SHARE, NULL, OPEN_EXISTING,
                  FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, NULL) :
      OpenDeleteOnCloseMarker(Path);
  if (File != INVALID_HANDLE_VALUE && Ready) {
    if (SetEvent(Ready))
      Sleep(30000); /* Parent terminates this process at the verified barrier. */
  }
  fprintf(stderr, "Delete-on-close holder did not reach or remain at its barrier: Win32 %lu\n", GetLastError());
  if (File != INVALID_HANDLE_VALUE)
    CloseHandle(File);
  if (Ready)
    CloseHandle(Ready);
  return 1;
}

static int TestClaimDeleteOnCloseMarker(PCWSTR Path, BOOL ExpectBusy) {
  HANDLE File = OpenDeleteOnCloseMarker(Path);
  DWORD Error = File == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
  if (File != INVALID_HANDLE_VALUE)
    CloseHandle(File);
  printf("Delete-on-close marker claim: Win32 %lu\n", Error);
  return ExpectBusy ?
      !(Error == ERROR_FILE_EXISTS || Error == ERROR_ALREADY_EXISTS ||
        Error == ERROR_SHARING_VIOLATION || Error == ERROR_ACCESS_DENIED) : Error != ERROR_SUCCESS;
}

static int TestDeleteOnCloseMissing(PCWSTR Path) {
  HANDLE File = CreateFileW(Path, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, NULL);
  DWORD Error = File == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
  if (File != INVALID_HANDLE_VALUE)
    CloseHandle(File);
  if (Error == ERROR_FILE_NOT_FOUND || Error == ERROR_PATH_NOT_FOUND)
    return 0;
  fprintf(stderr, "Expected missing delete-on-close name, got Win32 %lu\n", Error);
  return 1;
}
