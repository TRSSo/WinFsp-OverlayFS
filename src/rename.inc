/* 递归将 lower 层的目录树 copy-up 到 upper 层 (用于 Rename 前的准备) */
static NTSTATUS EnsureUpperRecursive(PCWSTR Rel) {
  PWSTR Lower = StrCat2(g_LowerRoot, Rel);
  if (!Lower)
    return STATUS_NO_MEMORY;
  DWORD LowerAttr = GetFileAttributesW(Lower);
  if (LowerAttr == INVALID_FILE_ATTRIBUTES) {
    DWORD Error = GetLastError();
    free(Lower);
    return MissingPath(Error) ? STATUS_SUCCESS : W32Err(Error);
  }

  BOOLEAN Hidden;
  NTSTATUS R = QueryWhiteout(Rel, &Hidden);
  if (!NT_SUCCESS(R) || Hidden) {
    free(Lower);
    return R;
  }

  PWSTR Upper = StrCat2(g_UpperRoot, Rel);
  if (!Upper) {
    free(Lower);
    return STATUS_NO_MEMORY;
  }
  DWORD UpperAttr = GetFileAttributesW(Upper);
  if (UpperAttr == INVALID_FILE_ATTRIBUTES) {
    DWORD Error = GetLastError();
    if (!MissingPath(Error)) {
      free(Upper);
      free(Lower);
      return W32Err(Error);
    }
    if (!(LowerAttr & FILE_ATTRIBUTE_DIRECTORY)) {
      R = CopyUpPath(Lower, Upper);
      free(Upper);
      free(Lower);
      return R;
    }
  } else {
    if ((UpperAttr & FILE_ATTRIBUTE_REPARSE_POINT) ||
        !(UpperAttr & FILE_ATTRIBUTE_DIRECTORY) ||
        !(LowerAttr & FILE_ATTRIBUTE_DIRECTORY)) {
      free(Upper);
      free(Lower);
      return STATUS_SUCCESS;
    }
  }

  /* An existing upper directory already owns the directory metadata.
     Only copy its lower children; do not publish a stage over an open dir. */
  if (UpperAttr == INVALID_FILE_ATTRIBUTES) {
    R = CopyUpPath(Lower, Upper);
    if (!NT_SUCCESS(R)) {
      free(Upper);
      free(Lower);
      return R;
    }
  }

  PWSTR Pat = StrCat2(Lower, L"\\*");
  if (!Pat) {
    free(Upper);
    free(Lower);
    return STATUS_NO_MEMORY;
  }
  WIN32_FIND_DATAW Fd;
  HANDLE F = FindFirstFileExW(Pat, FindExInfoBasic, &Fd, FindExSearchNameMatch,
                              0, FIND_FIRST_EX_LARGE_FETCH);
  free(Pat);
  if (F == INVALID_HANDLE_VALUE) {
    free(Upper);
    free(Lower);
    DWORD E = GetLastError();
    if (E == ERROR_FILE_NOT_FOUND)
      return STATUS_SUCCESS;
    return W32Err(E);
  }

  do {
    if (Fd.cFileName[0] == L'.' &&
        (Fd.cFileName[1] == L'\0' ||
         (Fd.cFileName[1] == L'.' && Fd.cFileName[2] == L'\0')))
      continue;
    PWSTR ChildRel = StrCat3(Rel, L"\\", Fd.cFileName);
    if (!ChildRel) {
      R = STATUS_NO_MEMORY;
      break;
    }
    R = EnsureUpperRecursive(ChildRel);
    free(ChildRel);
    if (!NT_SUCCESS(R))
      break;
  } while (FindNextFileW(F, &Fd));
  if (NT_SUCCESS(R) && GetLastError() != ERROR_NO_MORE_FILES)
    R = W32Err(GetLastError());
  FindClose(F);

  free(Upper);
  free(Lower);
  return R;
}


/* The Rename callback exposes only ReplaceIfExists; the extended request
   retains POSIX and IGNORE_READONLY separately. Never add either flag. */
static ULONG NativeRenameFlags(FSP_FILE_SYSTEM *Fs, BOOLEAN ReplaceIfExists) {
  if (!Fs)
    return 0;
  FSP_FILE_SYSTEM_OPERATION_CONTEXT *Context = FspFileSystemGetOperationContext();
  if (!Context || !Context->Request ||
      Context->Request->Kind != FspFsctlTransactSetInformationKind ||
      Context->Request->Req.SetInformation.FileInformationClass != 65 /* FileRenameInformationEx */)
    return 0;
  ULONG Flags = Context->Request->Req.SetInformation.Info.RenameEx.Flags;
  if (!ReplaceIfExists)
    return Flags & 2u; /* POSIX, without ever adding REPLACE to the request */
  return (Flags & 1u) && (Flags & 0x42u) ? Flags & 0x43u : 0;
}

/* Rename the already-open source, not another object reopened by pathname. */
static NTSTATUS RenameUpperPosix(HANDLE Source, PCWSTR To, ULONG Flags) {
  typedef NTSTATUS (NTAPI *SET_INFO)(HANDLE, PIO_STATUS_BLOCK, PVOID, ULONG,
                                     FILE_INFORMATION_CLASS);
  typedef struct {
    ULONG Flags;
    HANDLE RootDirectory;
    ULONG FileNameLength;
    WCHAR FileName[1];
  } OVL_RENAME_EX;
  PCWSTR Dst = wcsrchr(To, L'\\');
  if (!Dst || !Dst[1])
    return STATUS_INVALID_PARAMETER;
  SET_INFO SetInfo = (SET_INFO)GetProcAddress(GetModuleHandleW(L"ntdll.dll"),
                                             "NtSetInformationFile");
  if (!SetInfo)
    return STATUS_NOT_SUPPORTED;
  SIZE_T Bytes = wcslen(Dst + 1) * sizeof(WCHAR);
  if (Bytes > OVL_MAX_COMPONENT * sizeof(WCHAR))
    return STATUS_NAME_TOO_LONG;
  ULONG Size = FIELD_OFFSET(OVL_RENAME_EX, FileName) + (ULONG)Bytes;
  if (Size < sizeof(OVL_RENAME_EX))
    Size = sizeof(OVL_RENAME_EX);
  OVL_RENAME_EX *Info = calloc(1, Size);
  if (!Info)
    return STATUS_NO_MEMORY;
  Info->Flags = Flags;
  Info->FileNameLength = (ULONG)Bytes;
  memcpy(Info->FileName, Dst + 1, Bytes);

  /* Anchor the destination even for a logical same-directory rename:
     the open source may have been moved directly on the backing filesystem. */
  SIZE_T ParentLen = (SIZE_T)(Dst - To), RootLen = wcslen(g_UpperRoot);
  PWSTR Parent = StrDup(To);
  NTSTATUS R = STATUS_NO_MEMORY;
  if (Parent) {
    Parent[ParentLen] = 0;
    PCWSTR ParentPath = RootLen == ParentLen + 1 && g_UpperRoot[ParentLen] == L'\\' &&
                                !_wcsnicmp(Parent, g_UpperRoot, ParentLen) ? g_UpperRoot : Parent;
    HANDLE H = OpenUnderlying(ParentPath, TRUE, FILE_TRAVERSE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                              FILE_OPEN_REPARSE_POINT);
    R = H == INVALID_HANDLE_VALUE ? W32Err(GetLastError()) : STATUS_SUCCESS;
    free(Parent);
    if (H != INVALID_HANDLE_VALUE) {
      Info->RootDirectory = H;
      FILE_ATTRIBUTE_TAG_INFO Attr;
      if (!GetFileInformationByHandleEx(H, FileAttributeTagInfo, &Attr, sizeof Attr))
        R = W32Err(GetLastError());
      else if (Attr.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
        R = STATUS_REPARSE_POINT_NOT_RESOLVED;
      else if (!(Attr.FileAttributes & FILE_ATTRIBUTE_DIRECTORY))
        R = STATUS_NOT_A_DIRECTORY;
    }
  }
  if (NT_SUCCESS(R)) {
    IO_STATUS_BLOCK Io = {0};
    R = SetInfo(Source, &Io, Info, Size, (FILE_INFORMATION_CLASS)65);
  }
  if (Info->RootDirectory)
    CloseHandle(Info->RootDirectory);
  free(Info);
  return R;
}

static NTSTATUS CompareDirectoryHandles(HANDLE Expected, HANDLE Current) {
  BY_HANDLE_FILE_INFORMATION Before, Now;
  NTSTATUS R = STATUS_SUCCESS;
  if (!GetFileInformationByHandle(Expected, &Before) || !GetFileInformationByHandle(Current, &Now))
    R = W32Err(GetLastError());
  else if (!(Before.nFileIndexHigh || Before.nFileIndexLow) ||
           Before.dwVolumeSerialNumber != Now.dwVolumeSerialNumber ||
           Before.nFileIndexHigh != Now.nFileIndexHigh || Before.nFileIndexLow != Now.nFileIndexLow)
    R = STATUS_FILE_DELETED;
  return R;
}

static NTSTATUS CheckUpperDirectoryIdentity(const OVL_DESC *Desc) {
  HANDLE Current = OpenUnderlying(Desc->UpperPath, TRUE, FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                   FILE_OPEN_REPARSE_POINT);
  if (Current == INVALID_HANDLE_VALUE) {
    DWORD Error = GetLastError();
    return MissingPath(Error) ? STATUS_FILE_DELETED : W32Err(Error);
  }
  NTSTATUS R = CompareDirectoryHandles(Desc->Handle, Current);
  CloseHandle(Current);
  return R;
}

static NTSTATUS BindRenameDirectory(OVL_DESC *Desc) {
  if (!Desc->PendingRenameDirectory) {
    if (!Desc->LowerPath)
      return STATUS_OBJECT_NAME_NOT_FOUND;
    NTSTATUS R = EnsureUpperParents(Desc->RelName);
    if (NT_SUCCESS(R))
      R = CopyUpPath(Desc->LowerPath, Desc->UpperPath);
    if (!NT_SUCCESS(R))
      return R;
  }
  HANDLE H = OpenUnderlying(Desc->UpperPath, TRUE, Desc->GrantedAccess,
                             FILE_OPEN_REPARSE_POINT | WriteThroughOption(Desc));
  if (H == INVALID_HANDLE_VALUE) {
    NTSTATUS R = W32Err(GetLastError());
    /* Keep a witness to a published copy if the requested open was denied. */
    if (!Desc->PendingRenameDirectory) {
      HANDLE Witness = OpenUnderlying(Desc->UpperPath, TRUE, FILE_READ_ATTRIBUTES,
                                      FILE_OPEN_REPARSE_POINT);
      if (Witness != INVALID_HANDLE_VALUE)
        Desc->PendingRenameDirectory = Witness;
    }
    return R;
  }
  if (Desc->PendingRenameDirectory) {
    NTSTATUS R = CompareDirectoryHandles(Desc->PendingRenameDirectory, H);
    if (!NT_SUCCESS(R)) {
      CloseHandle(H);
      return R;
    }
    CloseHandle(Desc->PendingRenameDirectory);
    Desc->PendingRenameDirectory = NULL;
  }
  CloseHandle(Desc->Handle);
  Desc->Handle = H;
  Desc->UpperExists = TRUE;
  return STATUS_SUCCESS;
}

/* 重命名文件或目录 (处理跨层移动及 whiteout 更新) */
static NTSTATUS OvlRename(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                          PCWSTR FileName, PCWSTR NewFileName,
                          BOOLEAN ReplaceIfExists) {
  OVL_DESC *Desc = FileContext;

  if (Desc->IsStream || StreamSuffix(NewFileName))
    return STATUS_NOT_SUPPORTED;
  if (ReservedMetadataPath(NewFileName))
    return STATUS_ACCESS_DENIED;
  if (wcscmp(FileName, NewFileName) == 0)
    return STATUS_SUCCESS;
  BOOLEAN Link;
  NTSTATUS R = QueryLinkState(Desc, &Link);
  if (!NT_SUCCESS(R))
    return R;
  LINK_BUFFER LinkData, OpaqueStage;
  PVOID StageData = &LinkData;
  SIZE_T LinkSize = sizeof LinkData;
  BOOLEAN StagedLink = Link && !Desc->UpperExists;
  if (Link) {
    BOOLEAN Opaque;
    R = ReadLinkObject(Desc->Handle, FileName, !(Desc->GrantedAccess & SYNCHRONIZE),
                       &LinkData, &LinkSize, &Opaque);
    if (NT_SUCCESS(R)) {
      if (!Opaque)
        R = ValidateStoredLink(NewFileName, &LinkData.Data, (DWORD)LinkSize);
      else if (StagedLink) {
        R = WrapOpaqueLink(&LinkData.Data, LinkSize, &OpaqueStage, &LinkSize);
        StageData = &OpaqueStage;
      }
    }
    if (!NT_SUCCESS(R))
      return R;
  }
  BOOLEAN CaseOnly = CompareStringOrdinal(FileName, -1, NewFileName, -1,
                                           TRUE) == CSTR_EQUAL;
  if (!CaseOnly) {
    DWORD TAttr;
    R = MergedLookup(NewFileName, &TAttr);
    if (!NT_SUCCESS(R))
      return R;
    if (TAttr != INVALID_FILE_ATTRIBUTES) {
      if (!ReplaceIfExists || Link)
        return STATUS_OBJECT_NAME_COLLISION;
      if (Desc->IsDirectory || (TAttr & FILE_ATTRIBUTE_DIRECTORY))
        return STATUS_ACCESS_DENIED;
    }
  }

  OVL_DESC Source = *Desc;
  R = CaseOnly ? STATUS_SUCCESS : ResolveMutationLower(&Source, NULL);
  if (!NT_SUCCESS(R))
    return R;
  ULONG ExtendedFlags = CaseOnly || Link ? 0 : NativeRenameFlags(Fs, ReplaceIfExists);
  if (!Link && !Desc->UpperExists && !Desc->PendingRenameDirectory) {
    /* Path-based copy-up must not adopt an upper entry the handle never opened. */
    DWORD Attr;
    R = QueryPathAttributes(Desc->UpperPath, &Attr);
    if (NT_SUCCESS(R) && Attr != INVALID_FILE_ATTRIBUTES)
      R = STATUS_FILE_DELETED;
  } else if (!CaseOnly && !Link && Desc->IsDirectory && Desc->UpperExists &&
             HasLowerDirectory(&Source)) {
    /* The recursive copy walks the old path even for a legacy rename. */
    R = CheckUpperDirectoryIdentity(Desc);
  }
  if (!NT_SUCCESS(R))
    return R;
  /* An upper destination can hide a lower entry from the collision check.
     Resolve the metadata that the renamed handle will need before moving. */
  BOOLEAN LowerHidden;
  PWSTR NewLower = NULL;
  DWORD NewLowerAttr = INVALID_FILE_ATTRIBUTES;
  R = QueryLowerHidden(NewFileName, Desc->IsDirectory, &LowerHidden);
  if (NT_SUCCESS(R) && !LowerHidden)
    R = GetBackingAttributes(g_LowerRoot, NewFileName, &NewLowerAttr, &NewLower);
  /* The lower destination can appear between lookups. Directory rename
     cannot replace a visible target. Reject it before moving rather than
     attempting to hide the target's children after the move has committed. */
  if (NT_SUCCESS(R) && !CaseOnly && Desc->IsDirectory &&
      NewLowerAttr != INVALID_FILE_ATTRIBUTES)
    R = !ReplaceIfExists || Link ? STATUS_OBJECT_NAME_COLLISION : STATUS_ACCESS_DENIED;
  if (NT_SUCCESS(R))
    R = EnsureUpperParents(NewFileName);
  if (!NT_SUCCESS(R)) {
    free(NewLower);
    return R;
  }

  PWSTR NewUpper = StrCat2(g_UpperRoot, NewFileName);
  PWSTR RelName = StrDup(NewFileName);
  if (!NewUpper || !RelName) {
    free(NewLower);
    free(NewUpper);
    free(RelName);
    return STATUS_NO_MEMORY;
  }

  /* 先把 Lower 中混合的文件全部递归 Copy-Up 到 Upper，避免 Rename 时丢失 */
  if (!Link && Source.LowerAttributes != INVALID_FILE_ATTRIBUTES &&
      (!Desc->UpperExists || (!CaseOnly && Desc->IsDirectory && HasLowerDirectory(&Source)))) {
    /* Bind a lower handle to its own copy so the final move and retries
       do not reopen a potentially different file at the old pathname. */
    if (!Desc->UpperExists)
      R = Desc->IsDirectory ? BindRenameDirectory(Desc) : EnsureUpperWritable(Desc);
    if (!CaseOnly && NT_SUCCESS(R) && Desc->IsDirectory)
      R = EnsureUpperRecursive(Desc->RelName);
    if (!NT_SUCCESS(R)) {
      free(NewLower);
      free(NewUpper);
      free(RelName);
      return R;
    }
  }

  /* Acquire the replacement handle before the name or whiteout is published. */
  HANDLE UpperHandle = INVALID_HANDLE_VALUE;
  if (StagedLink) {
    R = StageLowerLink(Desc, StageData, (DWORD)LinkSize, &UpperHandle);
  } else if (!Desc->UpperExists) {
    UpperHandle = OpenUnderlying(Desc->UpperPath, Desc->IsDirectory, Desc->GrantedAccess,
                                 WriteThroughOption(Desc));
    if (UpperHandle == INVALID_HANDLE_VALUE)
      R = W32Err(GetLastError());
  }

  /* The fully prepared upper source still wins while its marker is created.
     A failed native move must discard only the marker created by this move. */
  HANDLE SourceMarker = NULL;
  BOOLEAN HideSource = StagedLink || (Source.LowerAttributes != INVALID_FILE_ATTRIBUTES && !CaseOnly);
  if (NT_SUCCESS(R) && HideSource)
    R = PrepareWhiteout(Desc->RelName, &SourceMarker);
  if (NT_SUCCESS(R)) {
    /* Merged directories still require pathname-based copy-up and marker handling. */
    BOOLEAN NativeSource = !Desc->IsDirectory ||
        (!ReplaceIfExists && Desc->UpperExists && Source.LowerAttributes == INVALID_FILE_ATTRIBUTES);
    ULONG NativeFlags = NativeSource ? ExtendedFlags : 0;
    if (CaseOnly || Link) {
      R = RenameUpperHandle(StagedLink ? UpperHandle : Desc->Handle, NewUpper, FALSE);
    } else if (NativeFlags) {
      R = RenameUpperPosix(UpperHandle != INVALID_HANDLE_VALUE ? UpperHandle : Desc->Handle,
                            NewUpper, NativeFlags);
    } else if (Desc->UpperExists && NativeSource) {
      /* Move the opened upper object, not a new occupant of its old name. */
      R = RenameUpperHandle(Desc->Handle, NewUpper, ReplaceIfExists);
    } else if (!MoveFileExW(Desc->UpperPath, NewUpper,
                            (ReplaceIfExists ? MOVEFILE_REPLACE_EXISTING : 0) |
                                MOVEFILE_WRITE_THROUGH)) {
      R = W32Err(GetLastError());
    }
  }
  R = FinishWhiteout(SourceMarker, R);
  if (!NT_SUCCESS(R)) {
    if (UpperHandle != INVALID_HANDLE_VALUE) {
      if (StagedLink)
        DiscardLinkStage(UpperHandle);
      else
        CloseHandle(UpperHandle);
    }
    free(NewLower);
    free(NewUpper);
    free(RelName);
    return R;
  }

  if (UpperHandle != INVALID_HANDLE_VALUE) {
    CloseHandle(Desc->Handle);
    Desc->Handle = UpperHandle;
    Desc->UpperExists = TRUE;
  }

  if (HideSource && !Link)
    PurgeWhiteoutsRecursive(NewUpper);
  if (!Desc->IsDirectory && !(StagedLink && CaseOnly))
    RemoveWhiteout(NewFileName);

  free(Desc->UpperPath);
  Desc->UpperPath = NewUpper;

  free(Desc->RelName);
  Desc->RelName = RelName;

  free(Desc->LowerPath);
  Desc->LowerPath = NewLower;
  Desc->LowerAttributes = NewLowerAttr;
  Desc->IsLink = Link;

  return STATUS_SUCCESS;
}

