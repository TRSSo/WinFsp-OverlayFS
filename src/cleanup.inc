/* WinFsp holds the file-node locks for last-handle cleanup. The backing
   handle itself can outlive this callback until Close. */
static VOID TrimUpperAllocation(OVL_DESC *Desc) {
  if (!Desc->UpperExists || Desc->IsDirectory || Desc->IsLink || Desc->IsStream)
    return;
  HANDLE H = Desc->Handle;
  FILE_STANDARD_INFO Info;
  if (!GetFileInformationByHandleEx(H, FileStandardInfo, &Info, sizeof Info) ||
      Info.DeletePending || Info.AllocationSize.QuadPart <= Info.EndOfFile.QuadPart)
    return;
  if (!(Desc->GrantedAccess & FILE_WRITE_DATA)) {
    /* Reopen the same object, not its pathname. The backing ACL still applies. */
    H = ReOpenFile(H, FILE_WRITE_DATA | FILE_READ_ATTRIBUTES, OVL_SHARE,
                   FILE_FLAG_OVERLAPPED);
    if (H == INVALID_HANDLE_VALUE)
      return;
    if (!GetFileInformationByHandleEx(H, FileStandardInfo, &Info, sizeof Info)) {
      CloseHandle(H);
      return;
    }
  }
  if (!Info.DeletePending && Info.AllocationSize.QuadPart > Info.EndOfFile.QuadPart) {
    FILE_ALLOCATION_INFO Allocation = {Info.EndOfFile};
    SetFileInformationByHandle(H, FileAllocationInfo, &Allocation, sizeof Allocation);
  }
  if (H != Desc->Handle)
    CloseHandle(H);
}

static VOID DeleteEntry(const OVL_DESC *Desc, BOOLEAN IgnoreReadonly) {
  if (!NT_SUCCESS(CheckDelete(Desc)))
    return;
  if (!Desc->UpperExists) {
    if (Desc->LowerAttributes != INVALID_FILE_ATTRIBUTES)
      MakeWhiteout(Desc->RelName);
    return;
  }

  HANDLE Marker = NULL;
  if (Desc->LowerAttributes != INVALID_FILE_ATTRIBUTES &&
      !NT_SUCCESS(PrepareWhiteout(Desc->RelName, &Marker)))
    return;

  BOOL Deleted;
  if (Desc->IsDirectory) {
    Deleted = Desc->IsLink ? RemoveDirectoryW(Desc->UpperPath) :
                            DeleteUpperDirectory(Desc->UpperPath);
  } else if (IgnoreReadonly) {
    ULONG Disposition = 0x11; /* DELETE | IGNORE_READONLY, not POSIX */
    HANDLE H = Desc->GrantedAccess & DELETE ? Desc->Handle :
        ReOpenFile(Desc->Handle, DELETE, OVL_SHARE, FILE_FLAG_OPEN_REPARSE_POINT);
    Deleted = H != INVALID_HANDLE_VALUE &&
        SetFileInformationByHandle(H, FileDispositionInfoEx, &Disposition, sizeof Disposition);
    if (H != INVALID_HANDLE_VALUE && H != Desc->Handle)
      CloseHandle(H);
  } else {
    /* DeleteFileW performs native name cleanup even while a mapping retains
       the backing data handle. Never modify the target's attributes. */
    Deleted = DeleteFileW(Desc->UpperPath);
  }
  FinishWhiteout(Marker, Deleted ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL);
}


static VOID DeletePosixEntry(OVL_DESC *Desc) {
  OVL_DESC View = *Desc;
  PWSTR Temporary;
  HANDLE Marker = NULL;
  BOOLEAN Stage = FALSE;
  NTSTATUS R = ResolveMutationLower(&View, &Temporary);
  if (NT_SUCCESS(R) && View.IsDirectory) {
    FILE_ATTRIBUTE_TAG_INFO Info;
    if (!GetFileInformationByHandleEx(Desc->Handle, FileAttributeTagInfo, &Info, sizeof Info))
      R = W32Err(GetLastError());
    else if (!(Info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
      R = CheckPosixDirectoryDelete(&View, &Stage);
  }
  if (NT_SUCCESS(R) && View.LowerAttributes != INVALID_FILE_ATTRIBUTES)
    R = PrepareWhiteout(View.RelName, &Marker);
  if (NT_SUCCESS(R) && View.UpperExists) {
    ULONG Disposition = Desc->PosixDisposition;
    if (!Desc->PosixDeleteHandle)
      R = STATUS_INVALID_HANDLE;
    else if (Stage)
      R = StageDirectoryRemoval(Desc->UpperPath, Desc->PosixDeleteHandle);
    else if (!SetFileInformationByHandle(Desc->PosixDeleteHandle, FileDispositionInfoEx,
                                         &Disposition, sizeof Disposition))
      R = W32Err(GetLastError());
  }
  /* Closing this same-object handle detaches the name, leaving data
     handles usable. Only then finish or roll back the whiteout. */
  ClearPosixDisposition(Desc);
  R = FinishWhiteout(Marker, R);
  free(Temporary);
  if (NT_SUCCESS(R) && Desc->IsDirectory)
    InterlockedIncrement(&g_DirectoryUnlinkEpoch);
  if (!NT_SUCCESS(R))
    fprintf(stderr, "POSIX unlink cleanup failed: %ls (0x%08lX)\n", Desc->RelName, (ULONG)R);
}

/* 清理文件上下文 (处理删除操作、whiteout 创建及底层 NTFS 维护) */
static VOID OvlCleanup(FSP_FILE_SYSTEM *Fs, PVOID FileContext, PCWSTR FileName,
                       ULONG Flags) {
  (void)Fs;
  (void)FileName;
  OVL_DESC *Desc = FileContext;
  if (Desc->PendingOverwrite || (Desc->LazyWrite && !Desc->UpperExists))
    return;
  if (!(Flags & FspCleanupDelete)) {
    ClearPosixDisposition(Desc);
    if (Flags & FspCleanupSetAllocationSize)
      TrimUpperAllocation(Desc);
    /* A metadata-only ADS handle cannot service paging I/O. Finish backing
       cleanup now, so its implicit access-time update cannot race a later
       SetFileTime on a different handle while WinFsp queues Close. */
    if (Desc->IsStream && Desc->Handle != INVALID_HANDLE_VALUE &&
        (Desc->GrantedAccess & FILE_WRITE_ATTRIBUTES) &&
        !(Desc->GrantedAccess & ~(FILE_WRITE_ATTRIBUTES | FILE_READ_ATTRIBUTES |
                                  READ_CONTROL | SYNCHRONIZE))) {
      CloseHandle(Desc->Handle);
      Desc->Handle = INVALID_HANDLE_VALUE;
    }
    return;
  }

  if (Desc->PosixDisposition) {
    DeletePosixEntry(Desc);
    return;
  }

  if (Desc->IsStream) {
    if (Desc->UpperExists) {
      FILE_DISPOSITION_INFO Disposition = {TRUE};
      SetFileInformationByHandle(Desc->Handle, FileDispositionInfo, &Disposition,
                                 sizeof Disposition);
    }
    return; /* Never write a file whiteout for a stream. */
  }

  /* DELETE_ON_CLOSE may reach Cleanup without passing through CanDelete. */
  OVL_DESC View = *Desc;
  PWSTR Temporary;
  BOOLEAN IgnoreReadonly = !View.IsDirectory &&
      TakeIgnoreReadonly(FileName ? FileName : View.RelName);
  if (NT_SUCCESS(ResolveMutationLower(&View, &Temporary)) &&
      NT_SUCCESS(CheckLegacyDelete(&View, IgnoreReadonly)))
    DeleteEntry(&View, IgnoreReadonly);
  free(Temporary);
}

/* 关闭文件并释放描述符资源 */
static VOID OvlClose(FSP_FILE_SYSTEM *Fs, PVOID FileContext) {
  (void)Fs;
  FreeDesc(FileContext);
}

