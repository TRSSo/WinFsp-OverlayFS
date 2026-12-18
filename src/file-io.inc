/* Requests with no SYNCHRONIZE use an overlapped handle and their own event. */
static NTSTATUS TransferData(OVL_DESC *Desc, BOOLEAN Write, PVOID Buffer,
                             UINT64 Offset, ULONG Length, PULONG Transferred) {
  OVERLAPPED Ov = {0};
  Ov.Offset = (DWORD)Offset;
  Ov.OffsetHigh = (DWORD)(Offset >> 32);
  if (!(Desc->GrantedAccess & SYNCHRONIZE)) {
    Ov.hEvent = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!Ov.hEvent)
      return W32Err(GetLastError());
  }
  BOOL Ok = Write ? WriteFile(Desc->Handle, Buffer, Length, Transferred, &Ov)
                  : ReadFile(Desc->Handle, Buffer, Length, Transferred, &Ov);
  DWORD Error = Ok ? ERROR_SUCCESS : GetLastError();
  if (Error == ERROR_IO_PENDING) {
    Ok = GetOverlappedResult(Desc->Handle, &Ov, Transferred, TRUE);
    Error = Ok ? ERROR_SUCCESS : GetLastError();
  }
  if (Ov.hEvent)
    CloseHandle(Ov.hEvent);
  return W32Err(Error);
}

/* 读取文件数据 */
static NTSTATUS OvlRead(FSP_FILE_SYSTEM *Fs, PVOID FileContext, PVOID Buffer,
                        UINT64 Offset, ULONG Length, PULONG PBytesTransferred) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  if (!Desc->LazyWrite)
    return TransferData(Desc, FALSE, Buffer, Offset, Length, PBytesTransferred);
  AcquireSRWLockShared(&Desc->LazyWriteLock);
  NTSTATUS R = TransferData(Desc, FALSE, Buffer, Offset, Length, PBytesTransferred);
  ReleaseSRWLockShared(&Desc->LazyWriteLock);
  return R;
}

/* 写入文件数据 */
static NTSTATUS OvlWrite(FSP_FILE_SYSTEM *Fs, PVOID FileContext, PVOID Buffer,
                         UINT64 Offset, ULONG Length, BOOLEAN WriteToEndOfFile,
                         BOOLEAN ConstrainedIo, PULONG PBytesTransferred,
                         FSP_FSCTL_FILE_INFO *FileInfo) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  *PBytesTransferred = 0;
  if (Length == 0)
    return GetFileInfoFromHandle(Desc->Handle, FileInfo);

  if (Desc->LazyWrite) {
    NTSTATUS R = EnsureUpperWritable(Desc);
    if (!NT_SUCCESS(R))
      return R;
  }

  if (ConstrainedIo) {
    LARGE_INTEGER fs;
    if (!GetFileSizeEx(Desc->Handle, &fs))
      return W32Err(GetLastError());
    if (WriteToEndOfFile || Offset >= (UINT64)fs.QuadPart)
      return GetFileInfoFromHandle(Desc->Handle, FileInfo);
    UINT64 Remaining = (UINT64)fs.QuadPart - Offset;
    if (Length > Remaining)
      Length = (ULONG)Remaining;
  } else if (WriteToEndOfFile)
    Offset = (UINT64)-1; /* Let the backing filesystem resolve EOF at write time. */

  NTSTATUS R = TransferData(Desc, TRUE, Buffer, Offset, Length, PBytesTransferred);
  if (!NT_SUCCESS(R))
    return R;
  return GetFileInfoFromHandle(Desc->Handle, FileInfo);
}

/* 刷新文件缓冲区到磁盘 */
static NTSTATUS OvlFlush(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                         FSP_FSCTL_FILE_INFO *FileInfo) {
  (void)Fs;
  if (!FileContext)
    return STATUS_SUCCESS; /* WinFsp 已刷新挂载缓存；不另行刷新整个宿主卷。 */
  OVL_DESC *Desc = FileContext;
  if (Desc->LazyWrite)
    AcquireSRWLockShared(&Desc->LazyWriteLock);
  NTSTATUS R = STATUS_SUCCESS;
  if ((!Desc->LazyWrite || Desc->UpperExists) && !FlushFileBuffers(Desc->Handle))
    R = W32Err(GetLastError());
  if (NT_SUCCESS(R))
    R = GetFileInfoFromHandle(Desc->Handle, FileInfo);
  if (Desc->LazyWrite)
    ReleaseSRWLockShared(&Desc->LazyWriteLock);
  return R;
}

