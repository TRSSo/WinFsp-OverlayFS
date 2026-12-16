static int TestHoldSharedFileRange(PCWSTR Path, PCWSTR ReadyName, PCWSTR ReleaseName) {
  HANDLE File = CreateFileW(Path, GENERIC_READ, OVL_SHARE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
  HANDLE Ready = OpenEventW(EVENT_MODIFY_STATE, FALSE, ReadyName);
  HANDLE Release = OpenEventW(SYNCHRONIZE, FALSE, ReleaseName);
  OVERLAPPED Range = {0};
  BOOL Ok = File != INVALID_HANDLE_VALUE && Ready && Release &&
            LockFileEx(File, LOCKFILE_FAIL_IMMEDIATELY, 0, 16, 0, &Range) &&
            SetEvent(Ready) && WaitForSingleObject(Release, 30000) == WAIT_OBJECT_0 &&
            UnlockFileEx(File, 0, 16, 0, &Range);
  if (!Ok)
    fprintf(stderr, "Range lock holder failed: Win32 %lu\n", GetLastError());
  if (Release)
    CloseHandle(Release);
  if (Ready)
    CloseHandle(Ready);
  if (File != INVALID_HANDLE_VALUE)
    CloseHandle(File);
  return !Ok;
}

static BOOL WriteRangeProbeByte(HANDLE File, LONGLONG Position, char Byte) {
  LARGE_INTEGER Offset;
  DWORD Count;
  Offset.QuadPart = Position;
  if (!SetFilePointerEx(File, Offset, NULL, FILE_BEGIN) || !WriteFile(File, &Byte, 1, &Count, NULL))
    return FALSE;
  if (Count == 1)
    return TRUE;
  SetLastError(ERROR_WRITE_FAULT);
  return FALSE;
}

static int TestWriteAgainstSharedRange(PCWSTR Path, BOOL Held) {
  HANDLE File = CreateFileW(Path, GENERIC_READ | GENERIC_WRITE, OVL_SHARE, NULL, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH, NULL);
  if (File == INVALID_HANDLE_VALUE) {
    fprintf(stderr, "Cannot open a range writer: Win32 %lu\n", GetLastError());
    return 1;
  }

  OVERLAPPED Range = {0};
  BOOL Exclusive = LockFileEx(File, LOCKFILE_FAIL_IMMEDIATELY | LOCKFILE_EXCLUSIVE_LOCK, 0, 16, 0, &Range);
  DWORD LockStatus = Exclusive ? ERROR_SUCCESS : GetLastError();
  BOOL Ok;
  if (Held) {
    BOOL OverlapWritten = WriteRangeProbeByte(File, 0, 'X');
    DWORD WriteStatus = OverlapWritten ? ERROR_SUCCESS : GetLastError();
    printf("Shared lower range: competing exclusive lock Win32 %lu; overlapping write Win32 %lu\n",
           LockStatus, WriteStatus);
    Ok = LockStatus == ERROR_LOCK_VIOLATION && WriteStatus == ERROR_LOCK_VIOLATION &&
         WriteRangeProbeByte(File, 32, 'D');
  } else {
    printf("Released range: exclusive lock Win32 %lu\n", LockStatus);
    Ok = Exclusive && WriteRangeProbeByte(File, 0, 'W');
  }
  if (Ok)
    Ok = FlushFileBuffers(File);
  if (Exclusive)
    Ok = UnlockFileEx(File, 0, 16, 0, &Range) && Ok;
  if (!Ok)
    fprintf(stderr, "Unexpected range lock or write result: Win32 %lu\n", GetLastError());
  CloseHandle(File);
  return Ok ? 0 : 2;
}
