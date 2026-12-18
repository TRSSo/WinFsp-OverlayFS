/* Undo an unsuccessful create without removing a different entry.
   Some backing filesystems cannot reopen a directory by handle. */
static VOID RollbackCreate(OVL_DESC *Desc) {
  HANDLE H = Desc->Handle;
  DWORD Flags = FILE_FLAG_OVERLAPPED | FILE_FLAG_OPEN_REPARSE_POINT |
                (Desc->IsDirectory ? FILE_FLAG_BACKUP_SEMANTICS : 0);
  if (!(Desc->GrantedAccess & DELETE))
    H = ReOpenFile(H, DELETE, OVL_SHARE, Flags);
  FILE_DISPOSITION_INFO Disposition = {TRUE};
  if (H != INVALID_HANDLE_VALUE) {
    BOOL Done = SetFileInformationByHandle(H, FileDispositionInfo, &Disposition, sizeof Disposition);
    if (H != Desc->Handle)
      CloseHandle(H);
    if (Done)
      return;
  }

  /* A pathname fallback must identify the same object, and must not follow a link. */
  H = CreateFileW(Desc->UpperPath, DELETE | FILE_READ_ATTRIBUTES, OVL_SHARE, NULL,
                  OPEN_EXISTING, Flags, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return;
  BY_HANDLE_FILE_INFORMATION Original, Candidate;
  if (GetFileInformationByHandle(Desc->Handle, &Original) &&
      GetFileInformationByHandle(H, &Candidate) &&
      (Original.nFileIndexHigh || Original.nFileIndexLow) &&
      Original.dwVolumeSerialNumber == Candidate.dwVolumeSerialNumber &&
      Original.nFileIndexHigh == Candidate.nFileIndexHigh &&
      Original.nFileIndexLow == Candidate.nFileIndexLow)
    SetFileInformationByHandle(H, FileDispositionInfo, &Disposition, sizeof Disposition);
  CloseHandle(H);
}

/* Forward initial allocation and EAs as part of the backing FILE_CREATE. */
static NTSTATUS CreateBackingFile(PCWSTR Path, UINT32 Options, UINT32 Access,
                                  UINT32 Attr, PSECURITY_DESCRIPTOR Sd, UINT64 Size,
                                  PVOID Ea, ULONG EaLength, ULONG Share, PHANDLE Handle) {
  if (wcsncmp(Path, L"\\\\?\\", 4) && wcsncmp(Path, L"\\\\.\\", 4))
    return STATUS_OBJECT_PATH_SYNTAX_BAD;
  SIZE_T NameChars = wcslen(Path);
  if (NameChars > (USHRT_MAX / sizeof(WCHAR)) - 1)
    return STATUS_NAME_TOO_LONG;
  if (Size > MAXLONGLONG)
    return STATUS_INVALID_PARAMETER;

  /* NormalizeRootDir supplies an extended DOS/device prefix. Both
     spellings map to the NT DOS-device namespace, including UNC paths. */
  PWSTR NtPath = StrCat2(L"\\??\\", Path + 4);
  if (!NtPath)
    return STATUS_NO_MEMORY;
  UNICODE_STRING Name;
  Name.Length = (USHORT)(NameChars * sizeof(WCHAR));
  Name.MaximumLength = Name.Length + sizeof(WCHAR);
  Name.Buffer = NtPath;
  OBJECT_ATTRIBUTES Obj;
  InitializeObjectAttributes(&Obj, &Name, OBJ_CASE_INSENSITIVE, NULL, Sd);
  IO_STATUS_BLOCK Io = {0};
  LARGE_INTEGER Allocation;
  Allocation.QuadPart = (LONGLONG)Size;
  BOOLEAN IsDir = !!(Options & FILE_DIRECTORY_FILE);
  ULONG CreateOptions = (IsDir ? FILE_DIRECTORY_FILE : FILE_NON_DIRECTORY_FILE) |
      (Options & (FILE_WRITE_THROUGH | FILE_NO_EA_KNOWLEDGE)) |
      FILE_OPEN_REPARSE_POINT;
  if (Access & SYNCHRONIZE)
    CreateOptions |= FILE_SYNCHRONOUS_IO_NONALERT;
  NTSTATUS R = g_NtCreate(Handle, Access, &Obj, &Io,
                          !IsDir && Size ? &Allocation : NULL,
                          Attr ? Attr : FILE_ATTRIBUTE_NORMAL, Share,
                          FILE_CREATE, CreateOptions, Ea, EaLength);
  free(NtPath);
  return R;
}

static NTSTATUS OpenNamedStream(PCWSTR Name, PCWSTR Suffix,
                                 UINT32 Options, UINT32 Access, BOOLEAN Create,
                                 BOOLEAN Write, UINT64 Allocation,
                                 PVOID *Context, FSP_FSCTL_FILE_INFO *Info) {
  STREAM_VIEW View = {0};
  NTSTATUS R = LookupStreamBase(Name, Suffix, &View);
  HANDLE H = INVALID_HANDLE_VALUE;
  PWSTR Upper = NULL, Lower = NULL;
  if (!NT_SUCCESS(R))
    goto done;
  if (Options & FILE_DIRECTORY_FILE) {
    R = STATUS_NOT_A_DIRECTORY;
    goto done;
  }

  Upper = StrCat2(View.Upper, Suffix);
  Lower = View.Lower && g_LowerHasStreams ? StrCat2(View.Lower, Suffix) : NULL;
  if (!Upper || (View.Lower && g_LowerHasStreams && !Lower)) {
    R = STATUS_NO_MEMORY;
    goto done;
  }
  if (!View.IsUpper && (Create || Write)) {
    /* Check the stream before materializing its base on an OPEN miss or a
       CREATE collision. The upper base then owns all stream visibility. */
    if (Lower) {
      HANDLE Existing = OpenUnderlying(Lower, View.IsDirectory, SYNCHRONIZE,
                                       FILE_OPEN_REPARSE_POINT);
      DWORD Error = Existing == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
      if (Existing != INVALID_HANDLE_VALUE)
        CloseHandle(Existing);
      if (!Create && Error != ERROR_SUCCESS) {
        R = W32Err(Error);
        goto done;
      }
      if (Create && !MissingPath(Error)) {
        R = Error == ERROR_SUCCESS ? STATUS_OBJECT_NAME_COLLISION : W32Err(Error);
        goto done;
      }
    } else if (!Create) {
      R = STATUS_OBJECT_NAME_NOT_FOUND;
      goto done;
    }
    R = EnsureUpperParents(View.Rel);
    if (NT_SUCCESS(R))
      R = CopyUpPath(View.Lower, View.Upper);
    if (!NT_SUCCESS(R))
      goto done;
    View.IsUpper = TRUE;
  }

  if (!View.IsUpper && !Lower) {
    R = STATUS_OBJECT_NAME_NOT_FOUND;
    goto done;
  }
  OVL_DESC *Desc = AllocDesc(Name, Upper, Lower, INVALID_HANDLE_VALUE, FALSE,
                            View.IsUpper, INVALID_FILE_ATTRIBUTES);
  Upper = Lower = NULL; /* AllocDesc takes ownership even on failure. */
  if (!Desc) {
    R = STATUS_NO_MEMORY;
    goto done;
  }
  Desc->IsStream = TRUE;
  Desc->StreamOnDirectory = View.IsDirectory;
  Desc->WriteThrough = !!(Options & FILE_WRITE_THROUGH);
  Desc->GrantedAccess = Access;
  if (Create && Allocation) {
    R = CreateBackingFile(Desc->UpperPath, Options, Access, FILE_ATTRIBUTE_NORMAL,
                          NULL, Allocation, NULL, 0, OVL_SHARE, &H);
    if (!NT_SUCCESS(R)) {
      FreeDesc(Desc);
      goto done;
    }
  } else if (Create) {
    DWORD Flags = FILE_FLAG_OPEN_REPARSE_POINT |
        (View.IsDirectory ? FILE_FLAG_BACKUP_SEMANTICS : 0);
    if (!(Access & SYNCHRONIZE))
      Flags |= FILE_FLAG_OVERLAPPED;
    if (Options & FILE_WRITE_THROUGH)
      Flags |= FILE_FLAG_WRITE_THROUGH;
    H = CreateFileW(Desc->UpperPath, Access, OVL_SHARE, NULL, CREATE_NEW, Flags, NULL);
  } else
    H = OpenUnderlying(View.IsUpper ? Desc->UpperPath : Desc->LowerPath, View.IsDirectory, Access,
                       Options | FILE_OPEN_REPARSE_POINT);
  if (H == INVALID_HANDLE_VALUE) {
    R = W32Err(GetLastError());
    FreeDesc(Desc);
    goto done;
  }

  R = GetFileInfoFromHandle(H, Info);
  if (NT_SUCCESS(R))
    Info->FileAttributes &= ~FILE_ATTRIBUTE_DIRECTORY;
  if (!NT_SUCCESS(R)) {
    CloseHandle(H);
    if (Create)
      DeleteFileW(Desc->UpperPath);
    FreeDesc(Desc);
    goto done;
  }

  Desc->Handle = H;
  SetOpenedName(H, Name, Info);
  *Context = Desc;

done:
  free(Upper);
  free(Lower);
  FreeStreamView(&View);
  return R;
}

/* 创建新文件或目录 */
static NTSTATUS OvlCreateCore(FSP_FILE_SYSTEM *Fs, PCWSTR FileName,
                          UINT32 CreateOptions, UINT32 GrantedAccess,
                          UINT32 FileAttributes,
                          PSECURITY_DESCRIPTOR SecurityDescriptor,
                          UINT64 AllocationSize, PVOID Ea, ULONG EaLength,
                          PVOID *PFileContext, FSP_FSCTL_FILE_INFO *FileInfo) {
  (void)Fs;
  if (EaLength && !g_UpperHasEas)
    return STATUS_EAS_NOT_SUPPORTED;
  PCWSTR Stream = StreamSuffix(FileName);
  if (Stream)
    return EaLength ? STATUS_EAS_NOT_SUPPORTED :
        OpenNamedStream(FileName, Stream, CreateOptions, GrantedAccess,
                        TRUE, TRUE, AllocationSize, PFileContext, FileInfo);
  if (ReservedMetadataPath(FileName))
    return STATUS_ACCESS_DENIED;
  PWSTR Upper = StrCat2(g_UpperRoot, FileName);
  if (!Upper)
    return STATUS_NO_MEMORY;
  DWORD UpperAttr;
  NTSTATUS R = QueryPathAttributes(Upper, &UpperAttr);
  if (!NT_SUCCESS(R) || UpperAttr != INVALID_FILE_ATTRIBUTES) {
    free(Upper);
    return NT_SUCCESS(R) ? STATUS_OBJECT_NAME_COLLISION : R;
  }

  BOOLEAN ParentHidden;
  R = QueryLowerHidden(FileName, FALSE, &ParentHidden);
  PWSTR Lower = NULL;
  DWORD LowerAttr = INVALID_FILE_ATTRIBUTES;
  if (NT_SUCCESS(R) && !ParentHidden) {
    Lower = StrCat2(g_LowerRoot, FileName);
    R = Lower ? QueryPathAttributes(Lower, &LowerAttr) : STATUS_NO_MEMORY;
    if (LowerAttr == INVALID_FILE_ATTRIBUTES) {
      free(Lower);
      Lower = NULL;
    }
  }
  if (NT_SUCCESS(R) && Lower) {
    /* An exact whiteout permits recreating the name as either type. Keep
       the lower attributes for files so a later delete hides it again. */
    BOOLEAN Hidden;
    R = QueryWhiteout(FileName, &Hidden);
    if (NT_SUCCESS(R) && !Hidden)
      R = STATUS_OBJECT_NAME_COLLISION;
  }
  BOOLEAN IsDir = (CreateOptions & FILE_DIRECTORY_FILE) != 0;
  if (NT_SUCCESS(R))
    R = EnsureUpperParents(FileName);
  if (!NT_SUCCESS(R)) {
    free(Upper);
    free(Lower);
    return R;
  }

  /* An exact whiteout is retained for a replacement directory. */
  if (IsDir) {
    free(Lower);
    Lower = NULL;
    LowerAttr = INVALID_FILE_ATTRIBUTES;
  }

  OVL_DESC *d = AllocDesc(FileName, Upper, Lower, INVALID_HANDLE_VALUE, IsDir, TRUE, LowerAttr);
  if (!d)
    return STATUS_NO_MEMORY;
  d->GrantedAccess = GrantedAccess;
  d->WriteThrough = !!(CreateOptions & FILE_WRITE_THROUGH);

  SECURITY_ATTRIBUTES Sa = {sizeof Sa, SecurityDescriptor, FALSE};
  DWORD Flags = FileAttributes ? FileAttributes : FILE_ATTRIBUTE_NORMAL;
  if (IsDir)
    Flags = (Flags & ~FILE_ATTRIBUTE_NORMAL) | FILE_ATTRIBUTE_DIRECTORY |
            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_POSIX_SEMANTICS;
  if (CreateOptions & FILE_WRITE_THROUGH)
    Flags |= FILE_FLAG_WRITE_THROUGH;
  if (!(GrantedAccess & SYNCHRONIZE))
    Flags |= FILE_FLAG_OVERLAPPED;
  HANDLE h = INVALID_HANDLE_VALUE;
  if (EaLength || (!IsDir && AllocationSize))
    R = CreateBackingFile(Upper, CreateOptions, GrantedAccess, FileAttributes, SecurityDescriptor,
                          AllocationSize, Ea, EaLength, OVL_SHARE, &h);
  else {
    h = CreateFileW(Upper, GrantedAccess, OVL_SHARE, &Sa, CREATE_NEW, Flags, 0);
    if (h == INVALID_HANDLE_VALUE)
      R = W32Err(GetLastError());
  }
  if (!NT_SUCCESS(R)) {
    FreeDesc(d);
    return R;
  }
  d->Handle = h;

  R = GetFileInfoFromHandle(h, FileInfo);
  if (!NT_SUCCESS(R)) {
    RollbackCreate(d);
    FreeDesc(d);
    return R;
  }
  if (!IsDir)
    RemoveWhiteout(FileName);
  SetOpenedName(h, FileName, FileInfo);
  *PFileContext = d;
  return STATUS_SUCCESS;
}

static NTSTATUS OvlCreate(FSP_FILE_SYSTEM *Fs, PCWSTR FileName, UINT32 Options,
                          UINT32 Access, UINT32 Attr, PSECURITY_DESCRIPTOR Sd,
                          UINT64 Allocation, PVOID *Context,
                          FSP_FSCTL_FILE_INFO *Info) {
  return OvlCreateCore(Fs, FileName, Options, Access, Attr, Sd, Allocation, NULL, 0, Context, Info);
}

/* Preserve FILE_NO_EA_KNOWLEDGE for existing objects, before copy-up. */
static NTSTATUS CheckEaKnowledge(PCWSTR Path, BOOLEAN IsDir) {
  HANDLE H = OpenUnderlying(Path, IsDir, FILE_READ_EA | SYNCHRONIZE, FILE_OPEN_REPARSE_POINT);
  if (H == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  PBYTE Buffer = malloc(OVL_EA_CAPACITY);
  ULONG Length;
  NTSTATUS R = Buffer ? QueryBackingEas(H, Buffer, OVL_EA_CAPACITY, &Length) : STATUS_NO_MEMORY;
  CloseHandle(H);
  if (NT_SUCCESS(R)) {
    for (ULONG Offset = 0; Offset < Length;) {
      const ULONG Header = FIELD_OFFSET(FILE_FULL_EA_INFORMATION, EaName);
      PFILE_FULL_EA_INFORMATION Entry = (PVOID)(Buffer + Offset);
      if (Length - Offset < Header ||
          Length - Offset < Header + 1u + Entry->EaNameLength + Entry->EaValueLength) {
        R = STATUS_EA_LIST_INCONSISTENT;
        break;
      }
      if (Entry->Flags & FILE_NEED_EA) {
        R = STATUS_ACCESS_DENIED;
        break;
      }
      ULONG Next = Entry->NextEntryOffset;
      if (!Next)
        break;
      if (Next < Header || (Next & 3) || Next >= Length - Offset) {
        R = STATUS_EA_LIST_INCONSISTENT;
        break;
      }
      Offset += Next;
    }
  }
  free(Buffer);
  return R;
}

/* WinFsp's create dispatcher forwards the native disposition in the
   high byte. Do not infer it from write permissions or predict SetEndOfFile. */
static BOOL CanStageOverwrite(UINT32 Options, UINT32 Access, DWORD Attr) {
  const ULONG Allowed = FILE_NON_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT |
      FILE_SYNCHRONOUS_IO_NONALERT | FILE_SYNCHRONOUS_IO_ALERT | FILE_WRITE_THROUGH;
  return (Options >> 24) == FILE_OVERWRITE && !(Options & 0x00ffffff & ~Allowed) &&
      (Access & FILE_WRITE_DATA) && !(Access & DELETE) &&
      !(Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT |
                FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SPARSE_FILE));
}

/* Only ordinary write-only requests that deny delete sharing can bind
   lazily. In particular, keep the existing path for mappable handles and
   do not defer paths that can move while this descriptor is pending. */
static BOOL CanDeferWritableOpen(UINT32 Options, UINT32 Access, DWORD Attr) {
  const ULONG Allowed = FILE_NON_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT |
      FILE_SYNCHRONOUS_IO_NONALERT | FILE_SYNCHRONOUS_IO_ALERT | 0x00400000 /* FILE_OPEN_NO_RECALL */;
  if (!g_LazyWriteCopyUp || (Options >> 24) != FILE_OPEN ||
      (Options & 0x00ffffff & ~Allowed) || !(Access & FILE_WRITE_DATA) ||
      (Access & (FILE_READ_DATA | FILE_READ_EA | FILE_EXECUTE | DELETE | WRITE_DAC | WRITE_OWNER)) ||
      (Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT |
               FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_SPARSE_FILE)))
    return FALSE;
  FSP_FILE_SYSTEM_OPERATION_CONTEXT *Op = FspFileSystemGetOperationContext();
  return Op && Op->Request && Op->Request->Kind == FspFsctlTransactCreateKind &&
         !(Op->Request->Req.Create.ShareAccess & FILE_SHARE_DELETE);
}

/* 打开现有文件或目录 (处理只读透传和写时复制) */
static NTSTATUS OvlOpen(FSP_FILE_SYSTEM *Fs, PCWSTR FileName,
                        UINT32 CreateOptions, UINT32 GrantedAccess,
                        PVOID *PFileContext, FSP_FSCTL_FILE_INFO *FileInfo) {
  (void)Fs;
  BOOLEAN Writable =
      (GrantedAccess & (FILE_WRITE_DATA | FILE_APPEND_DATA |
                        FILE_WRITE_ATTRIBUTES | FILE_WRITE_EA | WRITE_DAC | WRITE_OWNER)) != 0;
  PCWSTR Stream = StreamSuffix(FileName);
  if (Stream)
    return OpenNamedStream(FileName, Stream, CreateOptions, GrantedAccess,
                           FALSE, Writable || (GrantedAccess & DELETE), 0,
                           PFileContext, FileInfo);
  if (ReservedMetadataPath(FileName))
    return STATUS_OBJECT_NAME_NOT_FOUND;
  /* A path with an unresolved intermediate link must go back through
     WinFsp/Windows, never through a backing open on this process's token. */
  SIZE_T Checked;
  NTSTATUS Prefix = CheckLinkParents(FileName, NULL, &Checked);
  if (Prefix != STATUS_SUCCESS)
    return Prefix == STATUS_REPARSE ? STATUS_REPARSE_POINT_NOT_RESOLVED : Prefix;
  PWSTR Upper = StrCat2(g_UpperRoot, FileName);
  if (!Upper)
    return STATUS_NO_MEMORY;

  HANDLE h = OpenUnderlying(Upper, TRUE, GrantedAccess, CreateOptions | FILE_OPEN_REPARSE_POINT);
  BOOLEAN UpperExists = h != INVALID_HANDLE_VALUE;
  if (!UpperExists) {
    DWORD Error = GetLastError();
    if (!MissingPath(Error)) {
      free(Upper);
      return W32Err(Error);
    }
  }
  PWSTR Lower = 0;
  DWORD LowerAttr = INVALID_FILE_ATTRIBUTES;
  BOOLEAN Copied = FALSE, PendingOverwrite = FALSE, LazyWrite = FALSE;
  NTSTATUS R;

  if (UpperExists) {
    if (g_UpperHasEas && (CreateOptions & FILE_NO_EA_KNOWLEDGE)) {
      R = CheckEaKnowledge(Upper, TRUE);
      if (!NT_SUCCESS(R)) {
        CloseHandle(h);
        free(Upper);
        return R;
      }
    }
  } else {
    BOOLEAN Hidden;
    R = QueryLowerHiddenFrom(FileName, TRUE, Checked, &Hidden);
    if (!NT_SUCCESS(R) || Hidden) {
      free(Upper);
      return NT_SUCCESS(R) ? STATUS_OBJECT_NAME_NOT_FOUND : R;
    }
    Lower = StrCat2(g_LowerRoot, FileName);
    if (!Lower) {
      free(Upper);
      return STATUS_NO_MEMORY;
    }
    /* A true file-only read can get metadata from the opened handle.
       Keep the access check and avoid backup semantics for regular files.
       On any failed open, retain the existing type check and error path. */
    if (!(g_LowerHasEas && (CreateOptions & FILE_NO_EA_KNOWLEDGE)) &&
        !Writable && (GrantedAccess & FILE_READ_ATTRIBUTES) &&
        (CreateOptions & (FILE_DIRECTORY_FILE | FILE_NON_DIRECTORY_FILE)) == FILE_NON_DIRECTORY_FILE) {
      h = OpenUnderlying(Lower, FALSE, GrantedAccess, CreateOptions | FILE_OPEN_REPARSE_POINT);
      if (h != INVALID_HANDLE_VALUE)
        goto Opened;
    }

    R = QueryPathAttributes(Lower, &LowerAttr);
    if (!NT_SUCCESS(R) || LowerAttr == INVALID_FILE_ATTRIBUTES) {
      free(Upper);
      free(Lower);
      return NT_SUCCESS(R) ? STATUS_OBJECT_NAME_NOT_FOUND : R;
    }
    BOOLEAN IsDir = (LowerAttr & FILE_ATTRIBUTE_DIRECTORY) != 0;
    if ((LowerAttr & FILE_ATTRIBUTE_REPARSE_POINT) &&
        !(CreateOptions & FILE_OPEN_REPARSE_POINT)) {
      free(Upper);
      free(Lower);
      return STATUS_REPARSE_POINT_NOT_RESOLVED;
    }

    if (g_LowerHasEas && (CreateOptions & FILE_NO_EA_KNOWLEDGE) &&
        !(LowerAttr & FILE_ATTRIBUTE_REPARSE_POINT)) {
      R = CheckEaKnowledge(Lower, IsDir);
      if (!NT_SUCCESS(R)) {
        free(Upper);
        free(Lower);
        return R;
      }
    }

    if (CanDeferWritableOpen(CreateOptions, GrantedAccess, LowerAttr)) {
      h = OpenCopySource(Lower);
      if (h != INVALID_HANDLE_VALUE) {
        LazyWrite = TRUE;
        goto Opened;
      }
    }
    if (CanStageOverwrite(CreateOptions, GrantedAccess, LowerAttr)) {
      /* Hold the same lower object, but leave it visible until WinFsp
         completes its overwrite/share checks and calls OverwriteEx. */
      h = OpenCopySource(Lower);
      if (h != INVALID_HANDLE_VALUE) {
        PendingOverwrite = TRUE;
        goto Opened;
      }
    }
    if (Writable && !(LowerAttr & FILE_ATTRIBUTE_REPARSE_POINT)) {
      /* 写打开 => 立即 copy-up */
      R = EnsureUpperParents(FileName);
      if (NT_SUCCESS(R))
        R = CopyUpPathWithHint(Lower, Upper, !IsDir);
      if (!NT_SUCCESS(R)) {
        free(Upper);
        free(Lower);
        return R;
      }
      h = OpenUnderlying(Upper, IsDir, GrantedAccess, CreateOptions | FILE_OPEN_REPARSE_POINT);
      if (h == INVALID_HANDLE_VALUE) {
        R = W32Err(GetLastError());
        free(Upper);
        free(Lower);
        return R;
      }
      RemoveWhiteout(FileName);
      Copied = TRUE;
    } else {
      /* 只读打开 => 直接透传 lower 层句柄, 零拷贝 */
      h = OpenUnderlying(Lower, IsDir, GrantedAccess, CreateOptions | FILE_OPEN_REPARSE_POINT);
      if (h == INVALID_HANDLE_VALUE) {
        R = W32Err(GetLastError());
        free(Upper);
        free(Lower);
        return R;
      }
    }
  }

Opened:
  R = GetFileInfoFromHandle(h, FileInfo);
  if (!NT_SUCCESS(R)) {
    CloseHandle(h);
    free(Upper);
    free(Lower);
    return R;
  }

  BOOLEAN IsDir = (FileInfo->FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
  /* Ordinary upper data opens do not merge children or act on the name.
     A different, deleting handle can leave Cleanup to this handle, so
     ResolveMutationLower still resolves the name at mutation time. */
  if (UpperExists && (IsDir || (FileInfo->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
                      (GrantedAccess & DELETE) || (CreateOptions & FILE_DELETE_ON_CLOSE))) {
    BOOLEAN Hidden;
    R = QueryLowerHiddenFrom(FileName, TRUE, Checked, &Hidden);
    if (!NT_SUCCESS(R)) {
      CloseHandle(h);
      free(Upper);
      return R;
    }
    if (!Hidden)
      LowerAttr = GetLowerAttributes(FileName, &Lower);
  }
  if ((CreateOptions & FILE_DELETE_ON_CLOSE) &&
      (FileInfo->FileAttributes & (FILE_ATTRIBUTE_READONLY | FILE_ATTRIBUTE_DIRECTORY |
                                   FILE_ATTRIBUTE_REPARSE_POINT)) == FILE_ATTRIBUTE_READONLY) {
    CloseHandle(h);
    free(Upper);
    free(Lower);
    return STATUS_CANNOT_DELETE;
  }
  if (!UpperExists && LowerAttr == INVALID_FILE_ATTRIBUTES)
    LowerAttr = FileInfo->FileAttributes; /* Fast lower open used the handle. */
  OVL_DESC *d = AllocDesc(FileName, Upper, Lower, h, IsDir,
                          UpperExists || Copied, LowerAttr);
  if (!d) {
    CloseHandle(h);
    return STATUS_NO_MEMORY;
  }

  d->PendingOverwrite = PendingOverwrite;
  d->LazyWrite = LazyWrite;
  d->IsLink = (FileInfo->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
  if (d->IsLink && (!(CreateOptions & FILE_OPEN_REPARSE_POINT) ||
                    !SupportedRawTag(FileInfo->ReparseTag))) {
    FreeDesc(d);
    return STATUS_IO_REPARSE_TAG_NOT_HANDLED;
  }
  d->WriteThrough = !!(CreateOptions & FILE_WRITE_THROUGH);
  d->GrantedAccess = GrantedAccess;
  /* FILE_NAME_NORMALIZED can follow the link; keep the link name. */
  if (d->IsLink) {
    FSP_FSCTL_OPEN_FILE_INFO *OpenInfo = FspFileSystemGetOpenFileInfo(FileInfo);
    SIZE_T Bytes = wcslen(FileName) * sizeof(WCHAR);
    if (Bytes <= OpenInfo->NormalizedNameSize) {
      memcpy(OpenInfo->NormalizedName, FileName, Bytes);
      OpenInfo->NormalizedNameSize = (UINT16)Bytes;
    }
  } else
    SetOpenedName(h, FileName, FileInfo);
  *PFileContext = d;
  return STATUS_SUCCESS;
}

/* Reopen the same backing object, not the current occupant of its former name. */
static NTSTATUS OverwriteBacking(const OVL_DESC *Desc, HANDLE Original, UINT32 Attr,
                                 BOOLEAN Replace, UINT64 Allocation,
                                 PFILE_FULL_EA_INFORMATION Ea, ULONG Length, PHANDLE Handle) {
  UNICODE_STRING Name = {0};
  Name.Buffer = L"";
  OBJECT_ATTRIBUTES Obj;
  InitializeObjectAttributes(&Obj, &Name, OBJ_CASE_INSENSITIVE, Original, NULL);
  IO_STATUS_BLOCK Io = {0};
  LARGE_INTEGER Size;
  Size.QuadPart = (LONGLONG)Allocation;
  ULONG Access = Desc->GrantedAccess | (Replace ? DELETE : FILE_WRITE_DATA);
  ULONG Options = FILE_NON_DIRECTORY_FILE | FILE_OPEN_REPARSE_POINT |
      WriteThroughOption(Desc);
  if (Access & SYNCHRONIZE)
    Options |= FILE_SYNCHRONOUS_IO_NONALERT;
  return g_NtCreate(Handle, Access, &Obj, &Io, &Size, Attr, OVL_SHARE,
                    Replace ? FILE_SUPERSEDE : FILE_OVERWRITE, Options, Ea, Length);
}

/* Never publish an empty placeholder: stage metadata, overwrite on the
   backing filesystem, validate the resulting handle, then publish. */
static NTSTATUS PublishStagedOverwrite(OVL_DESC *Desc, UINT32 Attr, UINT64 Allocation,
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
  HANDLE H = INVALID_HANDLE_VALUE;
  R = OverwriteBacking(Desc, Stage, Attr, FALSE, Allocation, NULL, 0, &H);
  /* A write-only caller handle can deny metadata queries. Use the private
     staging handle, which already requests FILE_READ_ATTRIBUTES, before
     committing so a query failure cannot publish an empty replacement. */
  if (NT_SUCCESS(R))
    R = GetFileInfoFromHandle(Stage, Info);
  if (NT_SUCCESS(R)) {
    R = RenameUpperHandle(Stage, Desc->UpperPath, FALSE);
    /* A concurrent ordinary copy-up may have won. Do not replace it using
       our private stage; let the existing copy-up/overwrite path handle it. */
    *RetryOrdinary = R == STATUS_OBJECT_NAME_COLLISION;
  }
  if (!NT_SUCCESS(R)) {
    if (H != INVALID_HANDLE_VALUE)
      CloseHandle(H);
    DiscardLinkStage(Stage);
    return R;
  }
  /* Refresh the change time after rename when the backing provider allows
     it. We have validated the pre-publication information above. */
  FSP_FSCTL_FILE_INFO Published;
  if (NT_SUCCESS(GetFileInfoFromHandle(Stage, &Published)))
    *Info = Published;
  CloseHandle(Stage);
  CloseHandle(Desc->Handle);
  Desc->Handle = H;
  Desc->UpperExists = TRUE;
  Desc->PendingOverwrite = FALSE;
  RemoveWhiteout(Desc->RelName);
  return STATUS_SUCCESS;
}

static NTSTATUS OvlOverwriteEx(FSP_FILE_SYSTEM *Fs, PVOID Context, UINT32 Attr,
                                BOOLEAN Replace, UINT64 Allocation,
                                PFILE_FULL_EA_INFORMATION Ea, ULONG Length,
                                FSP_FSCTL_FILE_INFO *Info) {
  (void)Fs;
  OVL_DESC *Desc = Context;
  if (Length && (!g_UpperHasEas || Desc->IsStream || Desc->IsLink || Desc->IsDirectory))
    return STATUS_EAS_NOT_SUPPORTED;
  if (Allocation > MAXLONGLONG)
    return STATUS_INVALID_PARAMETER;

  if (Desc->PendingOverwrite && !Replace && !Length &&
      !(Attr & ~(FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_ARCHIVE))) {
    BOOLEAN RetryOrdinary;
    NTSTATUS R = PublishStagedOverwrite(Desc, Attr, Allocation, Info, &RetryOrdinary);
    if (!RetryOrdinary)
      return R;
  }
  Desc->PendingOverwrite = FALSE;
  NTSTATUS R = EnsureUpperWritable(Desc);
  if (!NT_SUCCESS(R))
    return R;
  HANDLE H;
  R = OverwriteBacking(Desc, Desc->Handle, Attr, Replace, Allocation, Ea, Length, &H);
  if (!NT_SUCCESS(R))
    return R;
  CloseHandle(Desc->Handle);
  Desc->Handle = H;
  return GetFileInfoFromHandle(H, Info);
}

static NTSTATUS OvlOverwrite(FSP_FILE_SYSTEM *Fs, PVOID Context, UINT32 Attr,
                             BOOLEAN Replace, UINT64 Allocation, FSP_FSCTL_FILE_INFO *Info) {
  return OvlOverwriteEx(Fs, Context, Attr, Replace, Allocation, NULL, 0, Info);
}

