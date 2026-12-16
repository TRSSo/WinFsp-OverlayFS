/* 判断文件或目录是否可以被删除（目录需检查合并视图是否为空） */
/* A cached absence can also mean an earlier lower attribute query failed.
   Resolve it before removing an upper name that may still hide lower data. */
static NTSTATUS ResolveMutationLower(OVL_DESC *View, PWSTR *Temporary) {
  if (Temporary)
    *Temporary = NULL;
  if (!View->UpperExists || View->LowerAttributes != INVALID_FILE_ATTRIBUTES)
    return STATUS_SUCCESS;

  BOOLEAN Hidden;
  NTSTATUS R = QueryLowerHidden(View->RelName, TRUE, &Hidden);
  if (!NT_SUCCESS(R) || Hidden)
    return R;
  PWSTR Path = StrCat2(g_LowerRoot, View->RelName);
  if (!Path)
    return STATUS_NO_MEMORY;
  R = QueryPathAttributes(Path, &View->LowerAttributes);
  if (NT_SUCCESS(R) && View->LowerAttributes != INVALID_FILE_ATTRIBUTES && Temporary)
    View->LowerPath = *Temporary = Path;
  else
    free(Path);
  return R;
}

static NTSTATUS CheckDelete(const OVL_DESC *Desc) {

  if (!Desc->IsDirectory || Desc->IsLink)
    return STATUS_SUCCESS;

  /* 检查 upper 层是否有可见条目（排除 whiteout 文件） */
  if (Desc->UpperExists) {
    PWSTR Pat = StrCat2(Desc->UpperPath, L"\\*");
    if (!Pat)
      return STATUS_NO_MEMORY;
    WIN32_FIND_DATAW Fd;
    HANDLE F = FindFirstFileExW(Pat, FindExInfoBasic, &Fd,
                                FindExSearchNameMatch, 0, 0);
    free(Pat);
    if (F == INVALID_HANDLE_VALUE) {
      DWORD E = GetLastError();
      if (E != ERROR_FILE_NOT_FOUND)
        return W32Err(E);
    } else {
      do {
        if (Fd.cFileName[0] == L'.' &&
            (Fd.cFileName[1] == L'\0' ||
             (Fd.cFileName[1] == L'.' && Fd.cFileName[2] == L'\0')))
          continue;
        if (_wcsicmp(Fd.cFileName, WHITEOUT_DIR) == 0)
          continue;
        FindClose(F);
        return STATUS_DIRECTORY_NOT_EMPTY;
      } while (FindNextFileW(F, &Fd));
      DWORD Error = GetLastError();
      FindClose(F);
      if (Error != ERROR_NO_MORE_FILES)
        return W32Err(Error);
    }
  }

  /* 检查 lower 层是否有未被 whiteout 隐藏的条目 */
  if (HasLowerDirectory(Desc)) {
    PWSTR Pat = StrCat2(Desc->LowerPath, L"\\*");
    if (!Pat)
      return STATUS_NO_MEMORY;
    WIN32_FIND_DATAW Fd;
    HANDLE F = FindFirstFileExW(Pat, FindExInfoBasic, &Fd,
                                FindExSearchNameMatch, 0, 0);
    free(Pat);
    if (F == INVALID_HANDLE_VALUE) {
      DWORD E = GetLastError();
      if (E != ERROR_FILE_NOT_FOUND)
        return W32Err(E);
    } else {
      do {
        if (Fd.cFileName[0] == L'.' &&
            (Fd.cFileName[1] == L'\0' ||
             (Fd.cFileName[1] == L'.' && Fd.cFileName[2] == L'\0')))
          continue;
        PWSTR ChildRel = StrCat3(Desc->RelName, L"\\", Fd.cFileName);
        if (!ChildRel) {
          FindClose(F);
          return STATUS_NO_MEMORY;
        }
        BOOLEAN Hidden;
        NTSTATUS R = QueryWhiteout(ChildRel, &Hidden);
        free(ChildRel);
        if (!NT_SUCCESS(R)) {
          FindClose(F);
          return R;
        }
        if (!Hidden) {
          FindClose(F);
          return STATUS_DIRECTORY_NOT_EMPTY;
        }
      } while (FindNextFileW(F, &Fd));
      DWORD Error = GetLastError();
      FindClose(F);
      if (Error != ERROR_NO_MORE_FILES)
        return W32Err(Error);
    }
  }

  return STATUS_SUCCESS;
}

/* Check the opened file, not a new occupant of the backing pathname.
   WinFsp Cleanup cannot report a later read-only rejection. */
static NTSTATUS CheckLegacyDelete(OVL_DESC *View, BOOLEAN IgnoreReadonly) {
  if (View->IsDirectory)
    return QueryLinkState(View, &View->IsLink);
  FILE_ATTRIBUTE_TAG_INFO Info;
  if (!GetFileInformationByHandleEx(View->Handle, FileAttributeTagInfo, &Info, sizeof Info))
    return W32Err(GetLastError());
  View->IsLink = !!(Info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
  return (Info.FileAttributes & FILE_ATTRIBUTE_READONLY) && !IgnoreReadonly ?
      STATUS_CANNOT_DELETE : STATUS_SUCCESS;
}

static NTSTATUS CheckLegacyDisposition(PVOID FileContext, BOOLEAN IgnoreReadonly) {
  OVL_DESC View = *(OVL_DESC *)FileContext;
  if (View.IsStream)
    return View.UpperExists ? STATUS_SUCCESS : STATUS_CANNOT_DELETE;
  PWSTR Temporary;
  NTSTATUS R = ResolveMutationLower(&View, &Temporary);
  if (NT_SUCCESS(R))
    R = CheckLegacyDelete(&View, IgnoreReadonly);
  if (NT_SUCCESS(R))
    R = CheckDelete(&View);
  free(Temporary);
  return R;
}



static NTSTATUS OvlCanDelete(FSP_FILE_SYSTEM *Fs, PVOID FileContext, PCWSTR FileName) {
  (void)Fs;
  (void)FileName;
  return CheckLegacyDisposition(FileContext, FALSE);
}

/* Legacy delete is committed on the last cleanup, which may belong to
   a different handle than SetDelete. WinFsp does not forward the ignore
   flag in Cleanup. A pending name cannot be reused until cleanup/cancel. */
typedef struct _OVL_IGNORE_READONLY {
  struct _OVL_IGNORE_READONLY *Next;
  WCHAR Name[1];
} OVL_IGNORE_READONLY;

static OVL_IGNORE_READONLY *g_IgnoreReadonly;
static SRWLOCK g_IgnoreReadonlyLock = SRWLOCK_INIT;

static BOOLEAN TakeIgnoreReadonly(PCWSTR Name) {
  AcquireSRWLockExclusive(&g_IgnoreReadonlyLock);
  OVL_IGNORE_READONLY **Slot = &g_IgnoreReadonly;
  while (*Slot && _wcsicmp((*Slot)->Name, Name))
    Slot = &(*Slot)->Next;
  OVL_IGNORE_READONLY *Entry = *Slot;
  if (Entry)
    *Slot = Entry->Next;
  ReleaseSRWLockExclusive(&g_IgnoreReadonlyLock);
  BOOLEAN Found = Entry != NULL;
  free(Entry);
  return Found;
}

static NTSTATUS RememberIgnoreReadonly(PCWSTR Name) {
  SIZE_T Chars = wcslen(Name) + 1;
  OVL_IGNORE_READONLY *Entry = malloc(FIELD_OFFSET(OVL_IGNORE_READONLY, Name) +
                                      Chars * sizeof(WCHAR));
  if (!Entry)
    return STATUS_NO_MEMORY;
  memcpy(Entry->Name, Name, Chars * sizeof(WCHAR));
  TakeIgnoreReadonly(Name);
  AcquireSRWLockExclusive(&g_IgnoreReadonlyLock);
  Entry->Next = g_IgnoreReadonly;
  g_IgnoreReadonly = Entry;
  ReleaseSRWLockExclusive(&g_IgnoreReadonlyLock);
  return STATUS_SUCCESS;
}

/* A merged-empty directory may still contain a private whiteout directory.
   Validate its type and report when the whole directory needs to be staged. */
static NTSTATUS CheckPosixDirectoryDelete(const OVL_DESC *View, BOOLEAN *Staged) {
  if (Staged)
    *Staged = FALSE;
  NTSTATUS R = CheckDelete(View);
  if (!NT_SUCCESS(R) || !View->UpperExists)
    return R;
  PWSTR Path = StrCat2(View->UpperPath, L"\\" WHITEOUT_DIR);
  if (!Path)
    return STATUS_NO_MEMORY;
  DWORD Attr;
  R = QueryPathAttributes(Path, &Attr);
  free(Path);
  if (!NT_SUCCESS(R) || Attr == INVALID_FILE_ATTRIBUTES)
    return R;
  if ((Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY)
    return STATUS_NOT_SUPPORTED;
  if (Staged)
    *Staged = TRUE;
  return STATUS_SUCCESS;
}

/* ReOpenFile can reject an open directory even when pathname open works.
   Do not use that fallback unless both handles identify the very same
   object, with a real file ID. The new handle pins it after verification. */
static BOOL SameOpenedObject(const OVL_DESC *Desc, HANDLE H, BOOLEAN Link) {
  BY_HANDLE_FILE_INFORMATION Old, New;
  DWORD Type = (Desc->IsDirectory ? FILE_ATTRIBUTE_DIRECTORY : 0) |
               (Link ? FILE_ATTRIBUTE_REPARSE_POINT : 0);
  return GetFileInformationByHandle(Desc->Handle, &Old) &&
         GetFileInformationByHandle(H, &New) &&
         (Old.nFileIndexHigh || Old.nFileIndexLow) &&
         Old.dwVolumeSerialNumber == New.dwVolumeSerialNumber &&
         Old.nFileIndexHigh == New.nFileIndexHigh && Old.nFileIndexLow == New.nFileIndexLow &&
         (New.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == Type;
}

static HANDLE ReopenPosixDelete(const OVL_DESC *Desc, BOOLEAN Link) {
  DWORD Options = FILE_FLAG_OPEN_REPARSE_POINT |
      (Desc->IsDirectory ? FILE_FLAG_BACKUP_SEMANTICS : 0);
  HANDLE H = ReOpenFile(Desc->Handle, DELETE | SYNCHRONIZE, OVL_SHARE, Options);
  if (H != INVALID_HANDLE_VALUE) {
    if (!Link || SameOpenedObject(Desc, H, TRUE))
      return H;
    CloseHandle(H);
  } else if (!Desc->IsDirectory && !Link)
    return H;

  H = CreateFileW(Desc->UpperPath, DELETE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                  OVL_SHARE, NULL, OPEN_EXISTING, Options, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return H;
  if (SameOpenedObject(Desc, H, Link))
    return H;
  CloseHandle(H);
  SetLastError(ERROR_ACCESS_DENIED);
  return INVALID_HANDLE_VALUE;
}

/* Extended disposition is per open. WinFsp's Cleanup request retains only
   a Delete bit, so capture the original mode in SetDelete and clear it
   on cancellation. A later legacy Delete=true does not clear POSIX mode. */
static NTSTATUS OvlSetDelete(FSP_FILE_SYSTEM *Fs, PVOID FileContext, PCWSTR FileName,
                             BOOLEAN DeleteFile) {
  OVL_DESC *Desc = FileContext;
  if (!DeleteFile) {
    if (!Desc->IsDirectory && !Desc->IsStream)
      TakeIgnoreReadonly(FileName);
    ClearPosixDisposition(Desc);
    return STATUS_SUCCESS;
  }

  FSP_FILE_SYSTEM_OPERATION_CONTEXT *Context = Fs ? FspFileSystemGetOperationContext() : NULL;
  const FSP_FSCTL_TRANSACT_REQ *Request = Context ? Context->Request : NULL;
  ULONG Flags = Request && Request->Kind == FspFsctlTransactSetInformationKind &&
      Request->Req.SetInformation.FileInformationClass == 64 /* FileDispositionInformationEx */ ?
      Request->Req.SetInformation.Info.DispositionEx.Flags : 0;
  if (!(Flags & 2)) { /* FILE_DISPOSITION_POSIX_SEMANTICS */
    BOOLEAN IgnoreReadonly = !!(Flags & 0x10) && !Desc->IsStream && !Desc->IsDirectory;
    NTSTATUS R = CheckLegacyDisposition(FileContext, IgnoreReadonly);
    if (NT_SUCCESS(R) && IgnoreReadonly)
      R = RememberIgnoreReadonly(FileName);
    return R;
  }

  if (Desc->IsStream)
    return STATUS_NOT_SUPPORTED;
  if (!(Desc->GrantedAccess & DELETE))
    return STATUS_ACCESS_DENIED;
  FILE_ATTRIBUTE_TAG_INFO Info;
  if (!GetFileInformationByHandleEx(Desc->Handle, FileAttributeTagInfo, &Info, sizeof Info))
    return W32Err(GetLastError());
  BOOLEAN Link = !!(Info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT);
  DWORD Tag = VisibleLinkTag(Info.ReparseTag);
  if (Link && Tag != IO_REPARSE_TAG_SYMLINK && Tag != IO_REPARSE_TAG_MOUNT_POINT)
    return STATUS_NOT_SUPPORTED;
  if ((Info.FileAttributes & FILE_ATTRIBUTE_READONLY) && !(Flags & 0x10))
    return STATUS_CANNOT_DELETE;

  if (!Desc->UpperExists) {
    DWORD UpperAttr;
    NTSTATUS R = QueryPathAttributes(Desc->UpperPath, &UpperAttr);
    if (!NT_SUCCESS(R))
      return R;
    if (UpperAttr != INVALID_FILE_ATTRIBUTES)
      return STATUS_CANNOT_DELETE; /* An earlier lower open is not this upper object. */
  }

  OVL_DESC View = *Desc;
  PWSTR Temporary;
  NTSTATUS R = ResolveMutationLower(&View, &Temporary);
  if (NT_SUCCESS(R) && View.IsDirectory && !Link)
    R = CheckPosixDirectoryDelete(&View, NULL);
  if (NT_SUCCESS(R) && View.LowerAttributes != INVALID_FILE_ATTRIBUTES)
    R = CheckWhiteoutWritable(View.RelName);
  free(Temporary);
  if (!NT_SUCCESS(R))
    return R;

  if (Desc->UpperExists && !Desc->PosixDeleteHandle) {
    /* Acquire the handle while failures can still be returned. Never close
       the descriptor's data handle during Cleanup; paging may outlive it. */
    HANDLE H = ReopenPosixDelete(Desc, Link);
    if (H == INVALID_HANDLE_VALUE)
      return W32Err(GetLastError());
    Desc->PosixDeleteHandle = H;
  }
  Desc->PosixDisposition = (UINT8)(Flags & 0x13u); /* DELETE | POSIX | optional IGNORE_READONLY */
  return STATUS_SUCCESS;
}

