static NTSTATUS CollectMarker(PCWSTR Dir, PCWSTR Name, PVOID Context) {
  (void)Dir;
  return NameSetInsert(Context, Name) == -1 ? STATUS_NO_MEMORY : STATUS_SUCCESS;
}

/* 枚举 upper 或 lower 层的目录内容并填充目录缓冲区 (处理 whiteout 过滤) */
static NTSTATUS FillLayerEntry(PCWSTR DirPath, PCWSTR Name, const FSP_FSCTL_FILE_INFO *Info,
                               BOOLEAN IsUpper, PBOOLEAN HasMarkers, NAMESET *Set,
                               PVOID *PDirBuf, PNTSTATUS PResult) {
  if (_wcsicmp(Name, COPY_STAGE_DIR) == 0)
    return STATUS_SUCCESS;
  if (_wcsicmp(Name, WHITEOUT_DIR) == 0) {
    *HasMarkers = IsUpper;
    return STATUS_SUCCESS;
  }
  char Seen = NameSetInsert(Set, Name);
  if (Seen == -1)
    return STATUS_NO_MEMORY;
  if (Seen == 1)
    return STATUS_SUCCESS;

  UINT8 DiBuf[FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf) +
              MAX_PATH * sizeof(WCHAR)];
  FSP_FSCTL_DIR_INFO *Di = (PVOID)DiBuf;
  memset(Di, 0, sizeof DiBuf);
  SIZE_T Len = wcslen(Name);
  Di->Size = (UINT16)(FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf) + Len * sizeof(WCHAR));
  Di->FileInfo = *Info;
  if (Di->FileInfo.ReparseTag == OPAQUE_GUID_TAG) {
    PWSTR Child = StrCat3(DirPath, L"\\", Name);
    ResolveDirectoryGuidTag(Child, &Di->FileInfo);
    free(Child);
  }
  memcpy(Di->FileNameBuf, Name, Len * sizeof(WCHAR));
  return FspFileSystemFillDirectoryBuffer(PDirBuf, Di, PResult) ? STATUS_SUCCESS : *PResult;
}

static NTSTATUS EnumLegacyLayer(PCWSTR DirPath, BOOLEAN IsUpper, PBOOLEAN HasMarkers,
                                NAMESET *Set, PVOID *PDirBuf, PNTSTATUS PResult) {
  PWSTR Pat = StrCat2(DirPath, L"\\*");
  if (!Pat)
    return STATUS_NO_MEMORY;
  WIN32_FIND_DATAW Fd;
  HANDLE F = FindFirstFileExW(Pat, FindExInfoBasic, &Fd, FindExSearchNameMatch,
                              0, FIND_FIRST_EX_LARGE_FETCH);
  free(Pat);
  if (F == INVALID_HANDLE_VALUE) {
    DWORD E = GetLastError();
    return E == ERROR_FILE_NOT_FOUND ? STATUS_SUCCESS : W32Err(E);
  }
  NTSTATUS R;
  do {
    FSP_FSCTL_FILE_INFO Info;
    GetFileInfoFromFindData(&Fd, &Info);
    R = FillLayerEntry(DirPath, Fd.cFileName, &Info, IsUpper, HasMarkers, Set, PDirBuf, PResult);
    if (!NT_SUCCESS(R))
      break;
  } while (FindNextFileW(F, &Fd));
  if (NT_SUCCESS(R) && GetLastError() != ERROR_NO_MORE_FILES)
    R = W32Err(GetLastError());
  FindClose(F);
  return R;
}

/* The two full-directory classes share the prefix through EaSize. IDs
   remain the backing volume's IDs, just like GetFileInfoFromHandle. */
C_ASSERT(FIELD_OFFSET(FILE_FULL_DIR_INFO, EaSize) == FIELD_OFFSET(FILE_ID_BOTH_DIR_INFO, EaSize));

static VOID GetFileInfoFromFullDir(const FILE_FULL_DIR_INFO *Entry, BOOLEAN WithId,
                                  FSP_FSCTL_FILE_INFO *Info) {
  memset(Info, 0, sizeof *Info);
  Info->FileAttributes = Entry->FileAttributes;
  if (WithId)
    Info->IndexNumber = ((const FILE_ID_BOTH_DIR_INFO *)Entry)->FileId.QuadPart;
  /* Full-directory information uses EaSize for a reparse tag. */
  if (Info->FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)
    Info->ReparseTag = VisibleLinkTag(Entry->EaSize);
  else if (Entry->EaSize > sizeof(ULONG))
    /* WinFsp adds the native EA-list header on output. */
    Info->EaSize = Entry->EaSize - sizeof(ULONG);
  Info->FileSize = Entry->EndOfFile.QuadPart;
  Info->AllocationSize = Entry->AllocationSize.QuadPart >= 0
      ? (UINT64)Entry->AllocationSize.QuadPart
      : (Info->FileSize + g_AllocUnit - 1) & ~(g_AllocUnit - 1);
  Info->CreationTime = Entry->CreationTime.QuadPart;
  Info->LastAccessTime = Entry->LastAccessTime.QuadPart;
  Info->LastWriteTime = Entry->LastWriteTime.QuadPart;
  Info->ChangeTime = Entry->ChangeTime.QuadPart;
}

static NTSTATUS EnumBulkLayer(PCWSTR DirPath, BOOLEAN IsUpper, PBOOLEAN HasMarkers,
                              NAMESET *Set, PVOID *PDirBuf, PNTSTATUS PResult,
                              PBOOLEAN Unsupported, BYTE **Scratch) {
  HANDLE H = OpenUnderlying(DirPath, TRUE, FILE_LIST_DIRECTORY | SYNCHRONIZE, FILE_OPEN_REPARSE_POINT);
  if (H == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  const DWORD Capacity = 64 * 1024;
  if (!*Scratch)
    *Scratch = malloc(Capacity);
  if (!*Scratch) {
    CloseHandle(H);
    return STATUS_NO_MEMORY;
  }
  BYTE *Buffer = *Scratch;
  NTSTATUS R = STATUS_SUCCESS;
  BOOLEAN WithId = TRUE, Restart = TRUE;
  while (NT_SUCCESS(R)) {
    FILE_INFO_BY_HANDLE_CLASS Class = WithId
        ? (Restart ? FileIdBothDirectoryRestartInfo : FileIdBothDirectoryInfo)
        : (Restart ? FileFullDirectoryRestartInfo : FileFullDirectoryInfo);
    if (!GetFileInformationByHandleEx(H, Class, Buffer, Capacity)) {
      DWORD Error = GetLastError();
      if (Restart && (Error == ERROR_INVALID_PARAMETER ||
                      Error == ERROR_INVALID_FUNCTION || Error == ERROR_NOT_SUPPORTED)) {
        if (WithId) {
          WithId = FALSE;
          continue;
        }
        *Unsupported = TRUE;
      } else if (Error != ERROR_NO_MORE_FILES && Error != ERROR_FILE_NOT_FOUND) {
        R = W32Err(Error);
      }
      break;
    }
    Restart = FALSE;
    const DWORD Header = WithId ? FIELD_OFFSET(FILE_ID_BOTH_DIR_INFO, FileName)
                                : FIELD_OFFSET(FILE_FULL_DIR_INFO, FileName);
    for (DWORD Offset = 0;;) {
      DWORD Remaining = Capacity - Offset;
      if (Remaining < Header) {
        R = STATUS_IO_DEVICE_ERROR;
        break;
      }
      const FILE_FULL_DIR_INFO *Entry = (PVOID)(Buffer + Offset);
      DWORD EntrySize = Entry->NextEntryOffset ? Entry->NextEntryOffset : Remaining;
      DWORD NameBytes = Entry->FileNameLength;
      if (EntrySize < Header || EntrySize > Remaining ||
          (Entry->NextEntryOffset && (EntrySize % 8 || EntrySize == Remaining)) ||
          !NameBytes || NameBytes > EntrySize - Header ||
          NameBytes % sizeof(WCHAR) || NameBytes >= MAX_PATH * sizeof(WCHAR)) {
        R = STATUS_IO_DEVICE_ERROR;
        break;
      }
      WCHAR Name[MAX_PATH];
      memcpy(Name, Buffer + Offset + Header, NameBytes);
      Name[NameBytes / sizeof(WCHAR)] = 0;
      FSP_FSCTL_FILE_INFO Info;
      GetFileInfoFromFullDir(Entry, WithId, &Info);
      R = FillLayerEntry(DirPath, Name, &Info, IsUpper, HasMarkers, Set, PDirBuf, PResult);
      if (!NT_SUCCESS(R) || !Entry->NextEntryOffset)
        break;
      Offset += EntrySize;
    }
  }
  CloseHandle(H);
  return R;
}

static NTSTATUS OvlEnumLayer(PCWSTR DirPath, BOOLEAN IsUpper, NAMESET *Set,
                             PVOID *PDirBuf, PNTSTATUS PResult, BYTE **Scratch) {
  BOOLEAN HasMarkers = FALSE, Unsupported = FALSE;
  NTSTATUS R = EnumBulkLayer(DirPath, IsUpper, &HasMarkers, Set, PDirBuf, PResult, &Unsupported, Scratch);
  if (Unsupported)
    R = EnumLegacyLayer(DirPath, IsUpper, &HasMarkers, Set, PDirBuf, PResult);
  if (NT_SUCCESS(R) && HasMarkers) {
    PWSTR MarkerDir = StrCat3(DirPath, L"\\", WHITEOUT_DIR);
    if (!MarkerDir)
      return STATUS_NO_MEMORY;
    R = ForEachMarker(MarkerDir, CollectMarker, Set);
    free(MarkerDir);
  }
  return R;
}

/* A deleted directory was empty in the merged view. Its still-open handle
   must not resolve entries through a replacement pathname. Recheck only
   after a POSIX directory unlink; the ordinary mount never bumps this epoch. */
static NTSTATUS CheckDirectoryGeneration(OVL_DESC *Desc) {
  LONG Epoch = InterlockedCompareExchange(&g_DirectoryUnlinkEpoch, 0, 0);
  if (Desc->DirectoryEpoch == Epoch)
    return STATUS_SUCCESS;
  if (!Desc->UpperExists) {
    BOOLEAN Hidden;
    NTSTATUS R = QueryLowerHidden(Desc->RelName, TRUE, &Hidden);
    if (!NT_SUCCESS(R) || Hidden)
      return Hidden && NT_SUCCESS(R) ? STATUS_FILE_DELETED : R;
    DWORD Attr;
    R = QueryPathAttributes(Desc->UpperPath, &Attr);
    if (!NT_SUCCESS(R))
      return R;
    if (Attr != INVALID_FILE_ATTRIBUTES && !(Attr & FILE_ATTRIBUTE_DIRECTORY))
      return STATUS_FILE_DELETED;
  } else {
    NTSTATUS R = CheckUpperDirectoryIdentity(Desc);
    if (!NT_SUCCESS(R))
      return R;
  }
  Desc->DirectoryEpoch = Epoch;
  return STATUS_SUCCESS;
}

/* 读取目录内容 (合并 upper 和 lower 层并去重) */
static NTSTATUS OvlReadDirectory(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                                 PWSTR Pattern, PWSTR Marker, PVOID Buffer,
                                 ULONG Length, PULONG PBytesTransferred) {
  (void)Fs;
  (void)Pattern; /* FSD 自行做通配符匹配 */
  OVL_DESC *Desc = FileContext;
  BOOLEAN Reset = (0 == Marker), Link;
  NTSTATUS R = CheckDirectoryGeneration(Desc);
  if (!NT_SUCCESS(R))
    return R == STATUS_FILE_DELETED ? STATUS_NO_MORE_FILES : R;
  R = QueryLinkState(Desc, &Link);
  if (!NT_SUCCESS(R) || Link)
    return Link ? STATUS_NOT_SUPPORTED : R;

  /* TRUE means populate while locked; FALSE/STATUS_SUCCESS means reuse. */
  if (FspFileSystemAcquireDirectoryBuffer(&Desc->DirBuffer, Reset, &R)) {
    NAMESET Set;
    /* Both layer scans are synchronous; retain one scratch buffer for this rebuild only. */
    BYTE *Scratch = NULL;
    if (!NameSetInit(&Set, 256)) {
      R = STATUS_NO_MEMORY;
    } else {
      if (Desc->UpperExists)
        R = OvlEnumLayer(Desc->UpperPath, TRUE, &Set, &Desc->DirBuffer, &R, &Scratch);
      if (NT_SUCCESS(R) && HasLowerDirectory(Desc))
        R = OvlEnumLayer(Desc->LowerPath, FALSE, &Set, &Desc->DirBuffer, &R, &Scratch);
      NameSetFree(&Set);
    }
    free(Scratch);
    FspFileSystemReleaseDirectoryBuffer(&Desc->DirBuffer);
    /* WinFsp serializes QueryDirectory on the file node. Discard the
       partial snapshot so a retry with a marker will rebuild it. */
    if (!NT_SUCCESS(R))
      FspFileSystemDeleteDirectoryBuffer(&Desc->DirBuffer);
  }
  if (!NT_SUCCESS(R))
    return R;

  FspFileSystemReadDirectoryBuffer(&Desc->DirBuffer, Marker, Buffer, Length,
                                   PBytesTransferred);
  return STATUS_SUCCESS;
}

static BOOLEAN FullDirClassUnsupported(NTSTATUS Status) {
  return Status == STATUS_NOT_SUPPORTED || Status == STATUS_INVALID_INFO_CLASS ||
         Status == STATUS_INVALID_DEVICE_REQUEST || Status == STATUS_INVALID_PARAMETER;
}

static NTSTATUS QueryExactLayer(PCWSTR Root, PCWSTR ParentName, PCWSTR FileName,
                                FSP_FSCTL_DIR_INFO *DirInfo) {
  PWSTR Parent = StrCat2(Root, ParentName);
  if (!Parent)
    return STATUS_NO_MEMORY;
  SIZE_T Bytes = wcslen(FileName) * sizeof(WCHAR);
  if (!Bytes || Bytes >= MAX_PATH * sizeof(WCHAR)) {
    free(Parent);
    return STATUS_OBJECT_NAME_INVALID;
  }
  WCHAR Name[MAX_PATH];
  FSP_FSCTL_FILE_INFO Info;
  NTSTATUS R = STATUS_NOT_SUPPORTED;
  if (g_QueryDirectory) {
    HANDLE H = OpenUnderlying(Parent, TRUE, FILE_LIST_DIRECTORY | SYNCHRONIZE, FILE_OPEN_REPARSE_POINT);
    if (H == INVALID_HANDLE_VALUE) {
      R = W32Err(GetLastError());
      free(Parent);
      return R;
    }
    UNICODE_STRING Exact = {(USHORT)Bytes, (USHORT)(Bytes + sizeof(WCHAR)), (PWSTR)FileName};
    FILE_FULL_DIR_INFO *Entry;
    UINT64 Buffer[(FIELD_OFFSET(FILE_ID_BOTH_DIR_INFO, FileName) + MAX_PATH * sizeof(WCHAR) + 7) / 8];
    Entry = (PVOID)Buffer;
    IO_STATUS_BLOCK Io = {0};
    BOOLEAN WithId = TRUE;
    R = g_QueryDirectory(H, NULL, NULL, NULL, &Io, Buffer, sizeof Buffer,
                          (FILE_INFORMATION_CLASS)37 /* FileIdBothDirectoryInformation */,
                          TRUE, &Exact, TRUE);
    if (FullDirClassUnsupported(R)) {
      WithId = FALSE;
      Io.Information = 0;
      R = g_QueryDirectory(H, NULL, NULL, NULL, &Io, Buffer, sizeof Buffer,
                            (FILE_INFORMATION_CLASS)2 /* FileFullDirectoryInformation */,
                            TRUE, &Exact, TRUE);
    }
    CloseHandle(H);
    if (NT_SUCCESS(R)) {
      DWORD Header = WithId ? FIELD_OFFSET(FILE_ID_BOTH_DIR_INFO, FileName)
                            : FIELD_OFFSET(FILE_FULL_DIR_INFO, FileName);
      if (Io.Information < Header || !Entry->FileNameLength ||
          Entry->FileNameLength % sizeof(WCHAR) ||
          Entry->FileNameLength >= sizeof Name ||
          Entry->FileNameLength > Io.Information - Header) {
        free(Parent);
        return STATUS_IO_DEVICE_ERROR;
      }
      Bytes = Entry->FileNameLength;
      memcpy(Name, (PBYTE)Buffer + Header, Bytes);
      Name[Bytes / sizeof(WCHAR)] = 0;
      GetFileInfoFromFullDir(Entry, WithId, &Info);
    }
  }
  if (FullDirClassUnsupported(R)) {
    PWSTR Child = StrCat3(Parent, L"\\", FileName);
    if (!Child) {
      free(Parent);
      return STATUS_NO_MEMORY;
    }
    WIN32_FIND_DATAW Fd;
    HANDLE F = FindFirstFileExW(Child, FindExInfoBasic, &Fd, FindExSearchNameMatch, NULL, 0);
    DWORD Error = F == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    free(Child);
    if (F != INVALID_HANDLE_VALUE) {
      FindClose(F);
      wcscpy_s(Name, ARRAYSIZE(Name), Fd.cFileName);
      Bytes = wcslen(Name) * sizeof(WCHAR);
      GetFileInfoFromFindData(&Fd, &Info);
    }
    R = W32Err(Error);
  }
  if (R == STATUS_NO_SUCH_FILE || R == STATUS_NO_MORE_FILES)
    R = STATUS_OBJECT_NAME_NOT_FOUND;
  if (NT_SUCCESS(R)) {
    memset(DirInfo, 0, FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf));
    DirInfo->Size = (UINT16)(FIELD_OFFSET(FSP_FSCTL_DIR_INFO, FileNameBuf) + Bytes);
    DirInfo->FileInfo = Info;
    if (Info.ReparseTag == OPAQUE_GUID_TAG) {
      PWSTR Child = StrCat3(Parent, L"\\", Name);
      ResolveDirectoryGuidTag(Child, &DirInfo->FileInfo);
      free(Child);
    }
    memcpy(DirInfo->FileNameBuf, Name, Bytes);
  }
  free(Parent);
  return R;
}

/* 通过文件名获取目录项信息 (快速路径) */
static NTSTATUS OvlGetDirInfoByName(FSP_FILE_SYSTEM *Fs, PVOID FileContext,
                                    PCWSTR FileName,
                                    FSP_FSCTL_DIR_INFO *DirInfo) {
  (void)Fs;
  OVL_DESC *Parent = FileContext;
  BOOLEAN Link;
  NTSTATUS R = CheckDirectoryGeneration(Parent);
  if (!NT_SUCCESS(R))
    return R == STATUS_FILE_DELETED ? STATUS_OBJECT_NAME_NOT_FOUND : R;
  R = QueryLinkState(Parent, &Link);
  if (!NT_SUCCESS(R))
    return R;
  if (Link || ReservedMetadataPath(FileName))
    return STATUS_OBJECT_NAME_NOT_FOUND;
  R = QueryExactLayer(g_UpperRoot, Parent->RelName, FileName, DirInfo);
  if (R != STATUS_OBJECT_NAME_NOT_FOUND && R != STATUS_OBJECT_PATH_NOT_FOUND)
    return R;

  PWSTR ChildRel = StrCat3(Parent->RelName, L"\\", FileName);
  if (!ChildRel)
    return STATUS_NO_MEMORY;
  BOOLEAN Hidden;
  R = QueryLowerHidden(ChildRel, TRUE, &Hidden);
  free(ChildRel);
  if (!NT_SUCCESS(R) || Hidden)
    return NT_SUCCESS(R) ? STATUS_OBJECT_NAME_NOT_FOUND : R;
  R = QueryExactLayer(g_LowerRoot, Parent->RelName, FileName, DirInfo);
  return R == STATUS_OBJECT_PATH_NOT_FOUND ? STATUS_OBJECT_NAME_NOT_FOUND : R;
}

