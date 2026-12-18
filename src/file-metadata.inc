static BOOLEAN AddStreamRecord(PVOID Buffer, ULONG Length, PULONG Transferred,
                                PCWSTR Name, SIZE_T Characters,
                                UINT64 Size, UINT64 Allocation) {
  union {
    FSP_FSCTL_STREAM_INFO Info;
    BYTE Data[sizeof(FSP_FSCTL_STREAM_INFO) + OVL_MAX_COMPONENT * sizeof(WCHAR)];
  } Record = {0};
  if (Characters > OVL_MAX_COMPONENT)
    return FALSE;
  Record.Info.Size = (UINT16)(sizeof(FSP_FSCTL_STREAM_INFO) + Characters * sizeof(WCHAR));
  Record.Info.StreamSize = Size;
  Record.Info.StreamAllocationSize = Allocation;
  if (Characters)
    memcpy(Record.Info.StreamNameBuf, Name, Characters * sizeof(WCHAR));
  return FspFileSystemAddStreamInfo(&Record.Info, Buffer, Length, Transferred);
}

static NTSTATUS OvlGetStreamInfo(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                                 PVOID Buffer, ULONG Length, PULONG Transferred) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  *Transferred = 0;
  BOOLEAN OnDirectory = Desc->IsDirectory || Desc->StreamOnDirectory;
  if (Desc->IsLink || (OnDirectory && !Desc->UpperExists && !g_LowerHasStreams)) {
    FspFileSystemAddStreamInfo(NULL, Buffer, Length, Transferred);
    return STATUS_SUCCESS;
  }
  if (!Desc->UpperExists && !g_LowerHasStreams) {
    FSP_FSCTL_FILE_INFO Info;
    NTSTATUS R = GetFileInfoFromHandle(Desc->Handle, &Info);
    if (!NT_SUCCESS(R))
      return R;
    if (AddStreamRecord(Buffer, Length, Transferred, NULL, 0,
                        Info.FileSize, Info.AllocationSize))
      FspFileSystemAddStreamInfo(NULL, Buffer, Length, Transferred);
    return STATUS_SUCCESS;
  }

  /* FileStreamInfo enumerates the owning file through either its main
     handle or an ADS handle. A pathname reopen could select a different
     file after rename or reuse of the old name. */
  PVOID List;
  DWORD Capacity;
  NTSTATUS R = QueryBackingStreams(Desc->Handle, &List, &Capacity);
  if (!NT_SUCCESS(R))
    return R;

  if (!List) {
    FspFileSystemAddStreamInfo(NULL, Buffer, Length, Transferred);
    return STATUS_SUCCESS;
  }
  const DWORD Header = FIELD_OFFSET(FILE_STREAM_INFO, StreamName);
  for (DWORD Offset = 0;;) {
    if (Capacity - Offset < Header) {
      R = STATUS_IO_DEVICE_ERROR;
      break;
    }
    const FILE_STREAM_INFO *Info = (const void *)((const BYTE *)List + Offset);
    DWORD Entry = Info->NextEntryOffset ? Info->NextEntryOffset : Capacity - Offset;
    DWORD NameSize = Info->StreamNameLength;
    if (Entry < Header || Entry > Capacity - Offset || NameSize > Entry - Header ||
        NameSize % sizeof(WCHAR) || (Info->NextEntryOffset && Entry % sizeof(DWORD))) {
      R = STATUS_IO_DEVICE_ERROR;
      break;
    }
    const SIZE_T Decoration = ARRAYSIZE(L"::$DATA") - 1;
    SIZE_T Chars = NameSize / sizeof(WCHAR);
    if (Chars >= Decoration && (!OnDirectory || Chars > Decoration) &&
        Info->StreamName[0] == L':' &&
        !_wcsnicmp(Info->StreamName + Chars - 6, L":$DATA", 6)) {
      if (!AddStreamRecord(Buffer, Length, Transferred, Info->StreamName + 1,
                           Chars - Decoration, Info->StreamSize.QuadPart,
                           Info->StreamAllocationSize.QuadPart))
        break;
    }
    if (!Info->NextEntryOffset) {
      FspFileSystemAddStreamInfo(NULL, Buffer, Length, Transferred);
      break;
    }
    Offset += Entry;
  }
  free(List);
  return R;
}

/* 获取文件基本信息 */
static NTSTATUS OvlGetFileInfo(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                               FSP_FSCTL_FILE_INFO *FileInfo) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  NTSTATUS R = GetFileInfoFromHandle(Desc->Handle, FileInfo);
  if (NT_SUCCESS(R) && Desc->IsStream)
    FileInfo->FileAttributes &= ~FILE_ATTRIBUTE_DIRECTORY;
  return R;
}

/* EA calls have no per-call completion event. Reopen asynchronous
   descriptors synchronously on the same object, with only the EA right. */
static HANDLE OpenEaHandle(const OVL_DESC *Desc, DWORD Access) {
  if (Desc->GrantedAccess & SYNCHRONIZE)
    return Desc->Handle;
  return ReOpenFile(Desc->Handle, Access | SYNCHRONIZE, OVL_SHARE,
                    Desc->IsDirectory ? FILE_FLAG_BACKUP_SEMANTICS : 0);
}

static NTSTATUS OvlGetEa(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                         PFILE_FULL_EA_INFORMATION Ea, ULONG Capacity, PULONG Bytes) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  *Bytes = 0;
  if (Desc->IsLink || Desc->IsStream)
    return STATUS_INVALID_DEVICE_REQUEST;
  if (!(Desc->GrantedAccess & FILE_READ_EA))
    return STATUS_ACCESS_DENIED;
  if (!Desc->UpperExists && !g_LowerHasEas)
    return STATUS_SUCCESS;
  HANDLE H = OpenEaHandle(Desc, FILE_READ_EA);
  if (H == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  NTSTATUS R = QueryBackingEas(H, Ea, Capacity, Bytes);
  if (H != Desc->Handle)
    CloseHandle(H);
  return R;
}

static NTSTATUS OvlSetEa(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                         PFILE_FULL_EA_INFORMATION Ea, ULONG Length,
                         FSP_FSCTL_FILE_INFO *Info) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  if (Desc->IsLink || Desc->IsStream)
    return STATUS_INVALID_DEVICE_REQUEST;
  if (!(Desc->GrantedAccess & FILE_WRITE_EA))
    return STATUS_ACCESS_DENIED;
  NTSTATUS R = EnsureUpperWritable(Desc);
  if (!NT_SUCCESS(R))
    return R;
  HANDLE H = OpenEaHandle(Desc, FILE_WRITE_EA);
  if (H == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  R = SetBackingEas(H, Ea, Length);
  if (H != Desc->Handle)
    CloseHandle(H);
  return NT_SUCCESS(R) ? GetFileInfoFromHandle(Desc->Handle, Info) : R;
}

/* 设置文件基本属性 (时间戳、文件属性) */
static NTSTATUS OvlSetBasicInfo(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                                UINT32 FileAttributes, UINT64 CreationTime,
                                UINT64 LastAccessTime, UINT64 LastWriteTime,
                                UINT64 ChangeTime,
                                FSP_FSCTL_FILE_INFO *FileInfo) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  NTSTATUS R = EnsureUpperWritable(Desc);
  if (!NT_SUCCESS(R))
    return R;

  if (FileAttributes != INVALID_FILE_ATTRIBUTES || CreationTime || LastAccessTime ||
      LastWriteTime || ChangeTime) {
    FILE_BASIC_INFO Basic = {0};
    Basic.FileAttributes = FileAttributes != INVALID_FILE_ATTRIBUTES
                               ? (FileAttributes ? FileAttributes : FILE_ATTRIBUTE_NORMAL)
                               : 0;
    Basic.CreationTime.QuadPart = (LONGLONG)CreationTime;
    Basic.LastAccessTime.QuadPart = (LONGLONG)LastAccessTime;
    Basic.LastWriteTime.QuadPart = (LONGLONG)LastWriteTime;
    Basic.ChangeTime.QuadPart = (LONGLONG)ChangeTime;
    if (!SetFileInformationByHandle(Desc->Handle, FileBasicInfo, &Basic, sizeof Basic))
      return W32Err(GetLastError());
  }
  return GetFileInfoFromHandle(Desc->Handle, FileInfo);
}

/* Set the requested backing size class, not just the logical EOF. */
static NTSTATUS SetBackingSize(HANDLE H, UINT64 Size, BOOLEAN Allocate) {
  if (Size > MAXLONGLONG)
    return STATUS_INVALID_PARAMETER;
  if (Allocate) {
    FILE_ALLOCATION_INFO AllocInfo;
    AllocInfo.AllocationSize.QuadPart = (LONGLONG)Size;
    if (!SetFileInformationByHandle(H, FileAllocationInfo, &AllocInfo, sizeof AllocInfo))
      return W32Err(GetLastError());
  } else {
    FILE_END_OF_FILE_INFO EofInfo;
    EofInfo.EndOfFile.QuadPart = (LONGLONG)Size;
    if (!SetFileInformationByHandle(H, FileEndOfFileInfo, &EofInfo, sizeof EofInfo))
      return W32Err(GetLastError());
  }
  return STATUS_SUCCESS;
}

/* Win32 truncate reaches us as a normal writable open then allocation=0.
   Use the same unpublished stage as native overwrite, but apply the size
   request (not FILE_OVERWRITE) so EAs and streams are not overwritten. */
static NTSTATUS MaterializeEmpty(OVL_DESC *Desc, BOOLEAN Allocate,
                                 FSP_FSCTL_FILE_INFO *Info, PBOOLEAN RetryOrdinary) {
  *RetryOrdinary = FALSE;
  FILE_BASIC_INFO Basic;
  if (!GetFileInformationByHandleEx(Desc->Handle, FileBasicInfo, &Basic, sizeof Basic))
    return W32Err(GetLastError());
  if (!Basic.FileAttributes ||
      (Basic.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT |
                               FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SPARSE_FILE))) {
    *RetryOrdinary = TRUE;
    return STATUS_SUCCESS;
  }
  NTSTATUS R = EnsureUpperParents(Desc->RelName);
  if (!NT_SUCCESS(R))
    return R;
  HANDLE Stage;
  R = StageOpenedFile(Desc->LowerPath, Desc->Handle, Basic.FileAttributes, &Basic, FALSE, &Stage);
  if (!NT_SUCCESS(R))
    return R;
  DWORD Flags = FILE_FLAG_OPEN_REPARSE_POINT;
  if (!(Desc->GrantedAccess & SYNCHRONIZE))
    Flags |= FILE_FLAG_OVERLAPPED;
  HANDLE H = ReOpenFile(Stage, Desc->GrantedAccess, OVL_SHARE, Flags);
  R = H == INVALID_HANDLE_VALUE ? W32Err(GetLastError()) : SetBackingSize(H, 0, Allocate);
  if (NT_SUCCESS(R))
    R = GetFileInfoFromHandle(Stage, Info);
  if (NT_SUCCESS(R)) {
    R = RenameUpperHandle(Stage, Desc->UpperPath, FALSE);
    *RetryOrdinary = R == STATUS_OBJECT_NAME_COLLISION;
  }
  if (!NT_SUCCESS(R)) {
    if (H != INVALID_HANDLE_VALUE)
      CloseHandle(H);
    DiscardLinkStage(Stage);
    return R;
  }
  FSP_FSCTL_FILE_INFO Published;
  if (NT_SUCCESS(GetFileInfoFromHandle(Stage, &Published)))
    *Info = Published;
  CloseHandle(Stage);
  BindUpperWriteHandle(Desc, H);
  RemoveWhiteout(Desc->RelName);
  return STATUS_SUCCESS;
}

static NTSTATUS ResizeOpenedFile(OVL_DESC *Desc, UINT64 Size, BOOLEAN Allocate,
                                 FSP_FSCTL_FILE_INFO *Info) {
  if (Desc->LazyWrite && !Desc->UpperExists && !Size) {
    BOOLEAN RetryOrdinary;
    NTSTATUS R = MaterializeEmpty(Desc, Allocate, Info, &RetryOrdinary);
    if (!RetryOrdinary)
      return R;
  }
  NTSTATUS R = EnsureUpperWritableLocked(Desc);
  if (NT_SUCCESS(R))
    R = SetBackingSize(Desc->Handle, Size, Allocate);
  return NT_SUCCESS(R) ? GetFileInfoFromHandle(Desc->Handle, Info) : R;
}

static NTSTATUS OvlSetFileSize(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                               UINT64 NewSize, BOOLEAN SetAllocationSize,
                               FSP_FSCTL_FILE_INFO *FileInfo) {
  (void)Fs;
  OVL_DESC *Desc = FileContext;
  if (NewSize > MAXLONGLONG)
    return STATUS_INVALID_PARAMETER;
  if (!Desc->LazyWrite)
    return ResizeOpenedFile(Desc, NewSize, SetAllocationSize, FileInfo);
  AcquireSRWLockExclusive(&Desc->LazyWriteLock);
  NTSTATUS R = ResizeOpenedFile(Desc, NewSize, SetAllocationSize, FileInfo);
  ReleaseSRWLockExclusive(&Desc->LazyWriteLock);
  return R;
}

/* Do not interpret an atomic reparse buffer as an EA list. */
static NTSTATUS OvlCreateEx(FSP_FILE_SYSTEM *Fs, PWSTR Name, UINT32 Options,
                            UINT32 Access, UINT32 Attr, PSECURITY_DESCRIPTOR Sd,
                            UINT64 Allocation, PVOID Extra, ULONG Length,
                            BOOLEAN IsReparse, PVOID *Context,
                            FSP_FSCTL_FILE_INFO *Info) {
  if (IsReparse && Length)
    return STATUS_NOT_SUPPORTED;
  return OvlCreateCore(Fs, Name, Options, Access, Attr, Sd, Allocation, Extra, Length, Context, Info);
}

