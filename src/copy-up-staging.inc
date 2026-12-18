/* ------------------------------------------------------------------ */
/* copy-up 引擎 (同路径并发去重)                                      */
/* ------------------------------------------------------------------ */

/* Rename on the backing volume without replacing an existing entry. */
static NTSTATUS RenameUpperHandle(HANDLE Handle, PCWSTR NewPath, BOOL ReplaceIfExists) {
  DWORD NameBytes = (DWORD)(wcslen(NewPath) * sizeof(WCHAR));
  DWORD Size = FIELD_OFFSET(FILE_RENAME_INFO, FileName) + NameBytes + sizeof(WCHAR);
  FILE_RENAME_INFO *Info = calloc(1, Size);
  if (!Info)
    return STATUS_NO_MEMORY;
  Info->ReplaceIfExists = ReplaceIfExists;
  Info->FileNameLength = NameBytes;
  memcpy(Info->FileName, NewPath, NameBytes);
  BOOL Ok = SetFileInformationByHandle(Handle, FileRenameInfo, Info, Size);
  DWORD Error = Ok ? ERROR_SUCCESS : GetLastError();
  free(Info);
  return W32Err(Error);
}

static BOOLEAN RemoveEmptyUpperDirectory(PCWSTR DirPath);

static BOOLEAN IsStageName(PCWSTR Name, PCWSTR Suffix) {
  if (wcslen(Name) != 38 || wcscmp(Name + 34, Suffix) != 0)
    return FALSE;
  for (SIZE_T i = 0; i < 34; ++i) {
    WCHAR C = Name[i];
    if (i == 8 || i == 25) {
      if (C != L'-')
        return FALSE;
    } else if (!((C >= L'0' && C <= L'9') || (C >= L'a' && C <= L'f'))) {
      return FALSE;
    }
  }
  return TRUE;
}

static VOID DiscardLinkStage(HANDLE Stage);

/* A published link keeps the original caller's sharing semantics. While it is
   staged, its handle has DELETE access, so recovery must deny DELETE sharing
   when it opens a candidate. Never follow the link or remove it by pathname. */
static VOID CleanLinkStage(PCWSTR Path) {
  HANDLE H = CreateFileW(Path, DELETE | FILE_READ_ATTRIBUTES,
                         FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                         FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
  if (H == INVALID_HANDLE_VALUE)
    return;
  FILE_ATTRIBUTE_TAG_INFO Tag;
  if (GetFileInformationByHandleEx(H, FileAttributeTagInfo, &Tag, sizeof Tag) &&
      (!(Tag.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
       Tag.ReparseTag == IO_REPARSE_TAG_SYMLINK || IsOpaqueTag(Tag.ReparseTag)))
    DiscardLinkStage(H);
  else
    CloseHandle(H);
}

/* Only decorate private backing directories. Attribute permissions are
   independent of add-file permissions, so failure must not block writes. */
static VOID HideInternalDirectory(PCWSTR Path, DWORD Attr) {
  const DWORD Mask = FILE_ATTRIBUTE_HIDDEN | FILE_ATTRIBUTE_SYSTEM;
  if ((Attr & Mask) == Mask)
    return;
  HANDLE H = OpenUnderlying(Path, TRUE, FILE_READ_ATTRIBUTES | FILE_WRITE_ATTRIBUTES | SYNCHRONIZE,
                            FILE_OPEN_REPARSE_POINT);
  if (H == INVALID_HANDLE_VALUE)
    return;
  FILE_ATTRIBUTE_TAG_INFO Tag;
  if (GetFileInformationByHandleEx(H, FileAttributeTagInfo, &Tag, sizeof Tag) &&
      (Tag.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ==
          FILE_ATTRIBUTE_DIRECTORY && (Tag.FileAttributes & Mask) != Mask) {
    FILE_BASIC_INFO Basic = {0};
    Basic.FileAttributes = (Tag.FileAttributes & ~(FILE_ATTRIBUTE_NORMAL | FILE_ATTRIBUTE_DIRECTORY)) | Mask;
    SetFileInformationByHandle(H, FileBasicInfo, &Basic, sizeof Basic);
  }
  CloseHandle(H);
}

/* Reclaim closed stages without deleting copies still holding their handles. */
static VOID CleanCopyStages(VOID) {
  PWSTR Dir = StrCat2(g_UpperRoot, L"\\" COPY_STAGE_DIR);
  if (!Dir)
    return;
  DWORD Attr = GetFileAttributesW(Dir);
  if (Attr != INVALID_FILE_ATTRIBUTES &&
      (Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == FILE_ATTRIBUTE_DIRECTORY) {
    HideInternalDirectory(Dir, Attr);
    PWSTR Pattern = StrCat2(Dir, L"\\*");
    if (Pattern) {
      WIN32_FIND_DATAW Data;
      HANDLE Find = FindFirstFileExW(Pattern, FindExInfoBasic, &Data,
                                    FindExSearchNameMatch, NULL, 0);
      if (Find != INVALID_HANDLE_VALUE) {
        do {
          BOOLEAN Directory = (Data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0;
          BOOLEAN LinkStage = IsStageName(Data.cFileName, L".lnk");
          if (LinkStage ? ((Data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) &&
                           !IsOpaqueTag(Data.dwReserved0) &&
                           Data.dwReserved0 != IO_REPARSE_TAG_SYMLINK)
                        : ((Data.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
                           !IsStageName(Data.cFileName, Directory ? L".dir" : L".tmp")))
            continue;
          PWSTR Path = StrCat3(Dir, L"\\", Data.cFileName);
          if (Path) {
            if (LinkStage)
              CleanLinkStage(Path);
            else if (Directory)
              RemoveEmptyUpperDirectory(Path);
            else
              DeleteFileW(Path);
            free(Path);
          }
        } while (FindNextFileW(Find, &Data));
        FindClose(Find);
      }
      free(Pattern);
    }
  }
  free(Dir);
}

/* Stage entries on the upper volume, outside the merged namespace. */
static NTSTATUS EnsureStageDirectory(PWSTR *PDir) {
  PWSTR Dir = StrCat2(g_UpperRoot, L"\\" COPY_STAGE_DIR);
  if (!Dir)
    return STATUS_NO_MEMORY;

  /* Revalidate on every copy, but do not try to create an existing stage. */
  DWORD Attr = GetFileAttributesW(Dir);
  if (Attr == INVALID_FILE_ATTRIBUTES) {
    if (!CreateDirectoryW(Dir, NULL)) {
      DWORD Error = GetLastError();
      /* Another copy may have created it after our lookup. */
      if (Error != ERROR_ALREADY_EXISTS && Error != ERROR_FILE_EXISTS) {
        free(Dir);
        return W32Err(Error);
      }
    }
    Attr = GetFileAttributesW(Dir);
  }
  if (Attr == INVALID_FILE_ATTRIBUTES) {
    NTSTATUS R = W32Err(GetLastError());
    free(Dir);
    return R;
  }
  if ((Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY) {
    free(Dir);
    return STATUS_INVALID_PARAMETER;
  }

  HideInternalDirectory(Dir, Attr);
  *PDir = Dir;
  return STATUS_SUCCESS;
}

static PWSTR NewStagePath(PCWSTR Dir, PCWSTR Suffix) {
  FILETIME Time;
  GetSystemTimeAsFileTime(&Time);
  WCHAR Name[64];
  swprintf_s(Name, ARRAYSIZE(Name), L"%08lx-%08lx%08lx-%08lx%ls", GetCurrentProcessId(),
             Time.dwHighDateTime, Time.dwLowDateTime, (DWORD)InterlockedIncrement(&g_CopyStageSequence), Suffix);
  return StrCat3(Dir, L"\\", Name);
}

static NTSTATUS CreateCopyStage(SECURITY_ATTRIBUTES *Sa, BOOL Overwrite,
                                HANDLE *PHandle, PWSTR *PStagePath) {
  PWSTR Dir;
  NTSTATUS R = EnsureStageDirectory(&Dir);
  if (!NT_SUCCESS(R))
    return R;

  DWORD Error = ERROR_FILE_EXISTS;
  for (int i = 0; i < 16; ++i) {
    PWSTR Path = NewStagePath(Dir, L".tmp");
    if (!Path) {
      Error = ERROR_NOT_ENOUGH_MEMORY;
      break;
    }
    /* Recovery refuses to share DELETE with the live stage handle. An
       overwrite needs a second handle to the same staged object. */
    DWORD Access = GENERIC_WRITE | DELETE | (Overwrite ? FILE_READ_ATTRIBUTES : 0);
    DWORD Share = Overwrite ? OVL_SHARE : FILE_SHARE_READ | FILE_SHARE_WRITE;
    HANDLE H = CreateFileW(Path, Access, Share, Sa,
                           CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    Error = H == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
    if (H != INVALID_HANDLE_VALUE) {
      *PHandle = H;
      *PStagePath = Path;
      break;
    }
    free(Path);
    if (Error != ERROR_FILE_EXISTS && Error != ERROR_ALREADY_EXISTS)
      break;
  }
  free(Dir);
  return W32Err(Error);
}

static VOID DiscardLinkStage(HANDLE Stage) {
  FILE_DISPOSITION_INFO Disposition = {TRUE};
  SetFileInformationByHandle(Stage, FileDispositionInfo, &Disposition, sizeof Disposition);
  CloseHandle(Stage);
}

static BOOL SameOpenedObject(const OVL_DESC *Desc, HANDLE H, BOOLEAN Link);
static NTSTATUS QueryBackingEas(HANDLE Source, PVOID Buffer, ULONG Capacity, PULONG Length);
static NTSTATUS SetBackingEas(HANDLE Stage, PVOID Buffer, ULONG Length);

static NTSTATUS ReadLowerLinkEas(const OVL_DESC *Desc, PVOID *Eas, PULONG Length) {
  *Eas = NULL;
  *Length = 0;
  if (!g_LowerHasEas)
    return STATUS_SUCCESS;
  HANDLE H = OpenUnderlying(Desc->LowerPath, Desc->IsDirectory, FILE_READ_EA | SYNCHRONIZE,
                            FILE_OPEN_REPARSE_POINT);
  if (H == INVALID_HANDLE_VALUE)
    return W32Err(GetLastError());
  NTSTATUS R = STATUS_FILE_DELETED;
  if (SameOpenedObject(Desc, H, TRUE)) {
    *Eas = malloc(OVL_EA_CAPACITY);
    R = *Eas ? QueryBackingEas(H, *Eas, OVL_EA_CAPACITY, Length) : STATUS_NO_MEMORY;
  }
  CloseHandle(H);
  return R;
}

static NTSTATUS CopyLinkStreams(HANDLE Source, PCWSTR Src, PCWSTR Stage);

static NTSTATUS StageLowerLink(const OVL_DESC *Desc, PVOID Data, DWORD Size,
                                HANDLE *Stage) {
  FILE_BASIC_INFO Basic;
  if (!GetFileInformationByHandleEx(Desc->Handle, FileBasicInfo, &Basic, sizeof Basic))
    return W32Err(GetLastError());
  Basic.ChangeTime.QuadPart = 0;
  Basic.FileAttributes &= FILE_ATTRIBUTE_ARCHIVE | FILE_ATTRIBUTE_HIDDEN |
      FILE_ATTRIBUTE_SYSTEM | FILE_ATTRIBUTE_NOT_CONTENT_INDEXED | FILE_ATTRIBUTE_OFFLINE;
  if (!Basic.FileAttributes)
    Basic.FileAttributes = FILE_ATTRIBUTE_NORMAL;

  COPY_SECURITY Security;
  NTSTATUS R = GetCopySecurity(Desc->LowerPath, INVALID_HANDLE_VALUE, &Security);
  if (!NT_SUCCESS(R))
    return R;
  SECURITY_ATTRIBUTES Sa = {sizeof Sa, &Security.Descriptor, FALSE};
  PWSTR Dir;
  R = EnsureStageDirectory(&Dir);
  if (!NT_SUCCESS(R)) {
    free(Security.Heap);
    return R;
  }

  PVOID Eas;
  ULONG EaLength;
  R = ReadLowerLinkEas(Desc, &Eas, &EaLength);
  if (!NT_SUCCESS(R)) {
    free(Eas);
    free(Dir);
    free(Security.Heap);
    return R;
  }
  HANDLE H = INVALID_HANDLE_VALUE;
  PWSTR StagePath = NULL;
  DWORD Flags = FILE_FLAG_OPEN_REPARSE_POINT |
      ((Desc->GrantedAccess & SYNCHRONIZE) ? 0 : FILE_FLAG_OVERLAPPED) |
      (Desc->WriteThrough ? FILE_FLAG_WRITE_THROUGH : 0);
  DWORD Access = Desc->GrantedAccess | FILE_WRITE_ATTRIBUTES | DELETE |
      (EaLength ? FILE_WRITE_EA : 0);
  for (int i = 0; i < 16; ++i) {
    PWSTR Path = NewStagePath(Dir, L".lnk");
    if (!Path) {
      R = STATUS_NO_MEMORY;
      break;
    }
    if (Desc->IsDirectory) {
      R = CreateBackingFile(Path, FILE_DIRECTORY_FILE | WriteThroughOption(Desc),
                            Access, FILE_ATTRIBUTE_NORMAL, &Security.Descriptor, 0, NULL, 0, OVL_SHARE, &H);
    } else {
      H = CreateFileW(Path, Access, OVL_SHARE, &Sa, CREATE_NEW, Flags, NULL);
      R = H == INVALID_HANDLE_VALUE ? W32Err(GetLastError()) : STATUS_SUCCESS;
    }
    if (NT_SUCCESS(R)) {
      StagePath = Path;
      break;
    }
    free(Path);
    if (R != STATUS_OBJECT_NAME_COLLISION)
      break;
  }
  free(Dir);
  free(Security.Heap);
  if (!NT_SUCCESS(R)) {
    free(Eas);
    return R;
  }

  /* Copy streams while the destination is still an ordinary staged entry. */
  R = CopyLinkStreams(Desc->Handle, Desc->LowerPath, StagePath);
  free(StagePath);

  /* MemFS applies FileBasicInfo attributes literally. Set them before
     installing the tag so FILE_ATTRIBUTE_REPARSE_POINT is not cleared. */
  DWORD Bytes = 0;
  if (NT_SUCCESS(R) && !SetFileInformationByHandle(H, FileBasicInfo, &Basic, sizeof Basic))
    R = W32Err(GetLastError());
  if (NT_SUCCESS(R))
    R = ReparseControl(H, !(Desc->GrantedAccess & SYNCHRONIZE), FSCTL_SET_REPARSE_POINT,
                       Data, Size, NULL, 0, &Bytes);
  /* Apply link EAs after the reparse tag and before publishing the name. */
  if (NT_SUCCESS(R) && EaLength)
    R = SetBackingEas(H, Eas, EaLength);
  free(Eas);
  if (NT_SUCCESS(R))
    *Stage = H;
  else
    DiscardLinkStage(H);
  return R;
}

