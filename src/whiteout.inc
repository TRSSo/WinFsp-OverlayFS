/* ------------------------------------------------------------------ */
/* whiteout / 清理                                                    */
/* ------------------------------------------------------------------ */

/* 创建 whiteout 文件以在 upper 层隐藏 lower 层的同名条目 */
static NTSTATUS EnsureWhiteoutStorage(PCWSTR Rel, PWSTR *MarkerPath) {
  *MarkerPath = NULL;
  NTSTATUS R = EnsureUpperParents(Rel);
  if (!NT_SUCCESS(R))
    return R;
  PWSTR Path = WhiteoutPathOf(Rel);
  if (!Path)
    return STATUS_NO_MEMORY;
  {
    PWSTR End = wcsrchr(Path, L'\\');
    *End = 0;
    DWORD Attr = FILE_ATTRIBUTE_DIRECTORY;
    if (!CreateDirectoryW(Path, NULL)) {
      DWORD Error = GetLastError();
      Attr = GetFileAttributesW(Path);
      if ((Error != ERROR_ALREADY_EXISTS && Error != ERROR_FILE_EXISTS) ||
          Attr == INVALID_FILE_ATTRIBUTES ||
          (Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY) {
        free(Path);
        return W32Err(Error);
      }
    }
    HideInternalDirectory(Path, Attr);
    *End = L'\\';
  }
  *MarkerPath = Path;
  return STATUS_SUCCESS;
}

/* POSIX Cleanup cannot report a failure. Detect broken marker storage and
   an absent add-file right while SetDelete can still refuse the request.
   Do not publish the entry itself: the disposition may be cancelled. */
static NTSTATUS CheckWhiteoutWritable(PCWSTR Rel) {
  PWSTR Path;
  NTSTATUS R = EnsureWhiteoutStorage(Rel, &Path);
  if (!NT_SUCCESS(R))
    return R;
  DWORD Attr;
  R = QueryPathAttributes(Path, &Attr);
  if (NT_SUCCESS(R)) {
    if (Attr != INVALID_FILE_ATTRIBUTES) {
      if (Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))
        R = STATUS_INVALID_PARAMETER;
    } else {
      *wcsrchr(Path, L'\\') = 0;
      HANDLE H = OpenUnderlying(Path, TRUE, FILE_ADD_FILE | FILE_READ_ATTRIBUTES | SYNCHRONIZE,
                                 FILE_OPEN_REPARSE_POINT);
      if (H == INVALID_HANDLE_VALUE)
        R = W32Err(GetLastError());
      else {
        FILE_ATTRIBUTE_TAG_INFO Info;
        if (!GetFileInformationByHandleEx(H, FileAttributeTagInfo, &Info, sizeof Info))
          R = W32Err(GetLastError());
        else if ((Info.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) !=
                 FILE_ATTRIBUTE_DIRECTORY)
          R = STATUS_NOT_A_DIRECTORY;
        CloseHandle(H);
      }
    }
  }
  free(Path);
  return R;
}

static NTSTATUS PrepareWhiteout(PCWSTR Rel, HANDLE *Created) {
  if (Created)
    *Created = NULL;
  PWSTR Path;
  NTSTATUS R = EnsureWhiteoutStorage(Rel, &Path);
  if (!NT_SUCCESS(R))
    return R;
  /* CREATE_NEW distinguishes a marker we own from an existing opaque marker. */
  HANDLE H = CreateFileW(Path, GENERIC_WRITE | (Created ? DELETE : 0),
                         Created ? FILE_SHARE_READ : FILE_SHARE_READ | FILE_SHARE_DELETE,
                         NULL, CREATE_NEW, FILE_ATTRIBUTE_HIDDEN, NULL);
  DWORD Error = H == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
  if (Error == ERROR_FILE_EXISTS || Error == ERROR_ALREADY_EXISTS) {
    DWORD Attr = GetFileAttributesW(Path);
    Error = Attr == INVALID_FILE_ATTRIBUTES ? GetLastError() :
        (Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) ?
            ERROR_INVALID_PARAMETER : ERROR_SUCCESS;
  }
  free(Path);
  if (H != INVALID_HANDLE_VALUE) {
    if (Created)
      *Created = H;
    else
      CloseHandle(H);
  }
  return W32Err(Error);
}

/* Roll back only the marker created by this operation. */
static NTSTATUS FinishWhiteout(HANDLE Marker, NTSTATUS Status) {
  if (Marker) {
    if (!NT_SUCCESS(Status)) {
      FILE_DISPOSITION_INFO Disposition = {TRUE};
      if (!SetFileInformationByHandle(Marker, FileDispositionInfo, &Disposition, sizeof Disposition))
        Status = W32Err(GetLastError());
    }
    CloseHandle(Marker);
  }
  return Status;
}

static NTSTATUS MakeWhiteout(PCWSTR Rel) {
  return PrepareWhiteout(Rel, NULL);
}

typedef NTSTATUS (*MARKER_VISITOR)(PCWSTR Dir, PCWSTR Name, PVOID Context);

static NTSTATUS ForEachMarker(PCWSTR Dir, MARKER_VISITOR Visit, PVOID Context) {
  DWORD Attr = GetFileAttributesW(Dir);
  if (Attr == INVALID_FILE_ATTRIBUTES) {
    DWORD Error = GetLastError();
    return MissingPath(Error) ? STATUS_SUCCESS : W32Err(Error);
  }
  if ((Attr & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != FILE_ATTRIBUTE_DIRECTORY)
    return STATUS_INVALID_PARAMETER;
  PWSTR Pattern = StrCat2(Dir, L"\\*");
  if (!Pattern)
    return STATUS_NO_MEMORY;
  WIN32_FIND_DATAW Data;
  HANDLE Find = FindFirstFileExW(Pattern, FindExInfoBasic, &Data,
                                FindExSearchNameMatch, NULL, 0);
  DWORD Error = Find == INVALID_HANDLE_VALUE ? GetLastError() : ERROR_SUCCESS;
  free(Pattern);
  if (Find == INVALID_HANDLE_VALUE)
    return MissingPath(Error) ? STATUS_SUCCESS : W32Err(Error);
  NTSTATUS R = STATUS_SUCCESS;
  do {
    if (!(Data.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT))) {
      R = Visit(Dir, Data.cFileName, Context);
      if (!NT_SUCCESS(R))
        break;
    }
  } while (FindNextFileW(Find, &Data));
  if (NT_SUCCESS(R) && GetLastError() != ERROR_NO_MORE_FILES)
    R = W32Err(GetLastError());
  FindClose(Find);
  return R;
}

static NTSTATUS DeleteMarker(PCWSTR Dir, PCWSTR Name, PVOID Context) {
  (void)Context;
  PWSTR Path = StrCat3(Dir, L"\\", Name);
  if (!Path)
    return STATUS_NO_MEMORY;
  BOOL Ok = DeleteFileW(Path);
  DWORD Error = Ok ? ERROR_SUCCESS : GetLastError();
  free(Path);
  return MissingPath(Error) ? STATUS_SUCCESS : W32Err(Error);
}

static BOOLEAN ClearWhiteouts(PCWSTR Path) {
  if (!NT_SUCCESS(ForEachMarker(Path, DeleteMarker, NULL)))
    return FALSE;
  return RemoveDirectoryW(Path) || MissingPath(GetLastError());
}

/* 递归清理 upper 目录树中的 whiteout 元数据 */
static VOID PurgeWhiteoutsRecursive(PCWSTR DirPath) {
  PWSTR Pat = StrCat2(DirPath, L"\\*");
  if (!Pat)
    return;
  WIN32_FIND_DATAW Fd;
  HANDLE F = FindFirstFileExW(Pat, FindExInfoBasic, &Fd, FindExSearchNameMatch,
                              0, FIND_FIRST_EX_LARGE_FETCH);
  free(Pat);
  if (F == INVALID_HANDLE_VALUE)
    return;
  do {
    if (Fd.cFileName[0] == L'.' &&
        (Fd.cFileName[1] == L'\0' ||
         (Fd.cFileName[1] == L'.' && Fd.cFileName[2] == L'\0')))
      continue;
    PWSTR Full = StrCat3(DirPath, L"\\", Fd.cFileName);
    if (!Full)
      continue;
    if (_wcsicmp(Fd.cFileName, WHITEOUT_DIR) == 0)
      ClearWhiteouts(Full);
    else if ((Fd.dwFileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) == FILE_ATTRIBUTE_DIRECTORY)
      PurgeWhiteoutsRecursive(Full);
    free(Full);
  } while (FindNextFileW(F, &Fd));
  FindClose(F);
}

/* 移除指定路径的 whiteout 文件 */
static VOID RemoveWhiteout(PCWSTR Rel) {
  PWSTR wp = WhiteoutPathOf(Rel);
  if (!wp)
    return;
  DeleteFileW(wp);
  free(wp);
}

